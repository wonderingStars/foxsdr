// Pure tuning decisions pulled out of AppWindow so they can be checked
// without a live source, a running pipeline or an open ImGui frame - the
// same reason receiverPositionAcceptable (core/receiver_position.hpp, brought
// into the window by gui/scope_view.hpp) is a function rather than inline in
// a draw call.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "core/i18n.hpp"
#include "core/patch_devices.hpp"
#include "core/plugin_abi.h"
#include "core/wire_b_source_kinds.hpp"   // wire-b second pass: the table's keys are native kinds
#include "core/plugin_ui_data.hpp"  // MutePreset (the data; the machinery, core/plugin_ui.hpp, is not the interface's - the fence)
#include "core/rtl_tuner_case.hpp"  // the RTL-SDR driver's unsupported-tuner sentences, which the SoapySDR fallback is matched on
#include "core/user_presets.hpp"
#include "core/utf8_text.hpp"  // utf8Floor: joinMuteNamesInto cuts on a character
// normalisedSerial lives with the driver that needs it, and the prefer-native
// rule has to use the SAME normalisation the driver's own open() matches on -
// a rule stricter than the driver's would point at a device the driver then
// refuses. See nativeSerialMatches.
#include "source/airspyhf_source.hpp"
#include "source/device_source.hpp"

namespace cascade::gui {

// WHAT VFO OFFSET A PRESET SHOULD LEAVE BEHIND.
//
// An I/Q decoder (ADS-B, AIS, ...) is handed the whole raw device band and
// does its own tuning inside it, so what it needs from the receiver is the
// BAND centred on its frequency - a leftover VFO offset just walks the
// device off that centre for no reason the decoder can use. An audio
// decoder tunes through the VFO, so its offset is exactly the station the
// user chose and a preset must leave it alone.
//
// Measured 2026-09-08: a remembered -12 kHz offset made the ADS-B preset
// land the frequency counter (device centre + VFO offset - see the comment
// on AppWindow::drawFrequencyReadout) at 1089.988 MHz instead of 1090.000
// MHz, with the plugin's own window still captioned "1090.000 MHz". The
// offset is applied through the same setter path the VFO slider uses, at
// the call site, so the slider follows; this function only decides the
// number.
inline double presetVfoOffsetHz(std::uint32_t flags, double currentOffsetHz) {
    return (flags & CASCADE_PRESET_DEVICE_CENTRE) != 0u ? 0.0 : currentOffsetHz;
}

// --- Tune mismatch: the radio answered somewhere other than it was asked ----

// More than this and the difference is the device REFUSING the request, not
// a synthesiser landing on its nearest step - measured coercion on a B200 is
// a few Hz. Named so AppWindow::applyRetuneNow and this file's test agree on
// one number instead of two copies of 500.0 drifting apart.
inline constexpr double kTuneMismatchToleranceHz = 500.0;

namespace detail {

// "70.000 MHz" below a gigahertz, "6.000 GHz" at or above it - the same
// switchover a user would make reading the number aloud, and the one that
// keeps a B200's "6.000 GHz" from printing as "6000.000 MHz".
inline std::string formatTuneFreq(double hz) {
    char buf[32];
    if (std::fabs(hz) >= 1.0e9) {
        std::snprintf(buf, sizeof(buf), "%.3f GHz", hz / 1.0e9);
    } else {
        std::snprintf(buf, sizeof(buf), "%.3f MHz", hz / 1.0e6);
    }
    return buf;
}

// LANE KM1 (0.99.121, to-fix row 2): a refusal says the nearest frequency the radio can tune, the one the person could type instead.
inline std::string nearestTunableSentence(double nearestHz) {
    return cascade::core::formatText(i18n::tr(" The nearest it can tune is %s."), formatTuneFreq(nearestHz).c_str());
}

// LANE KM3 (0.99.121, round 3): EVERY SENTENCE A PERSON READS FROM A REFUSAL IS A WHOLE SENTENCE WITH ITS OWN KEY, looked up in the window's language and filled with the figures. These used to be
// joined from English literals ("This radio cannot tune to " + figure + " - it stayed where it was."), so in a German window only the "nearest" sentence came out German and the rest stayed
// English. One sentence per key (word order differs between languages: the %s places are filled by the catalogue's own order only when the translation keeps them in the same sequence, which
// addCatalogue enforces); the sentences of one message are joined with a single space. The English is word for word what it was. What leaves the machine (a report) is turned back into
// English by i18n::englishOf at its own site, not here.
inline std::string cannotTuneAnswered(double requestHz, double answeredHz) {
    return cascade::core::formatText(i18n::tr("This radio cannot tune to %s - it answered %s."), formatTuneFreq(requestHz).c_str(), formatTuneFreq(answeredHz).c_str());
}
inline std::string cannotTuneStayed(double requestHz) {
    return cascade::core::formatText(i18n::tr("This radio cannot tune to %s - it stayed where it was."), formatTuneFreq(requestHz).c_str());
}
inline std::string itsRangeSentence(double loHz, double hiHz) {
    return cascade::core::formatText(i18n::tr("Its range is %s to %s."), formatTuneFreq(loHz).c_str(), formatTuneFreq(hiHz).c_str());
}
inline std::string itsGapSentence(double loHz, double hiHz) {
    return cascade::core::formatText(i18n::tr("Its tuner has a gap from %s to %s."), formatTuneFreq(loHz).c_str(), formatTuneFreq(hiHz).c_str());
}
inline std::string presetNeedsBandSentence() { return i18n::tr("This preset needs a receiver that covers that band."); }

}  // namespace detail

// Empty when the device landed within tolerance of what was asked - the
// overwhelmingly common case, and the one this must never annotate.
//
// Outside tolerance: names both figures, adds the device's own range when
// the caller has one (hasRange - false for the signal generator and the IQ
// file, which are never asked, and for a Soapy device whose driver answered
// none), and for a PLUGIN PRESET specifically (isPluginPreset) says the
// preset itself needs a receiver that reaches that band - a preset button
// that silently retuned nowhere near its own decoder reads as the plugin
// being broken rather than the hardware being unable to follow it.
//
// Measured on a USRP B200 (range 70 MHz - 6 GHz): a request for 7.000 MHz
// answered 30.800 MHz, and a WEFAX preset for 3.853 MHz answered 34.000 MHz,
// with nothing on screen or in the log saying so.
//
// `userShiftHz` (lane KM2, 0.99.121): the figures are the RADIO's centre, but the person typed a DIAL frequency, which is the centre plus the program's tuning offset
// (the VFO's distance from the centre: tuned 7.100 MHz with the offset at 0.300 MHz asks the radio for 6.800 MHz). A sentence that printed the centre named a frequency the person
// never typed. Every figure printed here is shifted by it - the request, the answer, the range's ends - and nothing is judged on a shifted figure: the comparison above and the range
// rule use the centre as they always did. 0 (the default) prints the figures as given.
inline std::string tuneMismatchMessage(double requestHz, double answeredHz, bool hasRange,
                                        double rangeLoHz, double rangeHiHz,
                                        bool isPluginPreset, double userShiftHz = 0.0) {
    if (std::fabs(answeredHz - requestHz) <= kTuneMismatchToleranceHz) { return {}; }

    std::string msg = detail::cannotTuneAnswered(requestHz + userShiftHz, answeredHz + userShiftHz);
    if (hasRange) {
        msg += " " + detail::itsRangeSentence(rangeLoHz + userShiftHz, rangeHiHz + userShiftHz);
    }
    if (isPluginPreset) {
        msg += " " + detail::presetNeedsBandSentence();
    }
    return msg;
}

// --- A tune the radio REFUSED, because it is outside what the radio covers --
//
// tuneMismatchMessage above speaks for a radio that ANSWERED somewhere else.
// A radio that answers nothing at all - setCenterFrequencyHz returns false and
// the readback stays where it was - had no sentence: on an RTL-SDR with an
// R820T2 (24 MHz to 1766 MHz) a request for 7.1 MHz moved nothing, and the
// Source section, the log and the browser's sourceError were all silent
// (measured on the desk dongle, 2026-09-18, while looking into GitHub issue 2,
// "I cannot change frequency with the mouse, with the toggle switches and
// directly inputting the desired frequency"). From the chair that is a counter
// that ignores the wheel, the switches and a typed figure alike.
//
// ONLY WHEN THE REQUEST IS OUTSIDE A RANGE THE RADIO ITSELF PUBLISHED. A
// refusal has innocent causes too - the driver busy behind its control lock
// during a fast drag is the one 0.88.0 had to stop reporting as a jump - and
// those are transient, in range, and would make this sentence a lie. With no
// published range nothing is said: "outside its range" is not something this
// can know about a radio that never told it one.
// --- A preset pressed while the source is an I/Q file (drive fixes 5, item 9; parts 20 and 21) -------------------------------------------------------
//
// A recording was made at one frequency. A plugin preset that needs another (the 406.037 MHz beacon channel, GOES LRIT at 1691 MHz, a radiosonde channel outside the file's span) left the
// counter where it was and the key unlit, and the note under it said "Tuned to ..." or nothing. `gotHz` is where the source or the dial stands AFTER the preset's tune (the device centre for
// a device-centre preset, the tuned frequency otherwise); the preset did not land when that is farther from `wantedHz` than the larger of 1 kHz and half its bandwidth, the key's own rule.
inline bool fileTuneMissed(bool sourceIsFile, double gotHz, double wantedHz, double bandwidthHz) {
    if (!sourceIsFile || !(wantedHz > 0.0)) { return false; }
    const double tol = bandwidthHz > 2000.0 ? 0.5 * bandwidthHz : 1000.0;
    return !(std::fabs(gotHz - wantedHz) <= tol);
}

// `userShiftHz`: see tuneMismatchMessage (lane KM2) - printed figures only, the request and the range edges (and the nearest edge named) are the dial's.
inline std::string tuneRefusedMessage(double requestHz, bool hasRange, double rangeLoHz,
                                      double rangeHiHz, bool isPluginPreset, double userShiftHz = 0.0) {
    if (!hasRange || !(rangeHiHz > rangeLoHz)) { return {}; }
    if (requestHz >= rangeLoHz && requestHz <= rangeHiHz) { return {}; }
    std::string msg = detail::cannotTuneStayed(requestHz + userShiftHz) + " " + detail::itsRangeSentence(rangeLoHz + userShiftHz, rangeHiHz + userShiftHz);
    msg += detail::nearestTunableSentence((requestHz < rangeLoHz ? rangeLoHz : rangeHiHz) + userShiftHz);   // lane KM1: the range's own edge nearest to the request
    if (isPluginPreset) {
        msg += " " + detail::presetNeedsBandSentence();
    }
    return msg;
}

// --- A tune the radio REFUSED because it falls in a GAP of its range (review of 0.99.118, drivers finding 3) ---------------------------------------------
//
// tuneRefusedMessage above says nothing for a refusal inside the published range, because that is a busy driver. A radio that publishes a GAP (the Elonics E4000 has
// none between 975 and 1300 MHz: DeviceSource::frequencyGapHz) is the exception: a request strictly inside the gap is a fact about the radio, and the dial stayed.
inline std::string tuneGapMessage(double requestHz, bool hasGap, double gapLoHz, double gapHiHz, bool isPluginPreset, double userShiftHz = 0.0) {
    if (!hasGap || !(gapHiHz > gapLoHz)) { return {}; }
    if (!(requestHz > gapLoHz && requestHz < gapHiHz)) { return {}; }   // the edges are tunable
    std::string msg = detail::cannotTuneStayed(requestHz + userShiftHz) + " " + detail::itsGapSentence(gapLoHz + userShiftHz, gapHiHz + userShiftHz);
    msg += detail::nearestTunableSentence(((requestHz - gapLoHz) <= (gapHiHz - requestHz) ? gapLoHz : gapHiHz) + userShiftHz);   // lane KM1: the nearer edge of the gap (the edges are tunable)
    if (isPluginPreset) {
        msg += " " + detail::presetNeedsBandSentence();
    }
    return msg;
}

// --- A frequency offered to a list, not tuned (0.99.66) --------------------
//
// The Airband section's add row takes a frequency the radio will be asked for
// later, so it is judged by the rule tuneRefusedMessage applies to a tune that
// was refused: the RADIO's frequency (a converter's LO already taken out,
// core::radioFromAir) must be above 0 Hz and, when the radio publishes a range,
// inside it, ends included. A radio that published none (the generator, an
// I/Q file, a driver that cannot say) refuses nothing it cannot know about.
inline bool radioCanTune(double radioHz, bool hasRange, double rangeLoHz, double rangeHiHz) {
    if (!std::isfinite(radioHz) || !(radioHz > 0.0)) { return false; }
    if (!hasRange || !(rangeHiHz > rangeLoHz)) { return true; }
    return radioHz >= rangeLoHz && radioHz <= rangeHiHz;
}

// A FREQUENCY TYPED IN MHz, as a person writes it: "121.5", "121.500", " 121,5 ".
// A comma is a decimal point (a European keyboard); nothing else is accepted, so
// "121.5x" and "1e3" are refused rather than guessed at. The answer is a WHOLE
// NUMBER OF HERTZ (0.99.66 review): 128.050 times 1e6 is 128050000.00000001 in a
// double, and the monitor's one-channel-per-frequency rule compares frequencies
// exactly, so the typed row would have played beside the airport's or the CSV's
// 128050000 as a second strip. Positive (a figure that rounds to 0 Hz is refused)
// and no more than the largest frequency the counter shows (9999.999999 MHz).
inline bool parseMhz(const char* text, double& outHz) {
    std::string t;
    for (const char* p = text; *p != '\0'; ++p) {
        if (*p == ' ' || *p == '\t') { continue; }
        t += (*p == ',') ? '.' : *p;
    }
    if (t.empty()) { return false; }
    for (const char c : t) {
        if (!((c >= '0' && c <= '9') || c == '.')) { return false; }
    }
    char* end = nullptr;
    const double mhz = std::strtod(t.c_str(), &end);
    if (end == t.c_str() || *end != '\0' || !std::isfinite(mhz) || !(mhz > 0.0)) { return false; }
    const double hz = std::round(mhz * 1.0e6);
    if (!(hz > 0.0) || hz > 9999999999.0) { return false; }
    outHz = hz;
    return true;
}

// --- The Airband section's preset field (0.99.66) --------------------------------
//
// The field holds the name of the group the section's Add, Import, Export CSV and
// Remove preset act on. What they act on is the field TRIMMED (ASCII spaces, tabs
// and line breaks only, so a name in any script is never cut), "Manual" when
// nothing is left.
inline std::string trimPresetName(const std::string& s) {
    const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    std::size_t lo = 0;
    std::size_t hi = s.size();
    while (lo < hi && blank(s[lo])) { ++lo; }
    while (hi > lo && blank(s[hi - 1])) { --hi; }
    return s.substr(lo, hi - lo);
}

// WHAT CHOOSING A GROUP IN THE LIST PUTS IN THE FIELD: the group's name trimmed
// exactly as the keys will read it, so the buttons act on the list that is
// showing. `capacity` is the field's size in bytes, its terminator included. A name
// that does not fit (its trimmed length must be below `capacity`) gives "" - the
// field is cleared and nothing is copied cut short, so a long name is never half of
// itself - and so does a group whose name is only spaces.
inline std::string presetFieldText(const std::string& group, std::size_t capacity) {
    const std::string t = trimPresetName(group);
    return t.size() < capacity ? t : std::string();
}

// --- Auto-preset on start: "we want the user to have to do nothing" --------
//
// The owner's own words for this one. A decoder that publishes presets knows
// where it listens; a user who just pressed START on it should not then have
// to go find the preset button too, unless the receiver is ALREADY where that
// preset wants it - in which case pressing the button again would only repeat
// a tune that already happened, or worse, stomp a frequency the user dialled
// in deliberately.
//
// "Already inside" is judged per preset the same way applyPluginPreset treats
// the two kinds of decoder it can be applying: a band preset (declares
// CASCADE_PRESET_DEVICE_CENTRE) is inside when the DEVICE CENTRE sits within
// half the current sample rate of the preset's frequency - that is the whole
// band the decoder is handed, so anywhere in it counts as "already there". An
// audio preset is inside when the TUNED frequency (device centre + VFO
// offset - the same sum drawFrequencyReadout prints) is within
// max(bandwidth/2, 5 kHz) of the preset's frequency: half the channel it
// asks for, floored at 5 kHz so a preset that leaves bandwidthHz at 0 (no
// preference) still gets a sane window instead of collapsing to an exact-Hz
// match nothing would ever land on by chance.
namespace detail {

// THE CORE OF "IS THE RECEIVER ALREADY HERE", pulled out to the three plain
// numbers a preset actually contributes - frequency, bandwidth, and whether
// it is a device-centre preset - rather than a full CascadePreset, so the
// same arithmetic can be run from a cascade::core::MutePreset (the mute
// snapshot's own reduced copy of a preset, built without ever calling back
// into the plugin - see AppWindow::rebuildMuteStates) as well as from the
// ABI struct itself. presetAlreadyTunedTo below is now a thin adapter over
// this for its existing callers; nothing about its behaviour changes.
inline bool presetAlreadyTunedToFields(double presetFrequencyHz, double presetBandwidthHz,
                                        bool deviceCentre, double deviceCentreHz,
                                        double vfoOffsetHz, double deviceRateHz) {
    if (deviceCentre) {
        // Zero rate (no source open, or a source that has not answered yet)
        // collapses the tolerance to zero rather than dividing by anything -
        // "inside" then means exactly on the mark, which is the safe answer
        // when there is no band to speak of at all.
        const double toleranceHz = 0.5 * deviceRateHz;
        return std::fabs(deviceCentreHz - presetFrequencyHz) <= toleranceHz;
    }
    const double toleranceHz = std::max(0.5 * presetBandwidthHz, 5000.0);
    const double tunedHz = deviceCentreHz + vfoOffsetHz;
    return std::fabs(tunedHz - presetFrequencyHz) <= toleranceHz;
}

inline bool presetAlreadyTunedTo(const CascadePreset& ps, double deviceCentreHz,
                                  double vfoOffsetHz, double deviceRateHz) {
    return presetAlreadyTunedToFields(ps.frequencyHz, ps.bandwidthHz,
                                       (ps.flags & CASCADE_PRESET_DEVICE_CENTRE) != 0u,
                                       deviceCentreHz, vfoOffsetHz, deviceRateHz);
}

}  // namespace detail

// Which preset a plugin START should apply automatically, or -1 to leave the
// receiver alone. `presets` is whatever the plugin published, already
// filtered to the valid, in-range ones the host would ever act on (see
// AppWindow::drawPluginPresets' own filter, which this call site repeats) -
// this function does not re-validate them.
//
// -1 the moment ANY preset already matches where the receiver is, not just
// the first: a plugin with several presets that happens to be sitting in its
// third is not "somewhere else", it is already listening for this decoder,
// and retuning it to preset zero would be the one thing this feature exists
// to avoid doing.
//
// Otherwise always 0 - the FIRST preset, never a "nearest" guess - because
// that is the one button-press this replaces, and a decoder with several
// presets (WEFAX's regions, say) gets the same one a user reaching for the
// panel would have pressed first.
inline int autoPresetIndexOnStart(const std::vector<CascadePreset>& presets,
                                   double deviceCentreHz, double vfoOffsetHz,
                                   double deviceRateHz) {
    if (presets.empty()) { return -1; }
    // Reception templates must repair mode/bandwidth even on a listed channel.
    if ((presets.front().flags & CASCADE_PRESET_KEEP_TUNED_ON_START) != 0u) { return 0; }
    for (const CascadePreset& ps : presets) {
        if (detail::presetAlreadyTunedTo(ps, deviceCentreHz, vfoOffsetHz, deviceRateHz)) {
            return -1;
        }
    }
    return 0;
}

// --- Auto-preset when a plugin's window is opened by hand -------------------
//
// The same owner's rule, extended to the DECODE rail: since 0.79.1 a plugin's
// window opens ONLY when a row is pressed (drawPluginWindowRows,
// drawMapPageSections) - never by itself, and never restored from a saved
// "open" flag (PluginWindows starts empty at every launch; MapPage::open is
// cleared by core::startupState). Pressing that row is therefore exactly as
// deliberate an "I want this plugin now" as pressing START, and the owner's
// "the user has to do nothing" applies the same way.
//
// This decides only WHETHER a row's click just performed that gesture - not
// what to do about it, which is AppWindow::maybeAutoPresetOnShow sharing
// maybeAutoPresetOnStart's own decision (autoPresetIndexOnStart above) and
// apply path. A row is a TOGGLE, so the same click that shows a window also
// hides one, and only the shown case is "give me this plugin":
//
//   clicked && !wasShownBeforeClick   -> true   (hidden -> shown: the gesture)
//   clicked &&  wasShownBeforeClick   -> false  (shown -> hidden: a close)
//   !clicked                         -> false  (no row pressed this frame -
//                                                covers a startup frame, where
//                                                nothing calls this at all,
//                                                as well as every other frame
//                                                nobody touched the row)
inline bool autoPresetTriggersOnWindowClick(bool clicked, bool wasShownBeforeClick) {
    return clicked && !wasShownBeforeClick;
}

// --- Where a text decoder's preset shows its output --------------------------
//
// A preset press is the one "show me this plugin" gesture, and it opens the
// windows the plugin declares - a map page, a picture, a panel, an instrument.
// A TEXT decoder (CASCADE_CAP_DECODER: POCSAG, CW, RTTY, APRS) declares none of
// those; everything it decodes is written as lines into the shared DECODER
// OUTPUT window. So pressing POCSAG's preset retuned the radio, started the
// decoder and put nothing new on screen - reported from the field on 0.98.1 /
// 0.99.x as "when I click Pocsag nothing happens" (GitHub issue 2, 2026-09-18),
// while FLEX, which also has an instrument face, visibly opened.
//
// The answer is the window its lines actually go to: a text decoder with no
// window of its own opens the Decoder output window. A text decoder WITH a
// window of its own (FLEX's pager, the teleprinter) keeps opening just that -
// its face is where its output is read - and a module that decodes nothing to
// text never opens it. A settings-only page may instead request the shared
// text window explicitly with CASCADE_PRESET_SHOW_TEXT_OUTPUT.
inline bool presetOpensDecoderOutput(bool isTextDecoder, bool hasOwnWindow,
                                    std::uint32_t presetFlags = 0u) {
    return isTextDecoder &&
           (!hasOwnWindow || (presetFlags & CASCADE_PRESET_SHOW_TEXT_OUTPUT) != 0u);
}

// --- Preset bars: one key per valid preset, on the plugin's OWN window -----
//
// 0.99.0, from the owner's own words: "if I have multiple plugins open at
// the same time I want to select on the individual plugin to use its preset
// - so if I'm watching ADS-B I can click a button on POCSAG." Until this, the
// only place to press a preset was the DECODERS rail section
// (AppWindow::drawPluginPresets), so a user with ADS-B's map and POCSAG's
// decoder output both open had to go back to a rail row to send the radio to
// either one. What follows is the pure half of the fix: what a bar's keys
// look like, and the deferred-apply state machine that keeps a key press
// from reaching applyPluginPreset while AppWindow::drawPluginWindows is still
// iterating the very lists a preset's own apply rebuilds.

// THE SHARED VALIDITY FILTER. Every consumer of a plugin's preset table - the
// rail's buttons (drawPluginPresets), the auto-preset-on-start/on-show
// decision, the mute snapshot, the new bars, and the web status/apply paths
// - refuses the same third-party garbage the same way: a frequency that is
// not a frequency, NaN included, which is why this is a positive test rather
// than a negation. Kept here so several call sites cannot drift into several
// different opinions about what "a preset" means.
inline bool presetIsValid(const CascadePreset& ps) {
    return ps.frequencyHz > 0.0 && ps.frequencyHz < 1e12;
}

// THE SHARED CAP. A plugin is third-party code, and a list of buttons or bar
// keys thousands long is not a menu - it is a way for a buggy plugin to put a
// wall of controls on the panel, or to turn a per-frame frequency comparison
// into an unbounded loop. `cap` is AppWindow::kMaxPresetsPerPlugin, passed in
// rather than duplicated here: the constant belongs to the class that
// enforces it everywhere else, and this header must not fork a second copy
// of it.
inline std::uint32_t cappedPresetCount(std::uint32_t rawCount, std::uint32_t cap) {
    return rawCount > cap ? cap : rawCount;
}

// THE SHARED LABEL. The ABI promises `label` is NUL-terminated, but a plugin
// that fills every one of CASCADE_PRESET_LABEL_CHARS bytes with no
// terminator must not walk the host past the end of its own buffer -
// strnlen, not strlen, is what makes reading it safe. Falls back to
// `pluginName` when the plugin left the label empty, which is the common
// case: most presets letter nothing of their own and are meant to read as
// the plugin's name ("ADS-B" on the one preset an ADS-B decoder publishes).
inline std::string presetLabel(const char label[CASCADE_PRESET_LABEL_CHARS],
                                const std::string& pluginName) {
    const std::size_t len = strnlen(label, CASCADE_PRESET_LABEL_CHARS);
    return len == 0 ? pluginName : std::string(label, len);
}

// ONE PRESET AS THE PLUGIN'S OWN TABLE RETURNED IT, together with the RAW
// index get() was called with. The position of a preset within a FILTERED
// list (the ones presetIsValid let through) is NOT that index the moment any
// earlier one failed validation - and the raw index is exactly what a
// deferred apply must record, because it re-reads the preset through the
// plugin's own get() rather than trusting anything carried from the frame
// the key was pressed on. See AppWindow::validatedPresets, the one place
// that walks a plugin's count()/get() and builds this list.
struct IndexedPreset {
    std::uint32_t index = 0;
    CascadePreset preset{};
};

// ONE KEY OF A PRESET BAR, computed with no ImGui and no plugin ABI call:
// from a snapshot already taken (a plugin's cascade::core::MutePreset list -
// see AppWindow::rebuildMuteStates, which is the one place that snapshot is
// built, and the reason a bar never calls count()/get() itself) and the
// receiver's current position. `label` is already the bounded, name-
// falling-back text (the snapshot carries the RESULT of presetLabel, not the
// raw bytes) and `lit` is whether the receiver is already sitting on this
// preset - the same rule maybeAutoPreset uses to decide whether pressing it
// again would do anything.
struct PresetBarKey {
    std::uint32_t index = 0;
    std::string label;
    bool lit = false;
};

// A BAR HAS NOTHING TO DRAW when `presets` is empty: the return is an empty
// vector, and every caller's contract is "draw nothing and cost no vertical
// space" in that case, never a placeholder row.
inline std::vector<PresetBarKey> presetBarKeys(
    const std::vector<cascade::core::MutePreset>& presets, double deviceCentreHz,
    double vfoOffsetHz, double deviceRateHz) {
    std::vector<PresetBarKey> out;
    out.reserve(presets.size());
    for (const cascade::core::MutePreset& ps : presets) {
        PresetBarKey k;
        k.index = ps.index;
        k.label = ps.label;
        k.lit = detail::presetAlreadyTunedToFields(ps.frequencyHz, ps.bandwidthHz, ps.deviceCentre,
                                                    deviceCentreHz, vfoOffsetHz, deviceRateHz);
        out.push_back(std::move(k));
    }
    return out;
}

// --- The mid-iteration-rebuild hazard: record now, apply after the loop ----
//
// applyPluginPreset ends by calling refreshPluginRunner(), which posts a plugin directive that
// the window applies by rebuilding its plugin UI's panels, instruments and images (the pump move's step P3;
// it was the engine's own rebuild before) and, through ensureMapPage's own
// bookkeeping, the map page list too - the very containers
// AppWindow::drawPluginWindows is iterating when one of ITS windows draws a
// preset bar. 0.96.1 fixed a crash of exactly this shape in a different list
// (see gui/list_pick.hpp: "pick by index, apply after the loop" - a combo
// handler that rebuilt a list while still inside the loop that was drawing
// it). A bar's key press must do what that fix does: RECORD which plugin and
// which raw preset index were pressed, and let the actual apply happen once
// every window this frame has had its say.
//
// This is deliberately not a bare std::optional<PresetBarRequest> exposed to
// callers: record() and take() are the only operations, so a caller cannot
// read the pending request twice or forget to clear it. ONE request survives
// at most - a second press in the same frame (two different bars, or the
// same bar clicked twice by a very fast double-click) REPLACES whatever was
// pending rather than queuing it, because "the last thing you pressed" is
// the only sane answer to "what happens" when two presses landed in one
// frame nobody could have told apart anyway.
struct PresetBarRequest {
    std::string pluginKey;          // cascade::core::pluginKey() - the module file name
    std::uint32_t presetIndex = 0;  // the RAW index into the plugin's own table
};

class PendingPresetRequest {
public:
    void record(std::string pluginKey, std::uint32_t presetIndex) {
        pending_ = PresetBarRequest{std::move(pluginKey), presetIndex};
    }
    bool hasPending() const { return pending_.has_value(); }
    // Consumed ONCE: a second call in the same frame (there should never be
    // one, since only one safe point calls this) finds nothing, exactly as
    // if nothing had been pressed.
    std::optional<PresetBarRequest> take() {
        std::optional<PresetBarRequest> out = std::move(pending_);
        pending_.reset();
        return out;
    }

private:
    std::optional<PresetBarRequest> pending_;
};

// WHETHER A RESOLVED REQUEST IS SAFE TO HAND TO applyPluginPreset, asked at
// the safe point after the frame's window loops, never at the press itself.
// `pluginFound` is whether `pluginKey` still names a LOADED plugin with a
// preset table - false when the plugin was removed or unloaded between the
// press and this point, which a rescan mid-frame cannot do today but a
// module removed through the store while its window was open is exactly this
// case in miniature. `count` is that plugin's own answer to count(), read
// FRESH: the ABI promises a preset table cannot change without a rescan, but
// the index recorded when the key was pressed is only ever trusted against a
// bound read again right here, never against what count() answered back when
// the bar was drawn. `fetchedOk` is whether get(presetIndex, &ps) returned 1.
inline bool presetRequestStillValid(bool pluginFound, std::uint32_t count,
                                     std::uint32_t maxPresets, std::uint32_t presetIndex,
                                     bool fetchedOk, const CascadePreset& ps) {
    if (!pluginFound) { return false; }
    if (presetIndex >= count || presetIndex >= maxPresets) { return false; }
    if (!fetchedOk) { return false; }
    return presetIsValid(ps);
}

// --- The bar's own wrap: which row each key is drawn on --------------------
//
// THE WHOLE LAYOUT, DECIDED BEFORE ANYTHING IS DRAWN. The first version of the
// bar asked ImGui, key by key, "what is left on the current row"
// (GetContentRegionAvail().x) and called SameLine() when the next key fitted
// in the answer. That question cannot be asked where it was being asked:
// once a button has been submitted WITHOUT a SameLine() after it, ImGui has
// already moved the cursor to the start of the next line, so "what is left"
// is always the full width and every key always "fits". The rendered check
// showed exactly that (2026-09-17): FLEX's four keys on one row in a 570 px
// window, the third cut off by the frame and the fourth not on screen at
// all - while the arithmetic test was green, because the arithmetic was
// never what was wrong.
//
// So the draw code no longer asks as it goes. It measures every key, hands
// the widths here with the width of the row and the gap ImGui puts between
// two items on a line, and draws key i on the same line as key i-1 exactly
// when their rows are equal. What is tested is then what is drawn.
//
// A KEY WIDER THAN THE ROW still gets a row - its own - rather than being
// dropped: it belongs wherever the cursor is, however wide it turns out to
// be, so a bar can never wrap before it has drawn anything and leave a row
// with nothing on it. Exactly filling the row fits (<=, not <).
inline std::vector<std::size_t> presetBarRows(float rowWidthPx, float spacingPx,
                                              const std::vector<float>& keyWidthsPx) {
    std::vector<std::size_t> rows;
    rows.reserve(keyWidthsPx.size());
    std::size_t row = 0;
    float used = 0.0f;  // width taken on the current row, 0 = nothing on it yet
    for (const float w : keyWidthsPx) {
        if (used > 0.0f && used + spacingPx + w > rowWidthPx) {
            ++row;
            used = 0.0f;
        }
        used = (used > 0.0f) ? used + spacingPx + w : w;
        // A zero-width key must still count as "something on this row", or
        // the next key would be treated as a row's first and never wrap.
        if (used <= 0.0f) { used = 0.0001f; }
        rows.push_back(row);
    }
    return rows;
}

// --- Per-digit tuning: the tubes' own arithmetic, shared with the switches --
//
// The counter has ten cells, most significant first - 1 GHz down to 1 Hz -
// and the mouse wheel over one of them has always stepped the TUNED
// frequency by that digit's place value. 0.88.0 adds a toggle switch
// beneath every cell that does the same thing on a flick or a held repeat;
// this is that one piece of arithmetic, lifted out of
// AppWindow::drawFrequencyReadout so the wheel and the switches share it
// exactly rather than carrying two copies that could drift apart, and so a
// digit's place value and its zero clamp are each checkable without a live
// source or an open ImGui frame.
inline constexpr int kFreqDigitCells = 10;
inline constexpr double kFreqDigitPlaceHz[kFreqDigitCells] = {1e9, 1e8, 1e7, 1e6, 1e5,
                                                               1e4, 1e3, 1e2, 1e1, 1e0};

// cellIndex must be in [0, kFreqDigitCells) - the only caller is the counter's
// own fixed ten-cell loop, so this does not defend against anything wider.
inline double digitPlaceHz(int cellIndex) { return kFreqDigitPlaceHz[cellIndex]; }

// ONE STEP ON ONE DIGIT, clamped at 0 Hz - a tune may never ask the source
// for a negative centre (see drawFrequencyReadout's own comment on
// minTunedHz, which clamps a step further still, to the VFO offset, on top
// of this). up adds the digit's place value, !up subtracts it.
inline double stepDigit(double currentHz, int cellIndex, bool up) {
    const double delta = digitPlaceHz(cellIndex);
    return std::max(0.0, currentHz + (up ? delta : -delta));
}

// --- The tuner plate's own geometry ------------------------------------------
//
// 0.88.0: THE COUNTER IS A PLATE BOLTED ONTO THE FRONT OF THE DECK. The
// owner handed over a design reference - a 1950s-60s military frequency
// tuner: an olive-drab riveted plate carrying an engraved name plate, a
// power lamp and a MHz readout across its head, a black bezel holding ten
// Nixie tubes, a chrome toggle switch beneath every tube, and a footer line
// - and asked for it "bolted on to the front" of the deck, reproduced as
// faithfully as draw-list primitives allow. This is every measurement of
// that plate, in the deck's own reference units at scale 1, kept here with
// no ImGui dependency so a test can pin where a tube and its switch sit
// without an open frame.
//
// THE PLATE IS SIZED TO THE DECK, NOT THE DECK TO THE PLATE. The first cut
// scaled the reference down to the deck's 28-wide digit face and let the
// bar grow 69 units to hold the 207-tall result, with the volume dial and
// the window's minimum width shifted right for its 408 of width. The
// owner's words on that cut, both binding: it "need[s] to be smaller", and
// "we don't want to affect the size of the top bar - it's perfect the way
// we have it". So the bar stays 160 tall and the plate is compacted to fit:
// 364 wide, standing between the counter's two dividers with 12 units of
// brass clear on either side (kCounterDividerX in app_window.cpp is placed
// from this width), and 121 tall inside the bar.
//
// WHAT WAS SHRUNK, AND WHAT WAS NOT. The digit face keeps its size (the
// tube is 28 x 40, a hair under the reference's 3:4.4); every element of
// the reference is still here - rivets, name plate, lamp and readout,
// bezel, ten tubes, ten switches with collar, lever and ball, UP/DN
// stencils, footer - at the smallest tokens the look allows: a 12-unit name
// plate strip, a 30-unit switch area with a 14-unit collar and an 8-unit
// ball, stencils and footer at nine (nothing on this deck is lettered
// smaller), paddings of four to six. The ball now overlaps the stencil it
// points at, which is what the reference's own ball does too.
inline constexpr float kFreqCellW = 28.0f;   // one tube, and the switch beneath it
inline constexpr float kFreqTubeH = 40.0f;   // the digit face at its own size, in glass
inline constexpr float kFreqCellGap = 6.0f;  // the reference's 8, closed up for width
inline constexpr float kFreqTubeSwitchGap = 4.0f;  // the reference's 10, scaled
inline constexpr float kFreqSwitchH = 30.0f;       // the whole toggle switch area
inline constexpr float kFreqSwitchHalfH = kFreqSwitchH * 0.5f;  // UP half / DN half

// The plate's paddings and the rows inside it, top to bottom: the header
// (name plate and status cluster), a gap, the bezel, a gap, the footer line.
inline constexpr float kFreqPlatePadX = 10.0f;
inline constexpr float kFreqPlatePadTop = 5.0f;
inline constexpr float kFreqPlatePadBottom = 5.0f;
inline constexpr float kFreqPlateHeaderH = 12.0f;   // the name plate strip
inline constexpr float kFreqPlateHeaderGap = 4.0f;
inline constexpr float kFreqBezelPadX = 5.0f;
inline constexpr float kFreqBezelPadY = 4.0f;
inline constexpr float kFreqPlateFooterGap = 4.0f;
inline constexpr float kFreqPlateFooterH = 9.0f;
// The rivets: their centres this far in from each corner of the plate -
// inside the plate padding, so a rivet never lands on the name plate strip
// or the footer's first letter.
inline constexpr float kFreqPlateRivetInset = 5.0f;
inline constexpr float kFreqPlateRivetR = 2.0f;

inline constexpr float kFreqBezelW =
    kFreqDigitCells * kFreqCellW + (kFreqDigitCells - 1) * kFreqCellGap +
    kFreqBezelPadX * 2.0f;  // 280 + 54 + 10 = 344
inline constexpr float kFreqBezelH = kFreqBezelPadY + kFreqTubeH + kFreqTubeSwitchGap +
                                     kFreqSwitchH + kFreqBezelPadY;  // 4+40+4+30+4 = 82
inline constexpr float kFreqPlateW = kFreqBezelW + kFreqPlatePadX * 2.0f;  // 364
inline constexpr float kFreqPlateH = kFreqPlatePadTop + kFreqPlateHeaderH +
                                     kFreqPlateHeaderGap + kFreqBezelH +
                                     kFreqPlateFooterGap + kFreqPlateFooterH +
                                     kFreqPlatePadBottom;  // 5+12+4+82+4+9+5 = 121

// Where the bezel's own top-left sits inside the plate.
inline constexpr float kFreqBezelX = kFreqPlatePadX;
inline constexpr float kFreqBezelY =
    kFreqPlatePadTop + kFreqPlateHeaderH + kFreqPlateHeaderGap;  // 21

// A rectangle in screen pixels - deliberately not ImVec2: this header has no
// ImGui dependency, and none of its callers need one to check it.
struct FreqRect {
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
};

// A CELL'S OWN LEFT EDGE, from the plate's top-left X. Shared by the tube and
// the switch beneath it, so the switch can never sit a pixel off the column
// its own tube is drawn in.
inline float freqCellLeftX(float plateTLx, int cellIndex, float scale) {
    return plateTLx + (kFreqBezelX + kFreqBezelPadX +
                       static_cast<float>(cellIndex) * (kFreqCellW + kFreqCellGap)) *
                          scale;
}

// ONE TUBE'S GLASS. plateTLx/plateTLy is the plate's own top-left in screen
// pixels (the point drawFrequencyReadout is handed), cellIndex in
// [0, kFreqDigitCells), scale the bar's current scale. The tube is the digit
// cell: the wheel over it tunes that digit and a click opens the typed
// editor, exactly as the drum apertures it replaces did.
inline FreqRect tubeRectForCell(float plateTLx, float plateTLy, int cellIndex, float scale) {
    const float x0 = freqCellLeftX(plateTLx, cellIndex, scale);
    const float y0 = plateTLy + (kFreqBezelY + kFreqBezelPadY) * scale;
    return FreqRect{x0, y0, x0 + kFreqCellW * scale, y0 + kFreqTubeH * scale};
}

// ONE SWITCH HALF'S RECTANGLE - the SAME one for its InvisibleButton and for
// what is drawn inside it, the "hit area is the drawn area" contract an
// earlier cut of the digit keys got wrong once: a live click test on the
// built app found a key's own ink was not where its hit box actually was,
// because the button and the shape beside it were two separate
// calculations. upperHalf selects the switch's top half (true - a flick UP,
// stepping the digit up) or bottom half (false - DN). The two halves tile the
// whole kFreqSwitchH area with no gap and no overlap.
// AppWindow::drawFrequencyReadout calls this once per half to place
// ImGui::SetCursorScreenPos/InvisibleButton, and the drawing that follows
// reads back ImGui::GetItemRectMin()/Max() of that SAME button rather than
// recomputing anything.
inline FreqRect switchRectForCell(float plateTLx, float plateTLy, int cellIndex, bool upperHalf,
                                  float scale) {
    const float x0 = freqCellLeftX(plateTLx, cellIndex, scale);
    const float areaTopY =
        plateTLy + (kFreqBezelY + kFreqBezelPadY + kFreqTubeH + kFreqTubeSwitchGap) * scale;
    const float y0 = upperHalf ? areaTopY : areaTopY + kFreqSwitchHalfH * scale;
    return FreqRect{x0, y0, x0 + kFreqCellW * scale, y0 + kFreqSwitchHalfH * scale};
}

// --- THE COUNTER'S SIZE AND ITS SWITCHES (themes, 2026-09-25) ------------------
//
// Bench Classic XL (gui/theme.hpp) draws the figures twice the size with the
// tuner switches put away, and any theme may do either from the Display
// section or the counter's own right-click menu. A layout is those two
// choices; the DEFAULT layout is today's plate, number for number - every
// function below answers exactly what the constants above answer for it, and
// tests/test_tune_control.cpp holds them to that.
//
// AT 2x THE TUBE IS TWICE AS TALL (the figure is sized from the tube's height,
// so it is genuinely drawn larger) and 48 units wide rather than 56: a Nova
// Mono figure at twice the size is 30 units across, and the narrower cell is
// what lets the enlarged deck keep both meters on a 1280 x 720 window. The
// switch area keeps its size - a switch is a switch - and without the
// switches the bezel loses that area and the gap above it.
struct CounterLayout {
    int scale = 1;          // 1 or 2
    bool switches = true;   // the UP/DN toggle switches under the tubes
};
inline constexpr float kFreqCellW2x = 48.0f;

inline float counterCellW(const CounterLayout& c) {
    return c.scale >= 2 ? kFreqCellW2x : kFreqCellW;
}
inline float counterTubeH(const CounterLayout& c) {
    return c.scale >= 2 ? 2.0f * kFreqTubeH : kFreqTubeH;
}
inline float counterBezelW(const CounterLayout& c) {
    return static_cast<float>(kFreqDigitCells) * counterCellW(c) +
           static_cast<float>(kFreqDigitCells - 1) * kFreqCellGap + kFreqBezelPadX * 2.0f;
}
inline float counterBezelH(const CounterLayout& c) {
    return kFreqBezelPadY + counterTubeH(c) +
           (c.switches ? kFreqTubeSwitchGap + kFreqSwitchH : 0.0f) + kFreqBezelPadY;
}
inline float counterPlateW(const CounterLayout& c) {
    return counterBezelW(c) + kFreqPlatePadX * 2.0f;
}
inline float counterPlateH(const CounterLayout& c) {
    return kFreqPlatePadTop + kFreqPlateHeaderH + kFreqPlateHeaderGap + counterBezelH(c) +
           kFreqPlateFooterGap + kFreqPlateFooterH + kFreqPlatePadBottom;
}
inline float counterCellLeftX(float plateTLx, int cellIndex, float scale,
                              const CounterLayout& c) {
    return plateTLx + (kFreqBezelX + kFreqBezelPadX +
                       static_cast<float>(cellIndex) * (counterCellW(c) + kFreqCellGap)) *
                          scale;
}
inline FreqRect tubeRectForCell(float plateTLx, float plateTLy, int cellIndex, float scale,
                                const CounterLayout& c) {
    const float x0 = counterCellLeftX(plateTLx, cellIndex, scale, c);
    const float y0 = plateTLy + (kFreqBezelY + kFreqBezelPadY) * scale;
    return FreqRect{x0, y0, x0 + counterCellW(c) * scale, y0 + counterTubeH(c) * scale};
}
// The switch halves are laid out under the tube as they always were; on a
// layout without switches nothing asks for them.
inline FreqRect switchRectForCell(float plateTLx, float plateTLy, int cellIndex, bool upperHalf,
                                  float scale, const CounterLayout& c) {
    const float x0 = counterCellLeftX(plateTLx, cellIndex, scale, c);
    const float areaTopY =
        plateTLy + (kFreqBezelY + kFreqBezelPadY + counterTubeH(c) + kFreqTubeSwitchGap) * scale;
    const float y0 = upperHalf ? areaTopY : areaTopY + kFreqSwitchHalfH * scale;
    return FreqRect{x0, y0, x0 + counterCellW(c) * scale, y0 + kFreqSwitchHalfH * scale};
}

// --- HOW A DIGIT CELL IS PAINTED -------------------------------------------
//
// WHY THIS IS A SETTING AT ALL. GitHub issue #1: "Would be nice to be able to
// swap the frequency display for easier to read display? Maybe a neon effect
// or something that stands out." The Nixie plate is the deck's own face and
// stays the default, so nobody's application changes under them; the two new
// styles trade the reference's glass, mesh and ghost cathode for a figure
// that is simply bigger and higher in contrast.
//
// ONLY THE PAINT INSIDE A TUBE RECTANGLE CHANGES. The rectangles above are
// the same for every style, so every gesture the counter has - the wheel over
// a tube, the typed editor, both switch halves, the MHz readout and the RCVR
// lamp - is untouched by the choice. The name plate, the screws, the bezel
// and the footer are the plate, not the cell, and they do not change either.
enum class TunerStyle {
    Nixie = 0,  // the plate as drawn since 0.88.0 - the default, unchanged
    Neon,       // a large glowing figure on a near-black cell
    Plain,      // a large plain white figure on black, no glow at all
};

// THE NAME IS WHAT THE CONFIG FILE CARRIES, so it is the name that decides.
// An unknown or empty value is the DEFAULT, never a refusal: the file is
// user-editable and a typo must leave the application looking like itself
// rather than drawing nothing. Matching is exact and lower-case - the names
// are written by this application, not typed by a user.
inline TunerStyle tunerStyleFromName(const std::string& name) {
    if (name == "neon") { return TunerStyle::Neon; }
    if (name == "plain") { return TunerStyle::Plain; }
    return TunerStyle::Nixie;
}

inline const char* tunerStyleName(TunerStyle style) {
    switch (style) {
        case TunerStyle::Neon: return "neon";
        case TunerStyle::Plain: return "plain";
        case TunerStyle::Nixie: break;
    }
    return "nixie";
}

// The three names in the order the menu offers them, so the picker and the
// config vocabulary cannot drift apart.
inline constexpr int kTunerStyleCount = 3;
inline const char* kTunerStyleNames[kTunerStyleCount] = {"nixie", "neon", "plain"};
// What the picker LABELS them. Separate from the stored names because the
// stored name is a token in a file and the label is prose on a bench panel.
inline const char* kTunerStyleLabels[kTunerStyleCount] = {
    FOX_TR_NOOP("Nixie tubes"), FOX_TR_NOOP("Neon"), FOX_TR_NOOP("Plain")};

// EVERY NUMBER ONE CELL IS PAINTED WITH, for one style. Kept here, with no
// ImGui dependency, so a later edit to the drawing cannot silently change a
// style's look: tests/test_tune_control.cpp pins all three sets, and the
// painters in app_window.cpp read every field from here rather than carrying
// literals of their own. Colours are 0xRRGGBB with a separate 8-bit alpha,
// because this header has no ImU32 and needs none.
struct TunerCellPaint {
    // The digit's pixel size as a fraction of the tube's height. 0.635 is
    // the Nixie plate's own figure (0.635 of a 40-unit tube = 25.4 px at
    // scale 1); the flat styles go much larger, which is the whole point of
    // the request - the figure, not the furniture, is what is read.
    float digitFrac = 0.635f;
    // Offset translucent copies of the glyph, drawn as rings around it to
    // stand in for a blur ImDrawList cannot do. 0 means no glow of any kind.
    int glowLayers = 0;
    // The outermost ring's offset in plate units (scaled by the bar's scale
    // at the call site). Inner rings step in evenly from here.
    float glowSpread = 0.0f;
    // How far out the soft disc behind the figure reaches, in plate units.
    // 0 means no disc.
    float haloUnits = 0.0f;
    unsigned digitRgb = 0xffb347u;     // the lit figure
    unsigned char digitAlpha = 255u;
    unsigned char dimAlpha = 96u;      // a leading zero, which carries no value
    // THE TIGHTEST GLOW RING - the one nearest the glyph, and so the brightest
    // one. Outer rings are this colour at a lower alpha. The Nixie's two
    // further shadows (the wider ring and the soft disc) are the reference's
    // own and stay with the painter; only their REACH (glowSpread, haloUnits)
    // is a parameter, because that is the part a style changes.
    unsigned glowRgb = 0xff8a1fu;
    unsigned char glowAlpha = 70u;
    unsigned cellRgb = 0x050403u;      // the cell's ground
    // Whether the cell carries the reference's glass: the rounded envelope,
    // the radial interior, the two mesh line sets and the ghost "8" cathode.
    // False draws a flat cell, which is what makes a figure at this contrast
    // legible at a glance.
    bool glassFurniture = true;
};

inline TunerCellPaint tunerCellPaint(TunerStyle style) {
    TunerCellPaint p;
    switch (style) {
        case TunerStyle::Nixie:
            // The values the plate has drawn with since 0.88.0, moved here
            // unchanged - the default must stay pixel-identical, so these are
            // transcriptions, not choices.
            p.digitFrac = 0.635f;
            p.glowLayers = 2;
            p.glowSpread = 3.0f;
            p.haloUnits = 10.0f;
            p.digitRgb = 0xffb347u;
            p.digitAlpha = 255u;
            p.dimAlpha = 96u;
            p.glowRgb = 0xff8a1fu;  // "0 0 6px #ff8a1f", the tightest shadow
            p.glowAlpha = 70u;
            p.cellRgb = 0x050403u;  // the glass gradient's own outer colour
            p.glassFurniture = true;
            break;
        case TunerStyle::Neon:
            // CYAN, NOT AMBER. The amber IS the Nixie, and a setting whose
            // two positions look like the same lamp at two brightnesses is
            // not a setting anybody can see working. Cyan on near-black is
            // also the highest-contrast pairing available here, which is
            // what the request actually asked for.
            p.digitFrac = 0.84f;
            p.glowLayers = 3;
            p.glowSpread = 4.5f;
            p.haloUnits = 7.0f;
            p.digitRgb = 0xd6feffu;  // the tube's own near-white core
            p.digitAlpha = 255u;
            p.dimAlpha = 70u;
            p.glowRgb = 0x00d0ffu;
            p.glowAlpha = 90u;
            p.cellRgb = 0x04070au;
            p.glassFurniture = false;
            break;
        case TunerStyle::Plain:
            // NO DECORATION AT ALL. White on black at the same size as the
            // neon figure: the reading for somebody who wants the number and
            // nothing else, and the one style that cannot be accused of
            // costing contrast for atmosphere.
            p.digitFrac = 0.84f;
            p.glowLayers = 0;
            p.glowSpread = 0.0f;
            p.haloUnits = 0.0f;
            p.digitRgb = 0xffffffu;
            p.digitAlpha = 255u;
            p.dimAlpha = 80u;
            p.glowRgb = 0xffffffu;
            p.glowAlpha = 0u;
            p.cellRgb = 0x000000u;
            p.glassFurniture = false;
            break;
    }
    return p;
}

// --- The deck's fixed cluster, and the two meters at the bar's right --------
//
// kDeckCoreW is the width of the fixed cluster on the top bar - transport
// button through the last dial - in the deck's reference units at scale 1.
// It is the number the bar shrinks against on a narrow window and the number
// the meters must clear on a wide one; app_window.cpp reads it as kCoreW and
// places the dials from the same figure. Kept here, with no ImGui dependency,
// so the meters rule below can be checked against it without an open frame.
// 958 with the tuning knob on the deck; 888 since 0.90.0 removed it; 999 since
// 0.99.74 put the GAIN and SQUELCH dials in front of VOLUME: the figure is the
// last dial's tick arc plus its edge pad, rounded up to a whole unit, and the
// static_assert beside deckVolumeCx below holds it to exactly that arithmetic.
inline constexpr float kDeckCoreW = 999.0f;

// The narrowest client area run() lets the OS window reach. The bar's floor
// scale (kBarMinScale in app_window.cpp) is a promise about the volume dial
// that only holds if the window cannot go narrower than the dial needs, and
// the static_assert beside that scale ties the two together. 694 with the
// tuning knob on the deck; 624 since 0.90.0 removed it.
inline constexpr int kDeckMinWindowW = 624;

// THE BAR AT FIRST LAUNCH. run() creates a 1280 x 720 window and then takes
// the caption off its style (win_frame), which leaves a client area of
// 1282 x 745 (the diagnostic log's "frame: caption removed; ... client
// 1282x745"); the cabinet keeps a 22-unit rail (kRailMinMargin - the
// fraction-of-height margin comes out smaller than that at this size) plus
// the 3 px its bevel takes, each side, before the bar is drawn. So the bar a
// fresh install opens with is 1232 wide, and the meters rule is asked to
// pass at exactly that width: the owner's complaint on 0.89.0 was that the
// SAMPLE RATE and FRAME TIME meters were not on the deck until the window
// was widened or maximised, because the rule then wanted 1320.
inline constexpr float kFirstLaunchClientW = 1282.0f;
inline constexpr float kFirstLaunchBodyInset = 22.0f + 3.0f;
inline constexpr float kFirstLaunchBarW = kFirstLaunchClientW - 2.0f * kFirstLaunchBodyInset;

// The two bench meters, SAMPLE RATE and FRAME TIME, in bar pixels: they are
// pinned to the bar's right edge and do not scale, so these are screen
// pixels as well as reference units.
inline constexpr float kMeterW = 126.0f;
inline constexpr float kMeterGap = 16.0f;           // brass between the two meters
inline constexpr float kMeterRightMargin = 34.0f;   // the second meter to the bar's right edge
inline constexpr float kMeterCoreClearance = 12.0f; // the fixed cluster's end to the first meter

// Where each meter's left edge sits, measured from the bar's own left edge.
inline constexpr float meter2XOnBar(float barW) { return barW - kMeterRightMargin - kMeterW; }
inline constexpr float meter1XOnBar(float barW) { return meter2XOnBar(barW) - kMeterGap - kMeterW; }

// WHETHER THE METERS ARE DRAWN AT ALL. They are dropped on a narrow window
// rather than allowed to slide left into the volume dial (they are the least
// load-bearing things on the bar - both figures are also in the status
// column), and the rule is exactly "the first meter clears the fixed
// cluster by kMeterCoreClearance": nothing more, because the slack the old
// rule carried (110 units beyond the two meters) is what kept them off the
// deck at the default window.
//
// A THOUSANDTH OF A UNIT OF TOLERANCE (0.99.74), the one deckMetersFit has always
// had. deckScale shrinks the deck until the meters JUST fit, so the cluster as
// drawn (coreW * scale) lands exactly on the first meter's clearance, and a
// float product that comes out a hair over 734.00000 instead of 734 would say
// "no meters" here while the bar draws them - and the mute banner, asked for
// the middle by this rule, would be handed the strip the meters stand in. Until
// 0.99.74 only the enlarged counters were ever drawn at that exact edge (the
// sweep in tests/test_mute_banner.cpp found it at 2x, bar 1030); every counter
// is, now that the first-launch bar shows the meters by shrinking the deck.
inline constexpr bool metersFitOnBar(float barW, float coreW) {
    return meter1XOnBar(barW) >= coreW + kMeterCoreClearance - 1.0e-3f;
}

// THE MUTE BANNER'S STRIP. The banner takes the bar's open middle - from the
// fixed cluster to the first meter, or to the bar's right edge when the
// meters are not drawn - when that strip is at least kMuteBannerMinW wide,
// and the strip under the counter otherwise. Both are inside the bar and
// neither can reach the dial or the meters, which is the whole point: a
// warning that overlaps a control is a warning the user cannot act on.
inline constexpr float kMuteBannerMinW = 220.0f;
inline constexpr float kMuteBannerEdgeClearance = 12.0f;
inline constexpr float muteBannerMiddleW(float barW, float coreW) {
    const float from = coreW + kMuteBannerEdgeClearance;
    const float to = metersFitOnBar(barW, coreW) ? meter1XOnBar(barW) - kMeterGap
                                                 : barW - kMuteBannerEdgeClearance;
    return to - from;
}
inline constexpr bool muteBannerTakesTheMiddle(float barW, float coreW) {
    return muteBannerMiddleW(barW, coreW) >= kMuteBannerMinW;
}

// --- THE DECK AROUND A LAYOUT (themes, 2026-09-25) ------------------------------
//
// The bar's fixed measurements, which app_window.cpp places the deck from: the
// master divider, the plate's top, the clear brass under it and the bar's own
// 160 units. The counter stands 12 past the divider, its own divider 12 past
// the plate, and the volume dial 61 past that - so a wider plate moves the
// dial and the end of the cluster right by exactly its extra width.
inline constexpr float kDeckBarH = 160.0f;
inline constexpr float kDeckPlateTopY = 20.0f;
inline constexpr float kDeckPlateFootMarginY = 10.0f;
inline constexpr float kDeckMasterDividerX = 384.0f;

// THE BIAS TEE KEY (2026-09-25), in the MASTER compartment under the lamp row:
// a square illuminated key at the lamps' own left edge, its engraved caption
// beside it, running no further than the compartment's divider less the same
// 6 units the lamps keep. Drawn only while the open radio has a bias tee
// (core/bias_tee.hpp). The lamp row's words end 111 units down at full size
// (the row at 86, lamp radius 7, 4 px and a 14 px caption), and the bar's
// foot rail stands 3 px above its 160: the key takes 122..142, with clear
// brass above and below it at every scale the bar is drawn at - the census
// (tests/test_theme_census.cpp) measures it against the lamps' words in every
// theme, and test_mute_banner / test_tune_control keep the banner off it.
inline constexpr float kDeckBiasKeyX = 150.0f;
inline constexpr float kDeckBiasKeyY = 122.0f;
inline constexpr float kDeckBiasKeySize = 20.0f;
// THE KEY IS NEVER DRAWN UNDER 12 PIXELS (0.99.74), whatever the deck's scale: at the bar's
// old floor (0.62) its 20 units were 12.4 px; the floor fell to 0.57 when the GAIN and
// SQUELCH dials widened the cluster, and 20 units would have been 11.4 px at the smallest
// window. The key grows by the difference downwards (clear of the rail at every scale:
// tests/test_bias_key.cpp measures it).
inline constexpr float kDeckBiasKeyMinPx = 12.0f;
inline constexpr float kDeckBiasCaptionGap = 8.0f;
inline constexpr float kDeckBiasRightX = kDeckMasterDividerX - 6.0f;
static_assert(kDeckBiasKeyY + kDeckBiasKeySize + 10.0f <= kDeckBarH,
              "the bias tee key must stand clear of the deck's foot rail");
static_assert(kDeckBiasKeyY >= 86.0f + 7.0f + 4.0f + 14.0f + 6.0f,
              "the bias tee key must stand clear of the lamp row's words at full size");
// The whole key and the room its caption may use, in deck units (scale 1): the
// part of the deck the mute banner's sweeps keep clear of.
inline FreqRect deckBiasKeyArea() {
    return {kDeckBiasKeyX, kDeckBiasKeyY, kDeckBiasRightX, kDeckBiasKeyY + kDeckBiasKeySize};
}

inline float deckCounterDividerX(const CounterLayout& c) {
    return kDeckMasterDividerX + 12.0f + counterPlateW(c) + 12.0f;
}

// --- THE KNOB ROW: GAIN, SQUELCH, VOLUME (0.99.74) --------------------------------------------
//
// The tester, 2026-10-12: "Add a gain knob, just like the Volume knob at the top of the screen
// ... This area is also empty space" and "Add a Squelch knob ... I would put these knobs in the
// order of gain, squelch and volume just as that is the order the signal goes through the
// system." Three dials of ONE size, side by side past the counter's divider, each with its
// engraved caption above, its reading below and - under the first two - an AUTO key.
//
// ONE RADIUS FOR ALL THREE, 22 units, where the volume dial alone was 26. Three at 26 would need a
// pitch of about 80 for their tick arcs (35.9 units out each side) not to meet, 16 more units for
// each gap, in a cluster that already leaves the meters only ~30 units spare at the bar a fresh
// install opens with (deckScale now shrinks the deck to keep them there). At 22 the pitch is 72:
// the tick arcs (1.38 radii out, 30.4 units) end 11.2 units short of the next dial's, and the
// captions are fitted to the pitch (app_window.cpp) and not the other way about.
//
// THE FIRST DIAL STANDS 46 UNITS PAST THE DIVIDER (the volume dial stood 61 past it): its tick
// arc ends 15.6 units from the groove, and the cluster's tail (kDeckKnobEdgePad) is the old 6.
inline constexpr float kDeckKnobR = 22.0f;
inline constexpr float kDeckKnobPitch = 72.0f;
inline constexpr float kDeckKnobTickR = 1.38f;    // the tick arc's outer radius, in dial radii
inline constexpr float kDeckKnobFirstX = 46.0f;   // the first dial's centre past the counter's divider
inline constexpr float kDeckKnobEdgePad = 6.0f;   // the last dial's tick arc to the cluster's end
// Down the bar, in deck units (scale 1): the caption's top, the dials' centre line, the reading's
// top, and the AUTO key's top and height. The caption is a 14 px face from 33; the dial's tick arc
// (its 0-degree tick stands 30.4 above the centre line) starts under it at 49.6; the dial ends at
// 102; the reading is 104 down and, at the largest the readings size asks for (16 px at 1.4x is
// 22.4), ends at 126.4; the AUTO key is 127..144 and the lamp strip under it 146..148, with the
// bar's foot rail (160 less its 3 px) 9 units on. The volume dial stood at 82 with its caption at
// 42 and its reading at 118; the whole row moved up by 2 to 9 units to make room for the key.
inline constexpr float kDeckKnobCaptionY = 33.0f;
inline constexpr float kDeckKnobCy = 80.0f;
inline constexpr float kDeckKnobReadingY = 104.0f;
inline constexpr float kDeckAutoKeyY = 127.0f;
inline constexpr float kDeckAutoKeyH = 17.0f;
inline constexpr float kDeckAutoKeyW = 2.0f * kDeckKnobR;  // as wide as the dial it is under
static_assert(kDeckKnobCy - kDeckKnobTickR * kDeckKnobR >= kDeckKnobCaptionY + 14.0f + 2.0f,
              "the dials' tick arcs must stand clear of their captions at full size");
static_assert(kDeckAutoKeyY + kDeckAutoKeyH + 10.0f <= kDeckBarH,
              "the AUTO keys must stand clear of the deck's foot rail");
static_assert(kDeckAutoKeyY >= kDeckKnobReadingY + 22.4f,
              "the AUTO keys must stand clear of the readings at their largest size");
static_assert(kDeckKnobReadingY >= kDeckKnobCy + kDeckKnobR,
              "the readings must stand under the dials");

inline float deckGainCx(const CounterLayout& c) { return deckCounterDividerX(c) + kDeckKnobFirstX; }
inline float deckSquelchCx(const CounterLayout& c) { return deckGainCx(c) + kDeckKnobPitch; }
inline float deckVolumeCx(const CounterLayout& c) { return deckSquelchCx(c) + kDeckKnobPitch; }
// Where the cluster ends for the 1x counter, from the last dial's tick arc: kDeckCoreW is this
// rounded up to a whole unit, and the assert keeps the two from drifting apart.
inline constexpr float kDeckKnobRowEndX = kDeckMasterDividerX + 12.0f + kFreqPlateW + 12.0f +
                                          kDeckKnobFirstX + 2.0f * kDeckKnobPitch +
                                          kDeckKnobTickR * kDeckKnobR + kDeckKnobEdgePad;
static_assert(kDeckCoreW >= kDeckKnobRowEndX && kDeckCoreW - kDeckKnobRowEndX < 1.0f,
              "kDeckCoreW must be the last dial's tick arc plus its edge pad, rounded up");
inline float deckCoreW(const CounterLayout& c) {
    return kDeckCoreW + (counterPlateW(c) - kFreqPlateW);
}
// THE HEIGHT A LAYOUT'S BAR WOULD NEED at scale 1: today's plate and the 2x
// plate without switches both stand inside 160; the 2x plate WITH its
// switches is 161 tall and would need 191 - which deckScale does not allow,
// drawing that deck at 160/191 instead.
inline float deckBarH(const CounterLayout& c) {
    return std::max(kDeckBarH, kDeckPlateTopY + counterPlateH(c) + kDeckPlateFootMarginY);
}
// What the two meters take at the bar's right, in screen pixels (they do not
// scale): the clearance from the cluster, both faces, the gap between and the
// right margin.
inline constexpr float kDeckMeterReserve =
    kMeterCoreClearance + 2.0f * kMeterW + kMeterGap + kMeterRightMargin;

// THE BAR'S SCALE for a layout. The bar shrinks when the window is narrower
// than the cluster, and the meters are dropped where they do not fit. NO
// COUNTER MAY COST THE METERS: the enlarged one's cluster is wider, and at
// 1280 x 720 the meters would no longer fit beside it, so the whole deck is
// drawn smaller - figures, dials, lamps and all, never below minScale - until
// they do. SINCE 0.99.74 THAT IS EVERY COUNTER, not only the enlarged one: the
// GAIN and SQUELCH dials made today's cluster 999 units wide, and the meters
// need 314 more, which is 1313 against the 1232 a fresh install opens with. The
// meters were a complaint once (0.89.0: "on first launch you don't see the
// sample rate or the frame time meters"), so the deck gives up 8% of its size
// at that window instead of the meters. At a window wide enough for both (a
// bar of about 1313 for the 1x counter) it is drawn at full size.
inline float deckScale(float availW, const CounterLayout& c, float minScale) {
    const float coreW = deckCoreW(c);
    float s = 1.0f;
    if (availW > 0.0f && availW < coreW) { s = std::max(minScale, availW / coreW); }
    if (availW > 0.0f) {
        const float room = (availW - kDeckMeterReserve) / coreW;
        if (room < s) { s = std::max(minScale, room); }
    }
    // AND THE BAR IS NEVER DRAWN TALLER THAN TODAY'S. The owner's words on the
    // plate's first cut, which still bind: "we don't want to affect the size of
    // the top bar". A plate that needs a taller bar (2x with its switches) is
    // drawn smaller instead - and the body below keeps every pixel it had, so
    // no status card is pushed off the column (the theme census caught
    // exactly that at 1280 x 720 before this line existed).
    const float tall = deckBarH(c);
    if (tall > kDeckBarH) { s = std::min(s, kDeckBarH / tall); }
    return s;
}
// Whether the meters are drawn: the cluster is always measured at the scale
// it is actually drawn at - both the reference (deckCoreW(c) == kDeckCoreW
// for the 1x counter, so this is an identity there at scale == 1, exactly
// today's rule) and the interface-scale factor folded into `scale` by
// drawToolbar. UNIFIED FROM TWO BRANCHES (2026-09-28): the 1x-counter branch
// used to compare against the UNSCALED kDeckCoreW regardless of `scale`,
// which was harmless while `scale` only ever meant "this narrow a window"
// (deckScale never exceeds 1) but would have let the meters overlap the
// cluster the moment `scale` could also mean "this large an interface"
// (uiscale::factor() can exceed 1) - meaning meters shown while the cluster
// itself had already grown into their space.
inline bool deckMetersFit(float barW, const CounterLayout& c, float scale) {
    return meter1XOnBar(barW) >= deckCoreW(c) * scale + kMeterCoreClearance - 1.0e-3f;
}

// --- WHERE THE BANNER GOES WHEN THE MIDDLE IS TAKEN (repair rounds, 2026-09-25) -----
//
// The first fallback was a fixed point, (300, 124) in deck units - the strip
// "under the counter" - and there is no such strip: the plate stands 121 of
// the bar's 160 units tall, so that point lies on the plate's switch row and
// footer. Today's bench put the banner over its own UP / DN switches at
// 1280 x 720 (0.99.35 already did), and Bench Classic XL, whose 2x cluster
// leaves no middle at 1600 x 1000 either, laid it across the enlarged tubes.
//
// The second fallback moved it off the deck and CLIPPED it to its new place,
// shrinking the whole line to fit - and the clip took the "Stop plugin" key:
// on today's default 1280 x 720 window two decoders named drew it at 9 px,
// three cut it to "Stop p", four removed it. A clipped ImGui item cannot be
// clicked, so the banner offered no working way to do what it asks.
//
// SO THE KEY IS PLACED FIRST AND THE WORDS GET WHAT IS LEFT. The banner takes
// one of three places that are OFF every part of the deck, in bar-relative
// screen pixels:
//   0  THE MIDDLE, exactly as 0.99.35 drew it, when it holds the whole banner
//      (and the rule's 220): words and key on one line at (cluster end + 12,
//      62 units down), the words one item spacing in;
//   1  OVER THE METERS: the strip across the bar's top, right of the cluster,
//      above the meter faces (which stand 28 px down) - or down to the
//      middle's line when the meters are not drawn;
//   2  THE MASTER CLUSTER'S HEAD: the clear brass above the MASTER caption
//      (52 units down) and right of the transport, left of the divider.
// In 1 and 2 the banner is laid out on one line (words, then the key) or on
// two (the words over the key), at the bar's own font size or a whole pixel
// or more smaller - never below kMuteKeyMinPx, the size at which a key's label
// is still read at a glance. The KEY IS ALWAYS WHOLE inside its place, and it
// takes the LARGEST size any place and arrangement allows - the key is what the
// banner is for. The words then take their own size, no larger than the key's
// and no smaller than the floor, the largest at which the whole sentence fits
// beside or above the key; when it fits nowhere, they keep the key's size and
// are SHORTENED WITH AN ELLIPSIS (app_window.cpp puts the full sentence in a
// tooltip over both the words and the key). Between arrangements: the larger
// key, then the whole sentence, then the larger words, then more of them.
// (The first cut shared one size between them, and on Linux's narrower face
// four names in English shrank the key to 13 px to show the sentence whole.)
//
// THE WIDTHS ARE MEASURED AT EACH SIZE, not scaled from the bar's: a face's
// advances do not shrink in proportion (at 15 px a key came out 1.4 px wider
// than 15/17 of its 17-px width, and a key laid out from the scaled figure ran
// past its place by exactly that). tests/test_mute_banner.cpp holds all of it
// against every catalogue's real widths in every theme's typeface.
inline constexpr float kMuteKeyMinPx = 13.0f;
inline constexpr float kMeterTopPx = 28.0f;        // the meters' top edge below the bar's
inline constexpr float kMuteBannerLineGap = 1.0f;  // between the words and the key, two lines
inline constexpr int kMuteBannerMaxSizes = 16;

// The banner measured at one font size: the sentence and the key's label.
struct MuteBannerSize {
    float px = 0.0f;
    float wordsW = 0.0f;
    float keyLabelW = 0.0f;
};

// The sizes the banner may be drawn at: the bar's own `lineH`, then a whole
// pixel smaller at a time down to kMuteKeyMinPx. Returns how many (at least 1).
inline int muteBannerSizes(float lineH, float* px, int max) {
    int n = 0;
    for (float s = lineH; n < max && (n == 0 || s >= kMuteKeyMinPx - 1.0e-3f); s -= 1.0f) {
        px[n++] = s;
    }
    return n;
}

struct MuteBannerLayout {
    int slot = 0;            // 0 middle, 1 over the meters, 2 the master cluster's head
    int lines = 1;           // 1: words then key; 2: words over the key
    float px = 0.0f;         // the font size the KEY is drawn at
    float wordsPx = 0.0f;    // the font size the words are drawn at (never above px)
    // The place, bar-relative pixels: everything is drawn clipped to it, and
    // everything is laid out inside it.
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    // The words' top-left and the width they are drawn in: all of them when
    // wordsWhole, else as many as fit before an ellipsis (0: none are drawn,
    // the room left being too small to say anything in).
    float wordsX = 0.0f, wordsY = 0.0f, wordsDrawnW = 0.0f;
    bool wordsWhole = true;
    // The key, whole: its top-left, its width (label plus padding) and height.
    float keyX = 0.0f, keyY = 0.0f, keyW = 0.0f, keyH = 0.0f;
};

// barW / scale: the bar's width and the deck's scale; coreW: the fixed
// cluster's width in deck units; coreScaled: measure the middle rule against
// the cluster as drawn (the 2x counter) rather than today's 1x rule;
// metersShown: whether the two meters are on the bar. sizes[0..n) are the
// banner measured at muteBannerSizes(), largest (the bar's font) first;
// keyPadX is the key's horizontal padding and gap the item spacing - neither
// changes with the font.
inline MuteBannerLayout layoutMuteBanner(float barW, float scale, float coreW, bool coreScaled,
                                         bool metersShown, const MuteBannerSize* sizes, int n,
                                         float keyPadX, float gap) {
    MuteBannerLayout best;
    if (n <= 0) { return best; }
    const MuteBannerSize& full = sizes[0];
    const float keyW1 = full.keyLabelW + 2.0f * keyPadX;
    const float bannerW = gap + full.wordsW + gap + keyW1;
    const float ruleCoreW = coreScaled ? coreW * scale : coreW;
    const float clusterEnd = coreW * scale + kMuteBannerEdgeClearance;
    // 0 - the middle, exactly where and how it always went when it fits.
    if (muteBannerMiddleW(barW, ruleCoreW) >= std::max(kMuteBannerMinW, bannerW)) {
        best.slot = 0;
        best.px = full.px;
        best.wordsPx = full.px;
        best.x0 = clusterEnd;
        best.y0 = 62.0f * scale;
        best.x1 = clusterEnd + bannerW;
        best.y1 = best.y0 + full.px;
        best.wordsX = clusterEnd + gap;
        best.wordsY = best.y0;
        best.wordsDrawnW = full.wordsW;
        best.keyX = best.wordsX + full.wordsW + gap;
        best.keyY = best.y0;
        best.keyW = keyW1;
        best.keyH = full.px;
        return best;
    }
    struct Place {
        int slot;
        float x0, y0, x1, y1;
    };
    // 1 - across the top, right of the cluster, clear of the meter faces.
    // 2 - the master cluster's head: past the transport (74 + 46 units, and
    // clear metal), short of the divider, above the MASTER caption.
    //
    // THE METERS' TOP EDGE IS 28 UNITS DOWN, NOT 28 PIXELS (0.99.74): drawToolbar
    // draws the meter faces at 28 * scale, which is 28 px at scale 1 only. The strip
    // ends 2 px above that, so it ends higher when the deck is drawn smaller - and
    // the deck is drawn smaller at the very bar a fresh install opens with now (0.92
    // for today's counter, 0.77 for the enlarged ones), where a strip that still
    // ended at 26 px put the banner's key across the faces by up to two pixels
    // (tests/test_theme_census.cpp, Bench Classic XL at 1280 x 720).
    const Place places[2] = {
        {1, clusterEnd, 3.0f,
         metersShown ? barW - kMeterRightMargin : barW - kMuteBannerEdgeClearance,
         metersShown ? kMeterTopPx * scale - 2.0f : 62.0f * scale},
        {2, 130.0f * scale, 4.0f * scale, (kDeckMasterDividerX - 6.0f) * scale, 48.0f * scale},
    };
    bool have = false;
    float bestShown = -1.0f;
    for (const Place& p : places) {
        const float w = p.x1 - p.x0 - 2.0f;  // a pixel's margin each side
        const float h = p.y1 - p.y0;
        if (w <= 0.0f || h <= 0.0f) { continue; }
        for (int lines = 1; lines <= 2; ++lines) {
            // THE KEY FIRST: the largest size at which it is whole here - on two
            // lines, with room above it for a line of words at the floor.
            int k = -1;
            for (int i = 0; i < n && k < 0; ++i) {
                const MuteBannerSize& z = sizes[i];
                if (z.px < kMuteKeyMinPx - 1.0e-3f) { break; }
                const float kw = z.keyLabelW + 2.0f * keyPadX;
                const float tall =
                    lines == 1 ? z.px : z.px + kMuteBannerLineGap + kMuteKeyMinPx;
                if (kw <= w && tall <= h) { k = i; }
            }
            if (k < 0) { continue; }  // the key cannot be whole and readable here
            const MuteBannerSize& kz = sizes[k];
            const float keyW = kz.keyLabelW + 2.0f * keyPadX;
            // THEN THE WORDS: the largest size - no larger than the key's, no
            // smaller than the floor - at which the whole sentence fits in what
            // the key leaves (beside it, or on the line above it).
            const float room = lines == 1 ? w - keyW - gap : w;
            const float lineRoom = lines == 1 ? h : h - kz.px - kMuteBannerLineGap;
            int wi = -1;
            for (int i = k; i < n && wi < 0; ++i) {
                const MuteBannerSize& z = sizes[i];
                if (z.px < kMuteKeyMinPx - 1.0e-3f) { break; }
                if (z.wordsW <= room && z.px <= lineRoom) { wi = i; }
            }
            const bool whole = wi >= 0;
            // Shortened, the words keep the key's size, or the largest their line holds.
            int si = k;
            while (!whole && si < n - 1 && sizes[si].px > lineRoom) { ++si; }
            const MuteBannerSize& wz = sizes[whole ? wi : si];
            float shown = whole ? wz.wordsW : std::max(0.0f, room);
            if (!whole && (room < 2.0f * wz.px || wz.px > lineRoom ||
                           wz.px < kMuteKeyMinPx - 1.0e-3f)) {
                shown = 0.0f;  // too little room to say anything in: the tooltip says it
            }
            // Ranked: the larger KEY first, then the whole sentence, then larger
            // words, then more of them; ties keep the earlier (one line, over
            // the meters).
            bool better = !have;
            if (have) {
                if (std::fabs(kz.px - best.px) > 1.0e-3f) {
                    better = kz.px > best.px;
                } else if (whole != best.wordsWhole) {
                    better = whole;
                } else if (std::fabs(wz.px - best.wordsPx) > 1.0e-3f) {
                    better = wz.px > best.wordsPx;
                } else {
                    better = shown > bestShown + 0.5f;
                }
            }
            if (!better) { continue; }
            have = true;
            bestShown = shown;
            MuteBannerLayout l;
            l.slot = p.slot;
            l.lines = lines;
            l.px = kz.px;
            l.wordsPx = wz.px;
            l.x0 = p.x0;
            l.y0 = p.y0;
            l.x1 = p.x1;
            l.y1 = p.y1;
            l.wordsWhole = whole;
            l.wordsDrawnW = shown;
            l.keyW = keyW;
            l.keyH = kz.px;
            const float left = p.x0 + 1.0f;
            if (lines == 1) {
                // One line, centred on the key's height; smaller words centred on it.
                const float top = p.y0 + std::max(0.0f, (h - kz.px) * 0.5f);
                l.wordsX = left;
                l.wordsY = top + (kz.px - wz.px) * 0.5f;
                l.keyX = shown > 0.0f ? left + shown + gap : left;
                l.keyY = top;
            } else {
                const float block = wz.px + kMuteBannerLineGap + kz.px;
                const float top = p.y0 + std::max(0.0f, (h - block) * 0.5f);
                l.wordsX = left;
                l.wordsY = top;
                l.keyX = left;
                l.keyY = top + wz.px + kMuteBannerLineGap;
            }
            best = l;
        }
    }
    if (!have) {
        // No place holds a readable key - which the bar's floor scale rules
        // out (test_mute_banner proves it from the narrowest window up). Draw
        // it at the smallest size in the master cluster's head regardless,
        // widening the place to hold it: a key a little past its place is
        // still a key, where a clipped one is not.
        const Place& p = places[1];
        const MuteBannerSize& z = sizes[n - 1];
        best.slot = p.slot;
        best.px = z.px;
        best.wordsPx = z.px;
        best.x0 = p.x0;
        best.y0 = p.y0;
        best.keyW = z.keyLabelW + 2.0f * keyPadX;
        best.keyH = z.px;
        best.x1 = std::max(p.x1, p.x0 + best.keyW + 2.0f);
        best.y1 = std::max(p.y1, p.y0 + z.px);
        best.wordsWhole = false;
        best.wordsDrawnW = 0.0f;
        best.keyX = p.x0 + 1.0f;
        best.keyY = p.y0;
    }
    return best;
}

// "A", "A and B", "A, B and C": the decoders a mute banner and its dialog name.
// Several data decoders running at once is an ordinary thing to do - ADS-B and
// AIS share no band but a user watching both has both running - and a message
// that named only the first would send them to stop a plugin that was not the
// whole reason.
inline std::string joinMuteNames(const std::vector<std::string>& names) {
    std::string s;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i > 0) { s += (i + 1 == names.size()) ? " and " : ", "; }
        s += names[i];
    }
    return s;
}

// joinMuteNames into a fixed buffer, for the engine's per-pass publish
// (FoxReceiverState::audioMutedBy), which has no std::string to spare: the
// same words and joins, cut on a whole character when the room is short,
// always NUL-terminated, and nothing allocated.
inline void joinMuteNamesInto(char* out, std::size_t cap, const std::vector<std::string>& names) {
    if (out == nullptr || cap == 0) { return; }
    std::size_t used = 0;
    const auto put = [&](const char* s, std::size_t n) {
        const std::size_t k = std::min(n, cap - 1 - used);
        std::memcpy(out + used, s, k);
        used += k;
    };
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i > 0) {
            const char* join = (i + 1 == names.size()) ? " and " : ", ";
            put(join, std::strlen(join));
        }
        put(names[i].data(), names[i].size());
    }
    out[used] = '\0';
    out[cascade::core::utf8Floor(out, used)] = '\0';
}

// --- WHAT A GAIN READS AS, and it is not always decibels --------------------
//
// THE DEFECT THIS EXISTS FOR. Every consumer of source::GainInfo lettered its
// number "%.1f dB" - the Source section's sliders, the RECEIVER card's
// "TUNER 30 dB +3 more", the scope deck's GAIN knob, and the browser's own
// gain row - because until the native Airspy R2/Mini every gain in FoxSDR
// really was decibels. The Airspy's five are register steps and table
// indices (source/device_source.hpp's GainUnit says why), so that panel
// showed "LNA 7.0 dB" for step 7: a wrong number carrying a wrong unit,
// which is worse than either alone because it reads as a measurement.
//
// Kept here, pure and with no ImGui, for the same reason as the rest of this
// header: four call sites in two translation units have to agree about how a
// gain is lettered, and a test can pin both units without a radio on the desk
// - which matters more than usual, since there is no Airspy on this bench and
// these functions are the only proof the Steps case is rendered at all.
//
// The wire word is here too so the browser and the desktop cannot drift: the
// JSON's "unit" field is this string.
inline const char* gainUnitWire(cascade::source::GainUnit unit) {
    return unit == cascade::source::GainUnit::Steps ? "step" : "dB";
}

// ...and the way back, for an interface that reads the engine API's GAINS list
// (API 0.3, the entry's `detail` is this word): "step" is the hardware's own
// steps, anything else - "dB", an empty word from an engine that predates it -
// is decibels, which is what a gain was before the Airspy.
inline cascade::source::GainUnit gainUnitFromWire(const char* token) {
    return token != nullptr && std::strcmp(token, "step") == 0 ? cascade::source::GainUnit::Steps
                                                               : cascade::source::GainUnit::Decibels;
}

// The ImGui slider's own format string. A step is a whole number and takes no
// unit; a decibel keeps the tenth it has always shown, because these radios
// quantise onto tenths and the slider reports the driver's readback.
inline const char* gainSliderFormat(cascade::source::GainUnit unit) {
    return unit == cascade::source::GainUnit::Steps ? "%.0f" : "%.1f dB";
}

// THE VALUE ALONE, as the card and the knob print it: "30 dB", or "7". Whole
// numbers in both cases - this is the glanceable readout, not the control.
inline std::string formatGainValue(double value, cascade::source::GainUnit unit) {
    char buf[32];
    std::snprintf(buf, sizeof(buf),
                  unit == cascade::source::GainUnit::Steps ? "%.0f" : "%.0f dB", value);
    return buf;
}

// NAME AND VALUE: "TUNER 30 dB", "LNA 7". One space, and nothing else - the
// RECEIVER card appends its own "+3 more" after this.
inline std::string formatGain(const std::string& name, double value,
                              cascade::source::GainUnit unit) {
    return name + " " + formatGainValue(value, unit);
}

// --- The Source section's device scan: never while a radio is open ---------
//
// THE 0.90.0 FIELD FAULT (crash store, 2026-09-09, a NESDR SMArt v5 on
// Windows 10.0.26200; absorbed by the vendor-call guard, so the process
// survived and the log is complete). The radio had streamed at 2.4 MS/s for
// two minutes. Then the user opened the Source section for the first time
// that session, which ran the device scan: UHD's banner appears in the log at
// 23:27:11 (the child process loading every vendor module), and twelve
// seconds later the next control call - a sample-rate change - died in
// ntdll's RtlEnterCriticalSection on a critical section libusb had already
// freed, inside rtlsdr.dll, under our own setSampleRateHz.
//
// WHAT THE SCAN DOES TO A STREAMING DONGLE. SoapyRTLSDR's find routine calls
// rtlsdr_get_device_usb_strings on every dongle (a NEW libusb context, open,
// read the strings, close) and then probes each one with rtlsdr_open +
// rtlsdr_close to say "available" - and rtlsdr_open runs the full demodulator
// reset and tuner initialisation. FoxSDR has refused the IN-PROCESS walk
// while a radio is open since 0.62.1 (SoapySource::enumerateInProcess,
// adjudicated fix #1), but the normal scan runs in a child process, whose
// probe opens and resets the same dongle from outside, with our stream live
// on it. The child is a different process; the dongle is the same dongle.
//
// So the scan is DEFERRED while a device is open - the app's own (deviceOpen:
// a SoapySource installed in the pipeline, or an open resolving on its
// worker) - and while another scan is already running. The section keeps the
// list it has, the Refresh key says why it is disabled, and the next draw
// after the radio closes scans as it always did. Pure, so the gate is
// checkable without a device, a pipeline or an ImGui frame; every caller of
// AppWindow::scanSoapy() (the combo's lazy first scan, Refresh, and the web
// interface's scanDevices) goes through it.
inline bool deviceScanAllowed(bool deviceOpen, bool scanPending, bool openPending) {
    return !deviceOpen && !scanPending && !openPending;
}

// --- Reopening a radio whose driver faulted, once ---------------------------
//
// The same field report, the other half. The fault was absorbed, the device
// was condemned (SoapySource's dead-device policy: never call a driver that
// has faulted), and the radio stayed dead until FoxSDR was restarted - with
// the deck showing FAIL and the user's session otherwise intact. One
// automatic reopen is worth attempting: the driver's own object is what is
// condemned, and a fresh open through the same async path either brings the
// radio back or fails in the ordinary way, with the ordinary message.
//
// The conditions, each of which is load-bearing:
//   - deadByAbsorbedFault: the device is dead because a vendor call FAULTED
//     on our own call frame and the guard absorbed it. Not any other kind of
//     dead.
//   - !driverAbandoned: a WEDGED driver - an escape-path call that never came
//     back, or a driver lock that never answered - has one of this process's
//     threads still parked inside the module. A reopen would put a second
//     thread in there beside it, which is the 0.62.0 crash class; that device
//     stays dead and the message ("restart FoxSDR to use this radio again")
//     stands. SoapySource::deadReason() tells the two apart.
//   - !openPending && !scanPending: nothing else may be inside the driver
//     stack, and a reopen already in flight must not be doubled.
//   - the last attempt was kSoapyReopenHoldoffSec ago or more (lastAttemptSec
//     < 0 means never): ONE attempt, not a retry loop against a radio that is
//     really gone. A reopen that faults again condemns its own device the
//     same way, and this holds the next attempt off for a minute.
inline constexpr double kSoapyReopenHoldoffSec = 60.0;

inline bool autoReopenDue(bool deadByAbsorbedFault, bool driverAbandoned, bool openPending,
                          bool scanPending, double nowSec, double lastAttemptSec) {
    if (!deadByAbsorbedFault || driverAbandoned) { return false; }
    if (openPending || scanPending) { return false; }
    if (lastAttemptSec >= 0.0 && nowSec - lastAttemptSec < kSoapyReopenHoldoffSec) {
        return false;
    }
    return true;
}

// --- PREFER THE NATIVE DRIVER, AUTOMATICALLY --------------------------------
//
// THE USER HAS TO DO NOTHING. From 0.91.0 FoxSDR has its own RTL-SDR and
// HackRF drivers, from 0.92.0 an Airspy R2/Mini and an Airspy HF+, and from
// 0.93.0 an SDRplay RSP, a Mirics MSi2500 and an RX888 mk2 - our USB
// transport, our reader thread, our enumeration (see src/usb/usb_device.hpp
// for why: every crash report this product received from a USB radio in its
// first month landed inside somebody else's libusb, on a thread we did not
// create, behind a vendor module we could not fix).
// A user whose config says "driver=rtlsdr" saved that before any of it
// existed, and nobody is going to reopen the Source section to switch over.
//
// So the decision is made for them: when the saved source is a SoapySDR
// device whose driver key names a radio we now drive ourselves, and a native
// row is present for the SAME DONGLE, the native driver opens instead. The
// same rule fires when the user clicks a Soapy rtlsdr row in the dropdown
// while a native row exists for that serial - picking the radio should not
// also be picking which of two code paths reaches it.
//
// WHAT "THE SAME DONGLE" MEANS, and why it is not simply "any RTL-SDR". With
// two dongles plugged in, a config that says serial=00000002 must not be
// silently answered with serial=00000001: that is a different antenna on a
// different band, and the user would have no way to tell what happened. So a
// saved serial must match. A saved args string with NO serial (the bare
// "driver=rtlsdr" every hand-written config and most Soapy enumerations
// produce) names no particular dongle, so the first native row of that driver
// is the honest answer to it.
//
// Serial matching is case-insensitive, and a SUFFIX match counts - the long
// form of a HackRF serial is 32 hex digits and every tool that prints it
// prints the tail, so HackRfSource::open takes a suffix and this must agree
// with it or the rule would point at a device the driver then refuses. An
// Airspy HF+ needs one step more: Windows reports its serial as the whole USB
// string "AIRSPYHF SN:0123456789ABCDEF" while every other tool and every user
// quotes the sixteen hex digits, so both sides go through the driver's own
// normalisedSerial first - exactly as AirspyHfSource::open does.
//
// SEVEN DRIVER KEYS NOW, and "airspy" and "airspyhf" are matched WHOLE rather
// than by prefix: one is the prefix of the other, they are different USB ids
// and different radios, and answering a saved HF+ with an R2 would hand the
// user a receiver that cannot reach a single frequency they were listening to.
//
// Returns nothing when the rule does not apply, which is the common case and
// is not a failure: a B200, a LimeSDR, a saved generator, an RTL-SDR whose
// dongle is unplugged or is still on the DVB-T driver.
inline bool nativeSerialMatches(const std::string& nativeArgs, const std::string& wantSerial,
                                const std::string& driver) {
    std::string have = cascade::source::argValue(nativeArgs, "serial");
    std::string want = wantSerial;
    if (driver == "airspyhf") {
        have = cascade::source::normalisedSerial(have);
        want = cascade::source::normalisedSerial(want);
    }
    if (have.empty() || want.empty()) { return false; }
    const auto lower = [](std::string t) {
        for (char& c : t) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
        return t;
    };
    const std::string a = lower(have);
    const std::string b = lower(want);
    if (a == b) { return true; }
    // Suffix either way: the saved string may be the long form and the
    // enumerated one the short, or the other way round.
    if (a.size() > b.size()) { return a.compare(a.size() - b.size(), b.size(), b) == 0; }
    return b.compare(b.size() - a.size(), a.size(), a) == 0;
}

// WHAT A SoapySDR DRIVER NAME IS CALLED IN OUR OWN LIST, and for three of
// them the two words are not the same word.
//
// The rule used to compare the saved `driver=` straight against the native
// driver key, which worked only because SoapyRTLSDR, SoapyHackRF and the two
// Airspy modules happen to publish exactly the names we chose. The three
// drivers added in 0.93.0 do not:
//
//   driver=sdrplay  is SoapySDRPlay3   -> our "sdrplay"   (the same word, and
//                                         it is here so the list is complete)
//   driver=miri     is SoapyMiri       -> our "mirisdr"
//   driver=sddc     is SoapySDDC       -> our "rx888"
//
// The module's spelling is the one in the user's saved config and is not ours
// to choose, so the translation lives here, once, with the module that
// publishes each name written beside it. An unknown name maps to nothing,
// which is what leaves a B200 or a LimeSDR alone.
//
// The Pluto is deliberately absent. SoapyPlutoSDR addresses a board by URI
// rather than by serial, so there is no "is this the same physical radio"
// comparison to make - and with no USB serial on either side, answering a
// saved Soapy Pluto with our row would be a guess dressed up as a match.
//
// The table itself lives in core/patch_devices.hpp (nativeFamilyForSoapyDriver),
// because the patch page's one-device-one-radio rule needs the same answer.
inline std::string nativeKeyForSoapyDriver(const std::string& soapyDriver) {
    return cascade::core::patch::nativeFamilyForSoapyDriver(soapyDriver);
}

inline std::optional<cascade::source::NativeDeviceInfo> preferNativeFor(
    const std::string& savedKind, const std::string& savedArgs,
    const std::vector<cascade::source::NativeDeviceInfo>& native) {
    // Only a SAVED SOAPY DEVICE is upgraded. A saved native device is already
    // native, and the generator and the IQ file are not radios.
    if (savedKind != "soapy") { return std::nullopt; }
    std::string soapyDriver = cascade::source::argValue(savedArgs, "driver");
    for (char& c : soapyDriver) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const std::string driver = nativeKeyForSoapyDriver(soapyDriver);
    if (driver.empty()) { return std::nullopt; }
    const std::string serial = cascade::source::argValue(savedArgs, "serial");
    const cascade::source::NativeDeviceInfo* first = nullptr;
    for (const cascade::source::NativeDeviceInfo& d : native) {
        if (d.driver != driver) { continue; }
        if (first == nullptr) { first = &d; }
        if (!serial.empty() && nativeSerialMatches(d.args, serial, driver)) { return d; }
    }
    // No serial saved: the first row of that driver IS the device the saved
    // args named, because the saved args named no particular one.
    if (serial.empty() && first != nullptr) { return *first; }
    return std::nullopt;
}

// THE ONE MESSAGE THE NATIVE OPEN IS ALLOWED TO GIVE UP ON, and it is a real
// dongle, not a hypothetical: one whose tuner chip the built-in driver does not
// drive. RtlSdrSource says so in as many words when it meets one. A user on one
// of those must not be left with a dead Source section when the SoapySDR path
// they were already using works perfectly - so the prefer-native open falls
// back to it, and says why.
//
// Matched on the distinctive middle of RtlSdrSource's own sentence in English,
// and on the whole sentence in the language in force (core/rtl_tuner_case.hpp,
// where the sentences live). A test pins them together.
inline constexpr const char* kTunerUnsupportedMarker = "tuner is not one this driver supports";

inline bool nativeOpenShouldFallBack(const std::string& error) {
    // The marker, or the driver's tuner sentences in the language in force (core/rtl_tuner_case.hpp): a translated sentence carries no English marker.
    return error.find(kTunerUnsupportedMarker) != std::string::npos || cascade::core::rtltuner::saysAny(error);
}

// WHETHER A SoapySDR FALLBACK PROVABLY OPENED THE DONGLE THE NATIVE ROW NAMED,
// so the converter set for that dongle may follow it (AppWindow's converter
// alias). Both keys are "<driver>|<args>" (core::converterRadioKey). Only a
// SERIAL settles it: SoapySDR given "driver=rtlsdr" alone opens whichever
// dongle it finds first, which with two plugged in need not be the one whose
// row the user picked - and carrying a 125 MHz converter onto a dongle with
// none would put every frequency 125 MHz out without a word. No serial, or
// serials that differ, is "not provably the same".
inline bool fallbackNamesTheSameDongle(const std::string& nativeKey,
                                       const std::string& soapyKey) {
    namespace pc = cascade::core::patch;
    const std::string soapySerial =
        cascade::source::argValue(pc::deviceArgs(soapyKey), "serial");
    if (soapySerial.empty()) { return false; }
    return nativeSerialMatches(pc::deviceArgs(nativeKey), soapySerial,
                               pc::deviceDriver(nativeKey));
}

// --- The saved radio outlives a restore that could not open it -------------

// ONE PLACE DECIDES WHICH SOURCE KINDS ARE NATIVE DRIVERS. There are nine of
// them (the rtl_tcp client, "rtltcp", is the second one reached over a network, and the KiwiSDR client, "kiwisdr", the third), read by the config restore, the web remote's device match,
// makeDeviceSource's construction and the remembered-source rule below, and a
// list of string literals copied per call site is one chance per copy for an
// Airspy to become quietly unrestorable while everything else keeps working.
// It sits here rather than in app_window.cpp's anonymous namespace because
// the decisions in this file need it too - and because a rule kept in a .cpp
// is a rule no test can reach, which is the whole reason this header exists.
//
// "NATIVE" MEANS "FoxSDR's OWN DRIVER", NOT "OVER OUR WINUSB TRANSPORT", and
// the last two rows are why the distinction has to be written down. An RSP is
// reached through the vendor API the user installed and a Pluto over TCP to
// the board's own daemon - neither touches src/usb at all - but both are code
// this product wrote and can be held responsible for, both carry their own
// sourceKind, and both restore, save and switch through exactly the same
// paths as the six USB ones. Anything that needs "does this go through
// WinUSB" is asking a different question and must not use this list.
inline bool isNativeSourceKind(const std::string& kind) {
    return kind == "rtlsdr" || kind == "hackrf" || kind == "airspy" || kind == "airspyhf" ||
           kind == "sdrplay" || kind == "mirisdr" || kind == "rx888" || kind == "pluto" ||
           kind == "aor" || kind == "hydrasdr" || kind == "rtltcp" || kind == "kiwisdr" || kind == "rawiq" ||
           cascade::core::isWireBSourceKind(kind);   // wire-b second pass (item 33): the twelve radios of the wire-b source table save and restore like the rest
}

// WHAT TO CALL A RECORDING ON SCREEN: its own name, not the path it lives at.
//
// The Source section names a saved-but-not-open source in a combo preview one
// column wide and in one sentence beneath it, and an I/Q capture lives several
// folders down a drive that may not be plugged in. The folders are in
// sourceError_ for the person reading it; the name is what identifies the file
// at a glance.
//
// BOTH SEPARATORS, because the path came out of a config file that a user may
// have written by hand or carried from another machine, and a Windows path
// with forward slashes opens perfectly well. A path that ends in a separator
// names no file at all, so the whole string is given back rather than an empty
// caption: an odd-looking label says more than a blank one.
inline std::string fileNameOf(const std::string& path) {
    const std::size_t cut = path.find_last_of("/\\");
    if (cut == std::string::npos) { return path; }
    const std::string name = path.substr(cut + 1);
    return name.empty() ? path : name;
}

// THE SOURCE THE CONFIG NAMES, HELD OVER A SESSION THAT COULD NOT OPEN IT.
//
// The startup restore falls back to the signal generator when the saved radio
// does not open - the dongle unplugged, in use by another program, or a
// second copy of FoxSDR holding it, which is the case that found this - and
// that fallback is right: the session has to run on something. What was wrong
// is what the exit save then wrote. The live source is the generator, so the
// config went out as "siggen" with both args slots empty, and ONE session
// with the dongle out of its socket was enough for FoxSDR to forget the radio
// permanently: the next start had nothing to try, and the user had to find
// their receiver in the Source section again with nothing anywhere saying
// why it had gone.
//
// So a failed restore keeps these values and the save writes them in place of
// what is live (see sourceToSave). BOTH args slots travel, because they are
// different grammars for different openers and the next start needs both -
// soapyArgs is what the prefer-native rule reads, nativeArgs is what a native
// driver opens (see AppConfig::nativeArgs). The rate travels with them: the
// generator runs at a fixed 2 MS/s, and writing THAT back as the radio's rate
// would bring the dongle up next time at a rate the user never chose.
//
// The antenna and the bias tee need nothing here - the restore seeds those
// mirrors from the config before it attempts the open, so a failed open
// leaves them holding exactly what the file carried.
//
// AND THE SAME IS TRUE OF A SAVED I/Q FILE, which 0.93.0 left behind and
// 0.94.1 finishes. A recording is lost exactly the way a dongle is - an
// external drive unplugged, a folder renamed, a capture moved or deleted -
// and the file branch of the restore fell back to the generator with the path
// dropped as well: sourceKind went out as "siggen" and iqFilePath EMPTY,
// because that mirror is only filled by an open that succeeded. One session
// with the drive out and FoxSDR could no longer say which file it had been
// playing, let alone try it again. So a file travels here too, by its path,
// on exactly the terms a radio does.
struct RememberedSource {
    std::string kind;  // empty: nothing to remember, the live source is the truth
    std::string soapyArgs;
    std::string nativeArgs;
    std::string filePath;  // only ever set for kind "file"
    double sampleRateHz = 0.0;

    bool valid() const { return !kind.empty(); }
};

// WHAT A FAILED RESTORE IS ALLOWED TO REMEMBER: a source that names a
// PARTICULAR thing to open. A radio with args for its own family, or a file
// with a path. The generator names nothing (it is what the session already
// fell back to), and a kind with no args or no path of its own names no
// particular device or recording, so there is nothing there worth carrying
// into the next launch. Anything else returns an empty RememberedSource,
// which sourceToSave reads as "save what is live", i.e. exactly today's
// behaviour.
//
// BOTH ARGS SLOTS TRAVEL WITH A REMEMBERED FILE as well, untouched. They
// belong to a radio the user opened at some point before choosing the file,
// and a session that could not find the recording has learned nothing about
// the radio - blanking them would make a missing file take the dongle with
// it, which is the very bug this rule exists to stop, one source along.
inline RememberedSource rememberedSourceAfterFailedOpen(const std::string& savedKind,
                                                        const std::string& savedSoapyArgs,
                                                        const std::string& savedNativeArgs,
                                                        const std::string& savedFilePath,
                                                        double savedSampleRateHz) {
    RememberedSource keep;
    const bool soapy = (savedKind == "soapy") && !savedSoapyArgs.empty();
    const bool native = isNativeSourceKind(savedKind) && !savedNativeArgs.empty();
    // A PATH IS NOT ENOUGH ON ITS OWN: every config that ever played a file
    // carries iqFilePath so the box comes back filled in, and only a config
    // whose KIND is "file" was actually listening to it.
    const bool file = (savedKind == "file") && !savedFilePath.empty();
    // A SOUND CARD names its device in AppConfig::soundCard, which is saved
    // from the Source section's own settings whatever the live source is - so
    // the kind is all that has to be carried for the next launch to try the
    // same card again.
    const bool soundCard = (savedKind == "soundcard");
    if (!soapy && !native && !file && !soundCard) { return keep; }
    keep.kind = savedKind;
    keep.soapyArgs = savedSoapyArgs;
    keep.nativeArgs = savedNativeArgs;
    if (file) { keep.filePath = savedFilePath; }
    // A rate of zero is a config that never recorded one; the restore's own
    // open() treats it the same way, so do not write it back as if chosen.
    keep.sampleRateHz = savedSampleRateHz > 0.0 ? savedSampleRateHz : 0.0;
    return keep;
}

// WHICH SOURCE THE SAVE NAMES. The remembered source - a radio or an I/Q file
// - wins ONLY while the generator is what is running, which is the fallback
// state a failed restore leaves behind and nothing else. The moment any real
// source is installed (another radio opened, an I/Q file opened) the live
// values are the truth and are written, and a user who deliberately picks the
// generator has their remembered source dropped at the point they pick it,
// not here: a deliberate choice must still overwrite, exactly as it always
// has.
//
// The gate on the live kind is belt and braces for that clearing - a saved
// radio silently outliving an open one would be a far worse bug than the one
// this fixes.
struct SavedSource {
    std::string kind;
    std::string soapyArgs;
    std::string nativeArgs;
    std::string filePath;
    double sampleRateHz = 0.0;
};

inline SavedSource sourceToSave(const std::string& liveKind, const std::string& liveSoapyArgs,
                                const std::string& liveNativeArgs,
                                const std::string& liveFilePath, double liveSampleRateHz,
                                const RememberedSource& remembered) {
    SavedSource out;
    out.kind = liveKind;
    out.soapyArgs = liveSoapyArgs;
    out.nativeArgs = liveNativeArgs;
    out.filePath = liveFilePath;
    out.sampleRateHz = liveSampleRateHz;
    if (remembered.valid() && liveKind == "siggen") {
        out.kind = remembered.kind;
        out.soapyArgs = remembered.soapyArgs;
        out.nativeArgs = remembered.nativeArgs;
        // THE PATH ONLY WHEN THERE IS ONE TO REMEMBER, which is the same
        // guard the rate has and for the same reason. A remembered RADIO
        // carries no path, and the live iqFilePath is the box's own memory of
        // the last recording played - it describes no source choice, so a
        // failed radio restore must not blank it on its way past.
        if (!remembered.filePath.empty()) { out.filePath = remembered.filePath; }
        if (remembered.sampleRateHz > 0.0) { out.sampleRateHz = remembered.sampleRateHz; }
    }
    return out;
}

// --- The user's own presets (0.99.4) ----------------------------------------
//
// core/user_presets.hpp has what they are and why. This is the half that
// meets the plugin preset machinery: an index space a preset-bar key can
// record, the conversion to the CascadePreset applyPluginPreset takes, and
// the order the auto-preset decision sees.
//
// ONE INDEX SPACE, TWO SOURCES. A preset-bar key records (plugin key, index)
// and the safe point re-reads the preset from that pair (PendingPresetRequest
// above). A plugin's own presets use their RAW get() index, which the host
// caps at 16; a user preset is recorded as kUserPresetIndexBase + its ordinal
// among that plugin's user presets, so the two ranges can never meet and the
// safe point can tell from the number alone which table to re-read.
inline constexpr std::uint32_t kUserPresetIndexBase = 1000u;

inline bool isUserPresetIndex(std::uint32_t index) { return index >= kUserPresetIndexBase; }

// The ABI's CASCADE_DEMOD_* for the receiver's mode button index, in
// kModeNames order (NFM WFM AM DSB USB CW LSB RAW) - the exact inverse of the
// table applyPluginPreset uses, so a saved preset replays into the mode it
// was saved from. Anything outside 0..7 answers UNCHANGED.
inline std::uint32_t abiDemodForModeIndex(int modeIndex) {
    if (modeIndex < 0 || modeIndex > 7) { return CASCADE_DEMOD_UNCHANGED; }
    return static_cast<std::uint32_t>(modeIndex) + 1u;
}

// A user preset as the preset the apply path takes. flags 0: a user preset
// is an ABSOLUTE tuned frequency (tuneAbsoluteHz keeps the VFO offset and
// moves the device), which is also how it was measured when it was saved.
// sampleRateHz 0: the user saved a channel, not a device rate - a POCSAG
// channel saved at 2.4 MS/s must not drag the device back there on replay.
inline CascadePreset userPresetToCascade(const cascade::core::UserPreset& u) {
    CascadePreset ps{};
    ps.structSize = static_cast<std::uint32_t>(sizeof(CascadePreset));
    std::snprintf(ps.label, sizeof(ps.label), "%s", u.label.c_str());
    ps.frequencyHz = u.frequencyHz;
    ps.demodMode = u.demodMode <= CASCADE_DEMOD_RAW ? u.demodMode : CASCADE_DEMOD_UNCHANGED;
    ps.bandwidthHz = u.bandwidthHz;
    ps.sampleRateHz = 0.0;
    ps.flags = 0u;
    return ps;
}

// WHAT THE AUTO-PRESET DECISION SEES, IN ORDER: the user's presets first,
// then the plugin's own. autoPresetIndexOnStart applies element 0 unless the
// receiver already sits on ANY element, so this order is the whole feature:
// once a UK listener has saved 153.0500 against POCSAG, opening POCSAG tunes
// there instead of to DAPNET (the plugin's PRESET[0]), and opening it while
// already on 153.0500 - or on any of the plugin's own channels - tunes
// nowhere at all.
inline std::vector<CascadePreset> autoPresetCandidates(
    const std::vector<cascade::core::UserPreset>& user,
    const std::vector<CascadePreset>& plugin) {
    // An opt-in reception template configures the channel the user has already
    // chosen; saved frequency buttons remain explicit user actions.
    if (!plugin.empty() &&
        (plugin.front().flags & CASCADE_PRESET_KEEP_TUNED_ON_START) != 0u) {
        return plugin;
    }
    std::vector<CascadePreset> out;
    out.reserve(user.size() + plugin.size());
    for (const cascade::core::UserPreset& u : user) { out.push_back(userPresetToCascade(u)); }
    for (const CascadePreset& p : plugin) { out.push_back(p); }
    return out;
}

// A user preset as a preset-bar key's snapshot entry (the MutePreset list
// rebuildMuteStates builds): same lit rule as a plugin preset, recorded at
// kUserPresetIndexBase + ordinal.
inline cascade::core::MutePreset userPresetToMutePreset(const cascade::core::UserPreset& u,
                                                        std::size_t ordinal) {
    cascade::core::MutePreset mp;
    mp.frequencyHz = u.frequencyHz;
    mp.bandwidthHz = u.bandwidthHz;
    mp.deviceCentre = false;
    mp.index = kUserPresetIndexBase + static_cast<std::uint32_t>(ordinal);
    mp.label = u.label;
    return mp;
}

}  // namespace cascade::gui
