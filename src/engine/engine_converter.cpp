// engine_converter.cpp - the Engine's machinery from gui/app_window_converter.cpp, moved VERBATIM (engine
// extraction stage 3a, docs/engine-stage3.md): each definition is the
// window's, renamed AppWindow:: -> Engine::, with the few lines that reached
// into the window turned into calls on the host (engine_host.hpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/engine.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>
#include "core/diag_log.hpp"
#include "core/freq_converter.hpp"
#include "core/i18n.hpp"
#include "core/patch_devices.hpp"
#include "core/utf8_text.hpp"
#include "core/soundcard_panel.hpp"
#include "core/tune_control.hpp"

#include "core/audio_open.hpp"
#include "core/bias_tee.hpp"
#include "core/device_scan_plan.hpp"
#include "core/plugin_store_reasons.hpp"
#include "core/rate_follow_status.hpp"
#include "core/receiver_tables.hpp"
#include "core/running_view.hpp"
#include "core/source_fallback.hpp"
#include "core/tx_frequency.hpp"

namespace cc = cascade::core;

namespace cascade::engine {

// The helpers moved out of src/gui keep their namespace (cascade::gui), so
// the code that moved with them reads exactly as it did.
using namespace cascade::gui;
using cascade::i18n::tr;
using cascade::i18n::trId;

namespace {

// Sentences joined the way the language writes them: a space after an ASCII
// full stop, none after a CJK one ("。"), which is not followed by a space.
void appendSentence(std::string& msg, const std::string& next) {
    if (next.empty()) { return; }
    if (!msg.empty() && static_cast<unsigned char>(msg.back()) < 0x80u) { msg += ' '; }
    msg += next;
}

}  // namespace

std::string Engine::resolveConverterKey(const std::string& radioKey) const {
    const auto it = converterKeyAlias_.find(radioKey);
    return it == converterKeyAlias_.end() ? radioKey : it->second;
}

std::string Engine::converterRawKeyNow() const {
    // A SOUND CARD BY ITS CARD: it leaves deviceArgs_ empty, and "soundcard|"
    // would give every card one shared setting (gui::soundCardConverterKey).
    if (rx().sourceKind_ == "soundcard") {
        return cascade::gui::soundCardConverterKey(soundCardLive_.device, soundCardLive_.hostApi);
    }
    return cc::converterRadioKey(rx().sourceKind_, rx().deviceArgs_);
}

std::string Engine::converterRadioKeyNow() const {
    return resolveConverterKey(converterRawKeyNow());
}

cc::ConverterSetting Engine::converterForKey(const std::string& radioKey) const {
    // A patch radio names its card by the full name; the card's converter is
    // kept under its identity (gui::soundCardConverterKey - on Linux without
    // the ALSA card number), so the key is brought to that form first.
    // A patch radio playing an I/Q recording (0.99.40) uses the receiver's
    // converter for I/Q files (core::patch::converterKeyForDevice).
    const std::string key = cascade::gui::soundCardCanonicalKey(
        resolveConverterKey(cascade::core::patch::converterKeyForDevice(radioKey)));
    const cc::ConverterSetting stored = cc::converterFor(converters_, key);
    // What a sound card can have in front of it depends on its format
    // (gui::soundCardConverter): nothing for I/Q, a down-converter for real.
    std::string cardArgs;
    if (cascade::gui::soundCardKeyArgs(key, cardArgs)) {
        const cascade::source::SoundCardFormat f = cascade::gui::soundCardFormatForKey(
            cardArgs, rx().sourceKind_ == "soundcard", soundCardLive_, soundCard_);
        return cascade::gui::soundCardConverter(stored, f).effective;
    }
    return stored;
}

void Engine::noteConverterFallback(const std::string& nativeKey,
                                      const std::string& fallbackKey) {
    converterNotCarried_.erase(fallbackKey);
    if (nativeKey.empty() || nativeKey == fallbackKey) { return; }
    // A Soapy key with a converter of its own keeps it: the user set that one
    // for this very way of reaching the dongle. ONLY AN ACTIVE ONE counts - a
    // record left OFF (changeConverter stores Off too, to remember the LO) is
    // "none", and must not silently stop the radio's own converter applying.
    if (cc::converterActive(cc::converterFor(converters_, fallbackKey))) {
        converterKeyAlias_.erase(fallbackKey);
        return;
    }
    // ONLY THE SAME DONGLE, PROVABLY (gui::fallbackNamesTheSameDongle): with
    // no serial in the Soapy args SoapySDR may have opened a different dongle
    // from the one the native row named. Then nothing is carried, and the
    // Source section says so when the native radio had a converter to carry.
    if (!cascade::gui::fallbackNamesTheSameDongle(nativeKey, fallbackKey)) {
        converterKeyAlias_.erase(fallbackKey);
        if (cc::converterActive(cc::converterFor(converters_, nativeKey))) {
            converterNotCarried_.insert(fallbackKey);
            cascade::core::diagLogf("source: the SoapySDR fallback names no serial the native "
                                    "radio matches; its converter is not carried");
        }
        return;
    }
    // EDITS MADE WHILE THIS ALIAS IS IN FORCE ARE STORED UNDER THE NATIVE KEY
    // ONLY (converterRadioKeyNow resolves through it), never under the Soapy
    // one. Accepted: the dongle is the native radio, the native key is where
    // the next native open looks, and a later fallback aliases again and
    // finds the edit there. The Soapy key simply never gets a record of its
    // own this way.
    converterKeyAlias_[fallbackKey] = nativeKey;
    const cc::ConverterSetting s = converterForKey(fallbackKey);
    // Which way it is set, never a frequency (see changeConverter).
    cascade::core::diagLogf("source: the SoapySDR fallback keeps this radio's converter (%s%s)",
                            cc::converterModeKey(cc::converterActive(s) ? s.mode
                                                                        : cc::ConverterMode::Off),
                            s.inverted && cc::converterActive(s) ? ", inverted" : "");
}

std::optional<double> Engine::carriedAirCentre() {
    // AT THE RADIO, because that is where "no frequency" shows: a device that
    // was never tuned reads 0 Hz. The AIR figure is what is carried, and it
    // may be below 0 Hz (a VLF station with the VFO parked up, through an
    // up-converter) - which is a frequency, not the absence of one.
    if (rx().radioOps_.holds("frequency")) { return askedCentreHz(); }  // (a retune still with the radio is what the next one is given)
    if (!(rx().pipeline_.rawSource().centerFrequencyHz() > 0.0)) { return std::nullopt; }
    return rx().pipeline_.activeSource().centerFrequencyHz();
}

void Engine::applyConverterForSource() {
    rx().pipeline_.setConverter(converterForKey(converterRadioKeyNow()));
    converterHeldAir_.reset();   // a station held for the radio just replaced
    // THIS radio's crystal correction too (0.99.56, engine_ppm.cpp): every install site calls this, before any tune, which is exactly
    // where the correction has to be in force.
    applyPpmForSource();
    // THE SOURCE IS NOW WHOLLY INSTALLED, and this is the one step every
    // install, swap and close of it ends with: installSource() and the kind,
    // device and model assignments around it have all run, so the report context
    // is rendered HERE, from a state that agrees with itself (0.99.62). It used
    // to wait for the next once-a-second refresh, and a fault in the first read
    // of a radio the user had just opened - the most fault-prone moment of its
    // life - was written out describing the radio before it: three 0.99.59
    // reports said `source: siggen` and `device-open: no` beside a log line
    // saying a radio had opened. tests/test_diag_context_app.cpp holds that every
    // installSource() is followed by this call.
    refreshDiagContext();
    // (The LO field re-seeds from the radio now installed: the window sees the stored converter and the radio key move in the
    // state it reads - the pump move's step P2 took the host hook out.)
}

double Engine::radioHzForSource(const std::string& kind, const std::string& args,
                                   double airHz) const {
    return cc::radioFromAir(converterForKey(cc::converterRadioKey(kind, args)), airHz);
}

std::string Engine::converterName(const cc::ConverterSetting& s) const {
    const std::string lo = cc::converterHzText(s.loHz);
    std::string out;
    if (s.mode == cc::ConverterMode::Down) {
        cascade::core::formatUtf8(out,
                                  s.inverted ? tr("%s down-converter, spectrum inverted")
                                             : tr("%s down-converter"),
                                  lo.c_str());
    } else {
        cascade::core::formatUtf8(out,
                                  s.inverted ? tr("%s up-converter, spectrum inverted")
                                             : tr("%s up-converter"),
                                  lo.c_str());
    }
    return out;
}

// --- WHAT THE CONVERTER ROWS READ (API 0.3 8.3, window port group 4) -------------
// The rules the window's converterAliasNote, converterModesOffered,
// converterUnusableNote and converterStatusLine held, moved here so the rows
// can read them as facts. The two sentences stay in the window (translated
// there): what is decided here is only WHICH one, or none.

std::string Engine::converterAliasState() {
    const std::string raw = converterRawKeyNow();
    // Said until the user sets a converter here themselves.
    if (converterNotCarried_.count(raw) != 0 && !cc::converterActive(rx().pipeline_.converter())) {
        return "notCarried";
    }
    if (converterKeyAlias_.count(raw) == 0) { return {}; }
    if (!cc::converterActive(rx().pipeline_.converter())) { return {}; }
    return "carried";
}

std::string Engine::converterModesText() const {
    // A SOUND CARD (gui::soundCardConverter): none at all in I/Q mode - the
    // typed centre is the translation - and no up-converter in real mode.
    std::vector<cc::ConverterMode> modes;
    if (rx().sourceKind_ == "soundcard") {
        if (soundCardLive_.format == cascade::source::SoundCardFormat::IqStereo) { return {}; }
        modes = {cc::ConverterMode::Off, cc::ConverterMode::Down};
    } else {
        modes = {cc::ConverterMode::Off, cc::ConverterMode::Up, cc::ConverterMode::Down};
    }
    // The codes FOXAPP_OP_SET_CONVERTER takes: 0 off, 1 up, 2 down.
    std::string out;
    for (const cc::ConverterMode m : modes) {
        if (!out.empty()) { out += ','; }
        out += std::to_string(static_cast<int>(m));
    }
    return out;
}

bool Engine::converterUpIgnored() const {
    if (rx().sourceKind_ != "soundcard") { return false; }
    const cc::ConverterSetting stored = cc::converterFor(converters_, converterRadioKeyNow());
    return cascade::gui::soundCardConverter(stored, soundCardLive_.format).upRefused;
}

double Engine::converterRadioCentreHz() {
    // THE RADIO'S OWN READBACK, not a sum: the converter's status line exists so
    // that what the radio reports (its lights, another program, its own display)
    // is on the screen beside the air frequency the counter shows.
    return rx().pipeline_.rawSource().centerFrequencyHz();
}

std::string Engine::converterTuneNote(double requestAirHz, bool refused, double answeredAirHz,
                                         bool isPluginPreset, double userShiftHz) {
    const cc::ConverterSetting conv = rx().pipeline_.converter();
    if (!cc::converterActive(conv)) { return {}; }
    double rLo = 0.0;
    double rHi = 0.0;
    const bool hasRange = rx().device_ != nullptr && rx().device_->frequencyRangeHz(rLo, rHi);
    const std::string name = converterName(conv);
    const std::string air = cc::converterHzText(requestAirHz + userShiftHz);   // (KM2: the dial's figure)
    const double radioHz = cc::radioFromAir(conv, requestAirHz);

    std::string msg;
    if (!cc::airReachable(conv, requestAirHz)) {
        // The radio was never asked: the frequency it would need is 0 Hz or
        // below. Said whether or not the radio publishes a range - this one
        // is the converter's limit, not the radio's.
        cascade::core::formatUtf8(
            msg, tr("%s is out of reach through the %s: the radio would have to tune to 0 Hz or below."),
            air.c_str(), name.c_str());
    } else if (refused) {
        // The same rule as the plain sentence (core/tune_control.hpp,
        // tuneRefusedMessage): a refusal INSIDE the radio's range is a busy
        // driver, not a fact about the radio, and says nothing.
        if (!hasRange || !(rHi > rLo) || (radioHz >= rLo && radioHz <= rHi)) { return {}; }
        cascade::core::formatUtf8(
            msg, tr("This radio cannot tune to %s through the %s (%s at the radio) - it stayed where it was."),
            air.c_str(), name.c_str(), cc::converterHzText(radioHz).c_str());
    } else {
        if (std::fabs(answeredAirHz - requestAirHz) <= cascade::gui::kTuneMismatchToleranceHz) {
            return {};
        }
        cascade::core::formatUtf8(
            msg, tr("This radio cannot tune to %s through the %s (%s at the radio) - it answered %s."),
            air.c_str(), name.c_str(), cc::converterHzText(radioHz).c_str(),
            cc::converterHzText(answeredAirHz + userShiftHz).c_str());
    }
    // WHAT IS REACHABLE, in air terms: the radio's range seen through the
    // converter (or the converter's own limit when the radio publishes none).
    double aLo = 0.0;
    double aHi = 0.0;
    if (cc::airRangeHz(conv, hasRange, rLo, rHi, aLo, aHi)) {
        std::string range;
        if (std::isinf(aHi)) {
            cascade::core::formatUtf8(range, tr("Through the converter this radio reaches %s and up."),
                                      cc::converterHzText(aLo + userShiftHz).c_str());
        } else {
            cascade::core::formatUtf8(range, tr("Through the converter this radio reaches %s to %s."),
                                      cc::converterHzText(aLo + userShiftHz).c_str(),
                                      cc::converterHzText(aHi + userShiftHz).c_str());
        }
        appendSentence(msg, range);
    }
    if (isPluginPreset) {
        appendSentence(msg, tr("This preset needs a receiver that covers that band."));
    }
    return msg;
}

void Engine::changeConverter(const cc::ConverterSetting& s) {
    const std::string key = converterRadioKeyNow();
    std::optional<double> airBefore = carriedAirCentre();
    // THE STATION A RELABEL COULD NOT KEEP (see below), while the radio has
    // not moved since: switching a converter off from 17.2 kHz leaves the
    // dongle on 125.0172 MHz and the counter reading that, and switching it
    // straight back on must find 17.2 kHz again - not keep 125.0172 MHz on
    // the air and send the radio to 250.0172 MHz. A tune moves the radio
    // (and a source install clears this), so any later change starts afresh.
    const double radioNowHz = rx().pipeline_.rawSource().centerFrequencyHz();
    if (converterHeldAir_.has_value() && converterHeldAir_->key == key &&
        converterHeldAir_->radioHz == radioNowHz && airBefore.has_value()) {
        airBefore = converterHeldAir_->airHz;
    }
    converterHeldAir_.reset();
    // STORED EVEN WHEN OFF, so switching back on finds the LO the user typed
    // (sanitiseConverter keeps a valid LO whatever the mode).
    converters_[key] = cc::sanitiseConverter(s);
    const cc::ConverterSetting eff = converterForKey(key);
    rx().pipeline_.setConverter(eff);
    rx().tuneMismatchNote_.clear();

    // THE AIR FREQUENCY STAYS; THE RADIO FOLLOWS. On every change - on, off,
    // mode, LO, inversion - the station the user is listening to is kept (the
    // air centre, and with it the VFO's station) and the radio is retuned to
    // what the new setting makes of it. SYMMETRIC, which the rule before it
    // was not: that one relabelled unless the result fell below 0 Hz, so an LO
    // typo (125 -> 1250 MHz) moved the radio to 1250.0172 MHz while correcting
    // it (1250 -> 125) only relabelled the counter to 1125.0172 MHz, and the
    // station was gone; the quick LO keys moved the radio one way round and
    // relabelled the other (second review, probe P2).
    //
    // ONLY WHEN THE RADIO CAN GO THERE: above 0 Hz at the radio, and inside
    // the range the radio publishes. Otherwise it stays where it is, the
    // counter relabels to what it now hears, and the note says what the radio
    // reaches (converterTuneNote, or the plain sentence with the converter
    // off). No value in airBefore is a radio that was never tuned: there is
    // no station to keep, and the relabel is all there is.
    //
    // AN I/Q FILE IS NOT A RADIO. Its frequency is where the recording was
    // made; a converter set on it is there to relabel a recording made at the
    // radio's frequency, so a file always relabels. NOR IS A SOUND CARD: it
    // has no tuner to move (a real-mode card sits at rate/4, an I/Q card
    // where its external receiver is), so a converter in front of one only
    // relabels what it hears - asking it to retune would be refused and
    // said as "out of reach".
    if (airBefore.has_value() && rx().sourceKind_ != "file" && rx().sourceKind_ != "soundcard") {
        const double airHz = *airBefore;
        const double radioHz = cc::radioFromAir(eff, airHz);
        double rLo = 0.0;
        double rHi = 0.0;
        const bool hasRange =
            rx().device_ != nullptr && rx().device_->frequencyRangeHz(rLo, rHi) && rHi > rLo;
        const bool reachable = std::isfinite(radioHz) && radioHz > 0.0 &&
                               (!hasRange || (radioHz >= rLo && radioHz <= rHi));
        if (reachable) {
            rx().retuneCoalescer_.clearPending();
            applyRetuneNow(airHz);
        } else {
            converterHeldAir_ = ConverterHeldAir{key, airHz, radioNowHz};
            rx().tuneMismatchNote_ =
                cc::converterActive(eff)
                    ? converterTuneNote(airHz, /*refused=*/true, 0.0, /*isPluginPreset=*/false, rx().pipeline_.vfoOffsetHz())
                    : cascade::gui::tuneRefusedMessage(airHz, hasRange, rLo, rHi,
                                                       /*isPluginPreset=*/false, rx().pipeline_.vfoOffsetHz());
            // Where it fell, never the frequency (PRIVACY.md).
            cascade::core::diagLogf("source: converter change: the %s cannot follow the air "
                                    "frequency (%s); it stays where it was",
                                    rx().sourceKind_ == "soundcard" ? "sound card"
                                                               : rx().pipeline_.activeSource().name(),
                                    !(radioHz > 0.0) ? "0 Hz or below at the radio"
                                    : radioHz < rLo   ? "below its range"
                                                      : "above its range");
        }
    }
    // A new frequency as far as everything downstream is concerned (a relabel
    // is one too; applyRetuneNow already told them when the radio moved).
    rx().pipeline_.resetRds();
    runner().retune(rx().pipeline_.activeSource().centerFrequencyHz());   // (the scoped radio's decoders - stage 6)
    // Which way it was set, never a frequency (PRIVACY.md: what somebody
    // tunes to stays out of reports - an LO says which band they listen to).
    cascade::core::diagLogf("source: converter %s%s for the %s", cc::converterModeKey(eff.mode),
                            eff.inverted && cc::converterActive(eff) ? " (inverted)" : "",
                            rx().sourceKind_.c_str());
}

}  // namespace cascade::engine
