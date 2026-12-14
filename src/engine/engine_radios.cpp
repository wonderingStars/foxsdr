// engine_radios.cpp - radios 2 to 8 (multi-radio engine, stage 4; docs/multi-radio-records/engine-stage-4.md).
//
// Stage 1 made the receiver a real object (Receiver) with the engine holding eight slots; stage 3 made a command and a read name a radio. This file makes
// the other seven slots LIVE: RADIO_ADD builds a Receiver (its own pipeline with its own source and DSP threads, device, fault and retry state, health
// counters, recorders and published snapshot), RADIO_REMOVE stops it and lets it go, and the pass runs each added radio's own housekeeping and publish
// beside the first radio's, whose functions are unchanged.
//
// HOW AN ENGINE FUNCTION ACTS ON A RADIO: through rx() (engine.hpp) - the slot the calling thread selected with a RadioWork/SlotScope, or slot 0 when
// none. applyCommand selects the slot a command is addressed to; the per-radio functions below select each added radio for its own work. Everything that
// is ENGINE-WIDE (the band plan, bookmarks, markers, the scanner and airband monitor, the transmitter, the plugin machinery, the servers, the config) is
// still the engine's: see the record for each op and for what is left slot-0-biased on purpose.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/engine.hpp"
#include "engine/wire_b_sources.hpp"   // wire-b

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "core/diag_log.hpp"
#include "core/i18n.hpp"
#include "core/utf8_text.hpp"
#include "engine/radio_refusal_data.hpp"
#include "core/patch_devices.hpp"
#include "core/raw_file_id.hpp"
#include "core/receiver_tables.hpp"
#include "sink/pa_init.hpp"
#include "source/kiwisdr_source.hpp"
#include "source/raw_iq_net_source.hpp"
#include "source/siggen_source.hpp"

namespace pc = cascade::core::patch;
using namespace cascade::gui;   // kSampleRateHz, kFftSize, kAveragingAlpha (core/receiver_tables.hpp), as engine.cpp does

namespace cascade::engine {

using cascade::i18n::tr;

namespace {

const char* routeWord(int route) {
    switch (route) {
        case cascade::sink::AudioOut::kRouteLeft: return "left";
        case cascade::sink::AudioOut::kRouteRight: return "right";
        case cascade::sink::AudioOut::kRouteNone: return "none";
        default: return "both";
    }
}

}  // namespace

const char* radioRouteWord(int route) { return routeWord(route); }

std::shared_ptr<cascade::core::ReceiverSnapshot> Engine::snapshotOf(std::uint32_t radio) const {
    if (radio < 1u || radio > kMaxReceivers) { return nullptr; }
    std::shared_lock<std::shared_mutex> lk(receiverSlotsMutex_);
    const std::unique_ptr<Receiver>& r = receivers_[radio - 1u];
    return r ? r->receiverSnapshot_ : nullptr;
}

std::string Engine::takePrefix(bool iq) {
    const std::uint32_t n = static_cast<std::uint32_t>(scopedSlot()) + 1u;
    // The first radio's files keep the names they have always had while it is the only radio; as soon as there are several, EVERY radio's say which.
    if (n == 1u && receiverCount() <= 1u) { return std::string(); }
    return "radio" + std::to_string(n) + (iq ? "_iq" : "_audio");
}

// THE RADIO THAT WAS ASKED FOR IS WHAT AN ADDED RADIO IS SAVED AS UNTIL IT HAS BEEN SOMETHING ELSE (lane RF2). Before this a device that did not open left the radio on
// the empty generator and the settings said "generator": the next start made a test radio with a carrier, which nobody asked for. Remembered from the moment of the ask,
// so that closing before the open has answered says the same; an open that lands forgets it, as does picking the generator by hand. `key` is the ledger's
// "<kind>|<arguments>" (empty for a recording, whose path is in `text`).
void Engine::rememberAskedRadio(const std::string& key, const std::string& text) {
    if (rx().device_ != nullptr || rx().sourceKind_ != "siggen" || rx().restoreKeep_.valid()) { return; }
    const std::size_t bar = key.find('|');
    if (bar == std::string::npos) {
        if (text.rfind("file:", 0) != 0) { return; }
        std::string path = text.substr(5);
        cascade::core::RawFileId raw;
        if (cascade::core::parseRawFileId(path, raw)) { path = raw.path; }
        rx().restoreKeep_ = cascade::gui::rememberedSourceAfterFailedOpen("file", std::string(), std::string(), path, 0.0);
        rx().restoreKeepLabel_ = cascade::gui::fileNameOf(path);
        return;
    }
    const std::string kind = key.substr(0, bar);
    const std::string args = key.substr(bar + 1);
    rx().restoreKeep_ = cascade::gui::rememberedSourceAfterFailedOpen(kind, kind == "soapy" ? args : std::string(), kind == "soapy" ? std::string() : args,
                                                                      std::string(), 0.0);
    std::string label = (kind == "soapy") ? cascade::core::sanitiseDevice(args) : modelFromNativeLabel(nativeLabelFor(kind, args));
    if (label.empty() || label == args) { label = kind; }
    rx().restoreKeepLabel_ = label;
}

// --- RADIO_ADD ---------------------------------------------------------------------------------------------------------------------------------
//
//   ival[0]  the radio's number, 2..kMaxReceivers; 0 = the lowest free one
//   ival[1]  1 = start it running as soon as it is open; 0 = leave it stopped
//   text     the device: "" or "generator" is a TEST RADIO on the built-in signal generator; anything else is a device id as FOXAPI_LIST_DEVICES lists it
//   num[0]   a test radio's tone, Hz from its centre (0 = 25 kHz times the radio's number); only for the generator
//
// Refused, never half-done: a number that is not 2..N is OUT_OF_RANGE; a radio that is there already answers NO_CHANGE; a device another radio holds is
// BUSY with "in use by Radio N"; the limit on open radios (receivers and patch radios together) is LIMIT, in the ledger's words, which name every holder.
FoxCommandResult Engine::radioAddOp(const FoxCommand& c, const std::string& text, FoxCommandResult res) {
    const auto refuse = [&res](std::int32_t status, const std::string& why) {
        res.status = status;
        res.flags |= FOXAPI_RESULT_REFUSED;
        std::snprintf(res.message, sizeof(res.message), "%s", why.c_str());
        return res;
    };
    std::size_t slot = kMaxReceivers;
    if (c.ival[0] != 0) {
        if (c.ival[0] < 2 || c.ival[0] > static_cast<long long>(kMaxReceivers)) {
            return refuse(FOXAPI_OUT_OF_RANGE, "radio numbers run from 2 to " + std::to_string(kMaxReceivers) + "; radio 1 is always there");
        }
        slot = static_cast<std::size_t>(c.ival[0] - 1);
        if (receivers_[slot]) {
            res.status = FOXAPI_NO_CHANGE;
            res.applied[0] = static_cast<double>(slot + 1u);
            std::snprintf(res.message, sizeof(res.message), "that radio is open already");
            return res;
        }
    } else {
        for (std::size_t s = 1; s < kMaxReceivers; ++s) {
            if (!receivers_[s]) {
                slot = s;
                break;
            }
        }
    }
    // THE LEDGER, FIRST: it knows every open radio (receivers and patch radios) and who holds which device, and it is the one place that says no.
    rebuildDeviceLedger();
    if (slot >= kMaxReceivers) { return refuse(FOXAPI_LIMIT, deviceLedger_.limitSentence()); }
    const bool generator = text.empty() || text == "generator";
    std::string key;
    if (!generator) {
        const std::size_t colon = text.find(':');
        // A device id is "<kind>:<args>"; the panels' own ("file:", "open-pluto:", "row:", "soundcard:") are not devices of a scanned list.
        if (colon == std::string::npos) { return refuse(FOXAPI_NOT_FOUND, "no scanned device matches that id"); }
        const std::string kind = text.substr(0, colon);
        // EVERY SOURCE RADIO 1 CAN BE, but the sound card and the panels' bare rows (multi-radio stage 5 addition): an I/Q file ("file:<path>"), a Pluto
        // ("open-pluto:<address>") and an rtl_tcp server ("open-rtltcp:<address>") open through the same worker as on the first radio. The sound card is the
        // Source panel's one shared list and one open, and stays the first radio's (the design lists no second sound card); the refusal says so.
        if (kind == "soundcard") { return refuse(FOXAPI_UNSUPPORTED, "the sound card is the first radio's: its one list and open are shared by the Source panel"); }
        if (kind == "row") { return refuse(FOXAPI_UNSUPPORTED, "a second radio opens a device, an I/Q file, a Pluto, an rtl_tcp server or the signal generator"); }
        if (kind == "file") {
            key.clear();   // a recording is nobody's device
        } else if (kind == "open-pluto") {
            const std::string rest = text.substr(colon + 1);
            key = pc::makeDeviceKey("pluto", rest.rfind("uri=", 0) == 0 ? rest : "uri=" + rest);
        } else if (kind == "open-kiwisdr") {
            // (the key radio 1's open leaves in deviceArgs_: "kiwisdr=<host>:<port>": the same receiver twice is refused, as one rtl_tcp server is)
            const std::string rest = text.substr(colon + 1);
            cascade::source::KiwiSdrSource::Address a;
            std::string why;
            if (!cascade::source::KiwiSdrSource::parseArgs(rest, a, why)) { return refuse(FOXAPI_BAD_ARGUMENT, why); }
            key = pc::makeDeviceKey("kiwisdr", "kiwisdr=" + a.host + ":" + std::to_string(a.port));
        } else if (kind == "open-rawiq") {
            // (the key radio 1's open leaves in deviceArgs_: "rawiq=<address and settings>": the same stream twice is refused; the text is parsed here so a typo is refused before a slot is made)
            const std::string rest = text.substr(colon + 1);
            cascade::source::rawiq::Spec rspec;
            std::string rwhy;
            if (!cascade::source::rawiq::parseSpec(rest.rfind("rawiq=", 0) == 0 ? rest.substr(6) : rest, rspec, rwhy)) { return refuse(FOXAPI_BAD_ARGUMENT, rwhy); }
            key = pc::makeDeviceKey("rawiq", rest.rfind("rawiq=", 0) == 0 ? rest : "rawiq=" + rest);
        } else if (const cascade::engine::wireb::SourceKind* wb = cascade::engine::wireb::findSourceByOpenWord(kind)) {
            // wire-b: a row of the lane's source table. The key radio 1's open leaves in deviceArgs_ is "<key>=<arguments>"; the arguments are checked here so a typo is refused before a slot is made.
            std::string wbArgs, wbWhy;
            if (!cascade::engine::wireb::normaliseSourceArgs(*wb, text.substr(colon + 1), wbArgs, wbWhy)) { return refuse(FOXAPI_BAD_ARGUMENT, wbWhy); }
            key = pc::makeDeviceKey(wb->key, wbArgs);
        } else if (kind == "open-rtltcp") {
            // (the key radio 1's open leaves in deviceArgs_: "rtltcp=<address>", whichever spelling was typed, so the same server twice is refused)
            const std::string rest = text.substr(colon + 1);
            key = pc::makeDeviceKey("rtltcp", rest.rfind("rtltcp=", 0) == 0 ? rest : "rtltcp=" + rest);
        } else {
            key = pc::makeDeviceKey(kind, text.substr(colon + 1));
        }
    }
    const DeviceLedger::Claim claim = deviceLedger_.claim(key, DeviceHolder::receiver(slot), true);
    if (!claim.granted()) {
        // A refusal for a held device carries who holds it as data (core/radio_refusal.hpp: applied[0] kind, applied[1] number); the words stay as the ledger wrote them.
        if (claim.verdict == DeviceLedger::Verdict::Held) {
            RefusalHolder who = refusalHolderOf(claim.holder);
            if (who.kind == cascade::core::refusal::kHolderPatchPart && patchRunning_ && patchKeepRunning_) { who.kind = cascade::core::refusal::kHolderPatchRunning; }   // (lane E38, as SELECT_SOURCE)
            res.applied[0] = static_cast<double>(who.kind);
            res.applied[1] = static_cast<double>(who.number);
        }
        return refuse(claim.verdict == DeviceLedger::Verdict::LimitReached ? FOXAPI_LIMIT : FOXAPI_BUSY, claim.refusal);
    }

    // THE SLOT COMES INTO BEING: the receiver is built whole outside the lock (its pipeline allocates), then put in under the exclusive lock and the mask
    // bit raised. Nothing reads a slot whose bit is not set.
    // ITS PIPELINE OPENS NO SOUND OUTPUT HERE (0.99.119). Pa_OpenStream has no timeout, and this is the control thread inside a command: a freeze report
    // had it there, on an overloaded machine. The output is asked for on a worker below.
    std::unique_ptr<Receiver> r = std::make_unique<Receiver>(cascade::core::Pipeline::Config{kSampleRateHz, kFftSize, kAveragingAlpha, /*audioEnabled=*/false});
    r->pipeline_.expectStereoOutput();
    r->radioNumber_ = static_cast<std::uint32_t>(slot) + 1u;
    // THE PLUGIN API CORE OWNS EVERY RADIO'S SNAPSHOT (stage 6), so a plugin's get_state on this radio never meets a snapshot being freed: the receiver adopts the core's, and
    // it is emptied (a default state is published) so that a radio added where another was reads as new until its first pass.
    r->receiverSnapshot_ = pluginApi_->radioSnapshot(static_cast<std::uint32_t>(slot) + 1u);
    r->receiverSnapshot_->publish(cascade::core::PublishedState{}, nullptr, std::vector<std::uint64_t>());
    r->claimedKey_ = key;
    {
        std::unique_lock<std::shared_mutex> lk(receiverSlotsMutex_);
        receivers_[slot] = std::move(r);
    }
    receiverMask_.fetch_or(1u << slot, std::memory_order_acq_rel);
    cascade::core::diagLogf("radio: radio %u added (%s)", static_cast<unsigned>(slot + 1u), generator ? "test radio on the signal generator" : "a scanned device");
    {
        RadioWork w(*this, slot);
        // THE TEST RADIO'S TONE: one carrier at an offset that tells the radios apart, over a quiet floor. Each radio has its own generator (it is inside
        // its own pipeline), so two radios can never hear each other's tone.
        // A SAVED GENERATOR WITH NO TONE IS NOT A TEST RADIO THE USER ADDED (lane RF2): an added test radio always has a tone (here), and is saved with it. "No tone" is what
        // a radio standing on the empty generator saves - a device that did not open (builds before this one), or the generator picked for a radio that was a device -
        // and it comes back as it was: with no carrier.
        if (generator && (restoreEntry_ == nullptr || c.num[0] != 0.0)) {
            const double offset = c.num[0] != 0.0 ? c.num[0] : 25000.0 * static_cast<double>(slot + 1u);
            rx().testToneOffsetHz_ = offset;
            cascade::source::SigGen& gen = rx().pipeline_.sigGen();
            gen.setTone(0, offset, -20.0f);
            gen.setNoiseFloorDb(-90.0f);
        }
        // THE SAME OUTPUT AS THE FIRST RADIO'S, when that one has an open sink, else the system default: every radio plays through its own stream to
        // the chosen device and the system mixes them (design section 6). On a worker, one added radio's open at a time, and never waited for: the radio
        // runs at once and its sound starts when the open lands (pollAudioOpen). The gate is this radio's own, for this open and for the watchdog's
        // re-opens after it.
        rx().audioOpen_.bind(
            [open = rx().pipeline_.audioOpener()](int device) {
                const std::unique_lock<std::timed_mutex> turn(cascade::sink::paWorkerOpenTurn(), cascade::sink::kWorkerOpenTurnWait);
                return open(device);
            },
            [this] { pauseWaitWatchdog(); }, [this] { resumeWaitWatchdog(); });
        const cascade::sink::AudioOut& first = receivers_[0]->pipeline_.audio();
        openAddedRadioAudio(first.everOpened() ? first.openedDeviceRequested() : -1, kAudioOpenByAdd);
        if (!generator) {
            rx().sourceError_.clear();
            if (restoreEntry_ != nullptr) {
                // A RESTORE (engine stage 5): the start-up open, by the saved arguments, with the saved rate, antenna and centre - not a pick from the scanned lists.
                restoreExtraRadioDevice(text.substr(0, text.find(':')), text.substr(text.find(':') + 1), restoreEntry_->sampleRateHz, restoreEntry_->antenna,
                                        restoreEntry_->centerHz);
            } else if (!selectSourceById(text)) {
                // The radio stays (it is on the generator, like the first radio after a failed open); the words say why.
                rx().refusal_ = rx().sourceError_;
                rememberAskedRadio(key, text);
            } else {
                // A file, a Pluto and an rtl_tcp server open on a worker: the generator stands in until the open lands, and noteAsyncOpenEnded says why if it does not.
                rx().openWatch_ = true;
                rememberAskedRadio(key, text);
            }
        }
        // ITS RUNNER (stage 6): the decoders that run on this radio, if any (none until the user puts one here), against its own source.
        createRadioRunner(slot);
        if (c.ival[1] != 0) { startReceiver(); }
    }
    applyAudioRoutes();
    res.applied[0] = static_cast<double>(slot + 1u);
    return res;
}

// --- RADIO_REMOVE ------------------------------------------------------------------------------------------------------------------------------
//
//   ival[0]  the radio's number, 2..kMaxReceivers (radio 1 is always there)
FoxCommandResult Engine::radioRemoveOp(const FoxCommand& c, FoxCommandResult res) {
    const auto refuse = [&res](std::int32_t status, const char* why) {
        res.status = status;
        res.flags |= FOXAPI_RESULT_REFUSED;
        std::snprintf(res.message, sizeof(res.message), "%s", why);
        return res;
    };
    if (c.ival[0] < 1 || c.ival[0] > static_cast<long long>(kMaxReceivers)) { return refuse(FOXAPI_OUT_OF_RANGE, "no such radio number"); }
    if (c.ival[0] == 1) { return refuse(FOXAPI_UNSUPPORTED, "radio 1 is always there"); }
    const std::size_t slot = static_cast<std::size_t>(c.ival[0] - 1);
    if (!receivers_[slot]) { return refuse(FOXAPI_NO_DEVICE, "there is no radio with that number"); }
    removeReceiverSlot(slot);
    res.applied[0] = static_cast<double>(slot + 1u);
    return res;
}

void Engine::removeReceiverSlot(std::size_t slot) {
    if (slot == 0 || slot >= kMaxReceivers || !receivers_[slot]) { return; }
    // A RADIO'S REMOVAL IS A STOP (applyCommand RUN 0 below) AND A CLOSE (the pipeline's destructor stops again and the source closes its device): the same bounded waits, once or twice over, so the
    // same phase and threshold as stopReceiver (core/stall_context.hpp kStopWaits; the sums are stated there), and a beat at the end (review of fix/freezes, must-fix 4b).
    const cascade::core::stall::PassPhaseScope inStop(cascade::core::stall::PassPhase::Stop);
    wireBStopIqOut(slot);   // wire-b: the radio's network I/Q output ends before its pipeline goes
    handoffRadioRemoved(slot);   // a "move it here" question about this radio goes with it (pumpHandoff selects the radio by this slot)
    cascade::core::diagLogf("radio: radio %u removed", static_cast<unsigned>(slot + 1u));
    // THE AIRBAND MONITOR ON THIS RADIO STOPS, and says so (0.99.121): it does not jump to another radio.
    if ((airbandListening_ || airbandStartPending_) && airbandSlot_ == slot) {
        airbandStop(cascade::core::formatText(tr("Stopped: radio %u was closed."), static_cast<unsigned>(slot + 1u)));
        airbandSlot_ = 0;
    }
    {
        RadioWork w(*this, slot);
        rx().removing_ = true;
        // THE PLUGINS THAT RAN HERE GO FIRST (stage 6): back to radio 1, stopped, their instances destroyed and the runner detached - before the radio's threads end and before
        // its snapshot, which a plugin's get_state reads, goes quiet.
        destroyRadioRunner(slot);
        // THE TAKES END FIRST and the threads are joined by the stop, as a user's Stop does (stopReceiver): a take can never outlive the sample flow it
        // taps. Then an open still in flight is reaped (a detached worker releases the device if it lands after), and the radio lets go of its device.
        // THE STOP IS THE ONE STOP: RUN 0 aimed at this radio, through applyCommand (stopReceiver is applyCommand's alone - tests/test_stop_ends_recordings
        // holds every caller to it), which ends the takes first and joins the threads.
        FoxCommand stop = cascade::core::cmd::makeInt(FOXAPI_OP_RUN, 0);
        stop.target = static_cast<std::uint32_t>(slot) + 1u;
        (void)applyCommand(stop);
        endTakes(true, true, "the radio was removed", true);
        settleRadioSamples(rx());   // this radio's samples watch goes with it: counted if they arrived
        reapPendingDeviceOpen();
        rx().device_ = nullptr;
        rx().soapyView_ = nullptr;
        // A DRIVER CALL STILL INSIDE THIS RADIO (CF3; review of 0.99.118, engine finding 1): a setting on the radio's lane has a worker holding the radio. The Receiver's
        // destruction below would free the device under that worker (the lane's own destructor abandons with no keep-alive). So the radio goes to the lane, as a source
        // change and the quit do (installSource, shutdownStop): the lane releases it on the worker when the call returns, and this thread does not wait for it.
        if (rx().radioOps_.busy()) { installSource(nullptr); }
        // THE OUTPUT IS LET GO WITHOUT WAITING FOR IT: a close is a driver call, and an open that is still out holds the sink until it returns.
        rx().audioOpen_.releaseAndClose(rx().pipeline_.audioCloser());
    }
    if (scannerSlot_ == slot && scanner_.active()) { scanner_.stop(); }
    if (scannerSlot_ == slot) { scannerSlot_ = 0; }
    if (soloRadio_ == slot + 1u) { soloRadio_ = 0; }
    // NOTHING READS THE SLOT FROM NOW ON: the bit goes first, then the receiver is taken out under the exclusive lock (a reader that took the shared lock
    // before it has finished with it), and destroyed outside the lock - its pipeline joins its threads and its source closes the device.
    receiverMask_.fetch_and(~(1u << slot), std::memory_order_acq_rel);
    std::unique_ptr<Receiver> dead;
    {
        std::unique_lock<std::shared_mutex> lk(receiverSlotsMutex_);
        dead = std::move(receivers_[slot]);
    }
    dead.reset();
    api_->radioClosed(slot);
    rebuildDeviceLedger();
    applyAudioRoutes();
    controlWatchdog_.heartbeat();
}

// --- RADIO_AUDIO and RADIO_SOLO ----------------------------------------------------------------------------------------------------------------
//
// RADIO_AUDIO  ival[0] the radio (0 = the sender's focus), ival[1] the route: 0 both, 1 left, 2 right, 3 none (AudioOut::kRoute*).
// RADIO_SOLO   ival[0] the radio that is heard alone; 0 = nobody is solo (every radio plays by its own route and mute).
//
// The route is the user's choice per radio and survives a solo. The solo is held in each OTHER radio's sink as a silence that ramps in and out
// (AudioOut::setSilenced), so it never touches a mute the user set: un-soloing gives every radio back exactly what it had.
FoxCommandResult Engine::radioAudioOp(const FoxCommand& c, FoxCommandResult res) {
    const auto refuse = [&res](std::int32_t status, const char* why) {
        res.status = status;
        res.flags |= FOXAPI_RESULT_REFUSED;
        std::snprintf(res.message, sizeof(res.message), "%s", why);
        return res;
    };
    std::uint32_t radio = static_cast<std::uint32_t>(std::max<long long>(0, std::min<long long>(c.ival[0], 0xFFFF)));
    if (radio == 0u) { radio = commandFocus_; }
    if (!receiverLive(radio)) { return refuse(FOXAPI_NO_DEVICE, "there is no radio with that number"); }
    if (c.ival[1] < 0 || c.ival[1] > cascade::sink::AudioOut::kRouteNone) { return refuse(FOXAPI_OUT_OF_RANGE, "no such route"); }
    Receiver& r = *receivers_[radio - 1u];
    res.applied[0] = static_cast<double>(c.ival[1]);
    if (r.audioRoute_ == static_cast<int>(c.ival[1])) {
        res.status = FOXAPI_NO_CHANGE;
        return res;
    }
    r.audioRoute_ = static_cast<int>(c.ival[1]);
    applyAudioRoutes();
    return res;
}

FoxCommandResult Engine::radioSoloOp(const FoxCommand& c, FoxCommandResult res) {
    const auto refuse = [&res](std::int32_t status, const char* why) {
        res.status = status;
        res.flags |= FOXAPI_RESULT_REFUSED;
        std::snprintf(res.message, sizeof(res.message), "%s", why);
        return res;
    };
    if (c.ival[0] < 0 || c.ival[0] > static_cast<long long>(kMaxReceivers)) { return refuse(FOXAPI_OUT_OF_RANGE, "no such radio number"); }
    const std::uint32_t radio = static_cast<std::uint32_t>(c.ival[0]);
    if (radio != 0u && !receiverLive(radio)) { return refuse(FOXAPI_NO_DEVICE, "there is no radio with that number"); }
    res.applied[0] = static_cast<double>(radio);
    if (radio == soloRadio_) {
        res.status = FOXAPI_NO_CHANGE;
        return res;
    }
    soloRadio_ = radio;
    applyAudioRoutes();
    return res;
}

void Engine::applyAudioRoutes() {
    for (std::size_t slot = 0; slot < kMaxReceivers; ++slot) {
        const std::unique_ptr<Receiver>& r = receivers_[slot];
        if (!r) { continue; }
        cascade::sink::AudioOut& out = r->pipeline_.audio();
        out.setRoute(r->audioRoute_);
        out.setSilenced(soloRadio_ != 0u && soloRadio_ != slot + 1u);
    }
}

// --- the added radios' own pass -----------------------------------------------------------------------------------------------------------------
//
// What the first radio's pass does for it in pumpWorkers / pumpAudio / pumpInputs, run for each added radio under its own scope. Only the functions that are
// one radio's: the scan, the plugin store, the catalogue and the other engine-wide polls stay as they were (once a pass, not once a radio).
void Engine::pumpExtraReceivers() {
    telemetryNoteRadios();
    for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
        if (!receivers_[slot]) { continue; }
        RadioWork w(*this, slot);
        const double nowS = clockS();
        pollRecordStarts(nowS);
        pollDeviceOpen();
        pollIqOpen();   // (a file added as a radio opens on its own worker: engine stage 7)
        noteAsyncOpenEnded();
        pollSoapyRecovery();
        pollPendingRetune();
        pollRadioOps();
        pollStereoSystem();
        endTakesOnFault();
        pollAudioOpen();
        pollDspMinute();   // (before the audio minute: a cause they share is described first; Engine::pumpAudio)
        pollAudioHealth();
        pollSavedRadioRetry();   // (a saved device that was only busy is tried again, as the first radio's is: engine stage 5)
        // A radio whose open failed holds nothing: the ledger is told by the key going (the radio sits on the generator, as the first radio does).
        if (rx().device_ == nullptr && !rx().deviceOpenPending_) { rx().claimedKey_.clear(); }
    }
}

// A radio added on a source that opens on a worker (engine stage 7): when the open has ended with nothing installed, its reason is the radio's refusal
// (fact.radio.<n>.refusal), as a device that could not be had at the add is. An open that landed clears it.
void Engine::noteAsyncOpenEnded() {
    if (!rx().openWatch_) { return; }
    if (rx().deviceOpenPending_ || iqOpenPending()) { return; }
    rx().openWatch_ = false;
    if (rx().device_ == nullptr && rx().sourceKind_ == "siggen") {
        rx().refusal_ = rx().sourceError_.empty() ? std::string("the source did not open") : rx().sourceError_;
    } else {
        rx().refusal_.clear();
    }
}

void Engine::publishExtraReceivers() {
    for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
        if (!receivers_[slot]) { continue; }
        RadioWork w(*this, slot);
        const std::string faultMessage = rx().pipeline_.faultMessage();
        const cascade::core::RdsSnapshot rds = rx().pipeline_.rdsSnapshot();
        observeRdsForLog(static_cast<int>(slot) + 1, rds);   // engine lane E1: the RDS log
        cascade::core::PublishedState ps{};
        fillPublishedState(ps, faultMessage, rds);
        rx().apiFaultText_ = rx().withoutThreadWords(faultMessage);
        // The lists are the engine's, one set: every radio's state carries the fingerprint the first radio's publish took.
        ps.app.listsFingerprint = lastListsFingerprint_;
        std::shared_ptr<cascade::net::RadioStatus> lists = std::make_shared<cascade::net::RadioStatus>();
        lists->faultMessage = faultMessage;
        lists->sourceName = rx().pipeline_.activeSource().name();
        lists->sourceKind = rx().sourceKind_;
        lists->soapyArgs = rx().deviceArgs_;
        lists->sourceError = rx().sourceError_;
        rx().receiverSnapshot_->publish(ps, std::move(lists), std::vector<std::uint64_t>());
    }
}

}  // namespace cascade::engine
