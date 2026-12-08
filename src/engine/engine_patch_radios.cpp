// engine_patch_radios.cpp - the Engine's machinery from gui/app_window_patch_radios.cpp, moved VERBATIM (engine
// extraction stage 3a, docs/engine-stage3.md): each definition is the
// window's, renamed AppWindow:: -> Engine::, with the few lines that reached
// into the window turned into calls on the host (engine_host.hpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/engine.hpp"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <set>
#include <thread>
#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/radio_events.hpp"
#include "core/i18n.hpp"
#include "core/thread_beats.hpp"
#include "core/utf8_text.hpp"
#include "core/mp3_writer.hpp"
#include "core/patch_audio.hpp"
#include "core/patch_draft.hpp"
#include "core/patch_devices.hpp"
#include "core/patch_device_label.hpp"
#include "core/patch_plugin_follow.hpp"
#include "core/plugin_settings_follow.hpp"
#include "core/rate_follow_status.hpp"
#include "core/soundcard_panel.hpp"
#include "source/iq_file_source.hpp"
#include "source/siggen_source.hpp"
#include "source/soapy_source.hpp"

#include "core/audio_open.hpp"
#include "core/bias_tee.hpp"
#include "core/device_scan_plan.hpp"
#include "core/plugin_store_reasons.hpp"
#include "core/receiver_tables.hpp"
#include "core/running_view.hpp"
#include "core/source_fallback.hpp"
#include "core/tune_control.hpp"
#include "core/tx_frequency.hpp"

namespace pc = cascade::core::patch;

namespace cascade::engine {

// The helpers moved out of src/gui keep their namespace (cascade::gui), so
// the code that moved with them reads exactly as it did.
using namespace cascade::gui;
using cascade::i18n::tr;
using cascade::i18n::trId;

namespace {

// WHAT THE PATCH LOGS. Nodes are named by the user, and a radio's label ends
// in its serial, so a log line names a node by its NUMBER and a radio by its
// model - and never says what it is tuned to. Every uploaded line is also
// scrubbed (core::scrubUploadLog); this keeps the local log to the same rule.
std::string modelOnly(const std::string& label) {
    const std::size_t at = label.find(" (serial ");
    return at == std::string::npos ? label : label.substr(0, at);
}

// A radio the patch borrowed from the receiver, as the LOG names it. A sound
// card's label is "Sound card: <its name> (<host API>)", and the name the
// operating system gives an input is often one a person chose ("Headset
// (Alice's AirPods Pro)"), so it is described instead (0.99.59).
std::string keptRadioForLog(const std::string& kind, const cascade::source::SoundCardSettings& card,
                            const std::string& label) {
    if (kind == "soundcard") {
        return "Sound card (" + cascade::source::loggableSoundCardDescription(card) + ")";
    }
    return modelOnly(label);
}

// A patch radio as the LOG names it: a sound card and a recording by kind -
// the card's name may be a person's, and a recording's label is its file
// name, which is the user's own data - and anything else by its model.
std::string patchRadioForLog(const std::string& deviceKey, const std::string& label) {
    if (pc::deviceDriver(deviceKey) == "soundcard") { return "a sound card"; }
    if (pc::isIqFileKey(deviceKey)) { return "a recording"; }
    return modelOnly(label);
}

// A speaker's destination by KIND: the WAV/MP3 file is named after the node,
// which the user named.
const char* destKind(const pc::AudioDest* dest) {
    if (dest == nullptr) { return "nothing"; }
    const std::string d = dest->describe();
    if (d.rfind("WAV", 0) == 0) { return "a WAV file"; }
    if (d.rfind("MP3", 0) == 0) { return "an MP3 file"; }
    return "an output device";
}

// What the radio was opened AS: its device and, for a radio, its rate. A
// recording's rate is the file's, so it is left out (pc::radioOpenIdentity) -
// the node taking the file's rate must not reopen it.
std::string openedAs(const pc::Node& n) { return pc::radioOpenIdentity(n.device, radioRate(n)); }

std::unique_ptr<cascade::source::SigGenSource> makePatchGenerator(double rateHz, double centreHz) {
    auto g = std::make_unique<cascade::source::SigGenSource>(rateHz);
    // The same picture the receiver's generator draws, so a patch built on
    // the generator shows the carriers the main waterfall does.
    g->sigGen().setTone(0, 300000.0, -30.0f);
    g->sigGen().setTone(1, -500000.0, -45.0f);
    g->sigGen().setNoiseFloorDb(-90.0f);
    if (centreHz > 0.0) { g->setCenterFrequencyHz(centreHz); }
    return g;
}

}  // namespace

std::vector<Engine::PatchDeviceChoice> Engine::patchDeviceChoices() const {
    std::vector<PatchDeviceChoice> out;
    out.push_back({pc::kGeneratorKey, tr("Signal generator")});
    // THE RECORDINGS, beside the generator: like it, they are not hardware,
    // and a patch can be built and decoded on them with no radio on the desk.
    for (const pc::RecordingInfo& r : patchRecordings_) {
        std::string label;
        cascade::core::formatUtf8(label, tr("Recording: %s"), r.fileName.c_str());
        out.push_back({r.key, label + " (" + recordingRateText(r.rateHz) + ")"});
    }
    for (const cascade::source::NativeDeviceInfo& d : nativeDevices_) {
        // A Pluto needs its address typed in the Source panel; the patch has
        // no field for it, so it is not offered here rather than failing.
        // The rtl_tcp server's row is an address too, and the same.
        if (d.driver == "pluto" || d.driver == "rtltcp") { continue; }
        out.push_back({pc::makeDeviceKey(d.driver, d.args), d.label});
    }
    for (const cascade::source::SoapyDeviceInfo& d : soapyDevices_) {
        // NOT WRAPPED: "(SoapySDR)" is only the excluded product name in
        // parentheses, nothing else to translate.
        out.push_back({pc::makeDeviceKey("soapy", d.args), d.label + " (SoapySDR)"});
    }
    // Every sound card input the Source section has listed (the list is asked
    // for when the patch page is open - see pollSoundCard).
    for (const cascade::source::SoundCardDevice& d : soundCardDevices_) {
        out.push_back({pc::makeDeviceKey("soundcard", cascade::source::soundCardDeviceArgs(d.name, d.hostApi)),
                       std::string(tr("Sound card")) + ": " + cascade::source::soundCardDeviceLabel(d)});
    }
    // The receiver's own radio, even when no list currently shows it (a
    // SoapySDR device is only listed after a scan).
    if (patchMainKeep_.valid) {
        const std::string key = pc::makeDeviceKey(patchMainKeep_.kind, patchMainKeep_.args);
        const bool listed = std::any_of(out.begin(), out.end(), [&](const PatchDeviceChoice& c) {
            return c.key == key || pc::sameDevice(c.key, key);
        });
        if (!listed) {
            std::string buf;
            cascade::core::formatUtf8(buf, tr("%s (the receiver's radio)"),
                          patchMainKeep_.label.c_str());
            out.push_back({key, buf});
        }
    }
    return out;
}

std::string Engine::patchDeviceLabel(const std::string& key) const {
    // The rule is core::patch::deviceLabelFor (the window draws the same words from PATCH_DEVICES).
    return pc::deviceLabelFor(patchDeviceChoices(), key);
}

std::string Engine::patchReceiverRadioKey() const {
    if (patchMainKeep_.valid) { return pc::makeDeviceKey(patchMainKeep_.kind, patchMainKeep_.args); }
    if (rx().device_ != nullptr) { return pc::makeDeviceKey(rx().sourceKind_, rx().deviceArgs_); }
    return std::string();
}

// THE DEVICE LEDGER, REBUILT (engine/device_ledger.hpp). Every receiver slot is a holder (it is an open radio whether it is on a device or on the generator),
// holding the radio it has open - or nothing while it has lent it to the patch, which the ledger records as a loan. Then every patch Radio node that names a
// device claims it, in graph order and whether or not it is switched on (a node that is off still names the device: the plan's DeviceTwice rule); a node counts
// toward the limit on open radios only while it is OPEN (see below). A refused claim is kept, in words that name the holder, and the node is never opened.
//
// A PATCH NODE THAT IS NOT OPEN ONLY NAMES ITS DEVICE (radio holder fix, 0.99.114, device_ledger.hpp): it does not hold the radio against a receiver. Three things keep that
// from putting two opens of one radio on the bus at once, and each is on the books here:
//   1. "OPEN" IS WHAT IS TRUE, not the switch: a node is open while the patch runs and it is on, OR while its radio exists (patchRadios_) or is being opened
//      (patchRadioPending_) - STOP, or a part switched off, closes the radio later in the same pass than the commands are applied;
//   2. THE FIRST RADIO'S OPEN THAT IS STILL ON ITS WORKER holds its radio (Receiver::pendingOpenKey_); the radios after the first already keep claimedKey_ through theirs;
//   3. AN OPEN STILL IN FLIGHT AFTER ITS ASKER LET GO holds it too: a patch open STOP handed to a detached thread (inFlightPatchOpens_) and an open a receiver set aside
//      for another (Receiver::retiredOpens_). They are held as InFlight holders, described as whoever asked, and do not count toward the limit.
void Engine::rebuildDeviceLedger() {
    // The first radio's books are read as the first radio's, whichever radio's work this is called from (a command addressed to radio 3 asks the ledger).
    SlotScope firstRadio(this, 0);
    deviceLedger_.clear();
    patchLedgerRefusal_.clear();
    for (std::size_t slot = 0; slot < receivers_.size(); ++slot) {
        if (!receivers_[slot]) { continue; }
        std::string key;
        if (slot == 0) {
            if (!patchMainKeep_.valid) {
                // What the receiver would lend (the same question the loan asks, with the patch taken as running): its device, or its sound card.
                const cascade::gui::ReceiverLoan held = cascade::gui::receiverSourceForPatch(true, rx().sourceKind_, rx().device_ != nullptr, rx().deviceOpenPending_, rx().deviceArgs_,
                                                                                            soundCardOpenPending_, soundCardLive_);
                if (held.take) { key = pc::makeDeviceKey(held.kind, held.args); }
            }
            // ITS OPEN ON THE WORKER IS ON THE BOOKS WHETHER OR NOT A LOAN STANDS (review D2): while the patch runs and the receiver has lent its radio X, a pick of another radio Y is
            // an open of Y that is as much the first radio's as any other (the loan waits for the answer, the ledger does not).
            if (key.empty() && rx().deviceOpenPending_) { key = rx().pendingOpenKey_; }
        }
        // A radio other than the first holds what it asked for when it was added or last pointed at a device (Receiver::claimedKey_, cleared by its own
        // pass when an open did not take): it is on the books whether it is on a device or the generator.
        if (slot != 0) { key = receivers_[slot]->claimedKey_; }
        deviceLedger_.claim(key, DeviceHolder::receiver(slot), true);
    }
    if (patchMainKeep_.valid) {
        deviceLedger_.lend(DeviceHolder::receiver(0), pc::makeDeviceKey(patchMainKeep_.kind, patchMainKeep_.args));
    }
    // OPENS STILL IN FLIGHT AFTER THEIR ASKER LET GO: held, ahead of the nodes (so a node that names the radio is refused in words until the worker has returned). Not open
    // radios: they do not count toward the limit.
    std::uint32_t seq = 0;
    for (auto it = inFlightPatchOpens_.begin(); it != inFlightPatchOpens_.end();) {
        if (it->done && it->done->load()) {
            it = inFlightPatchOpens_.erase(it);
            continue;
        }
        deviceLedger_.claim(it->key, DeviceHolder::inFlight(DeviceHolder::patchNode(it->node), ++seq), false);
        ++it;
    }
    for (std::size_t slot = 0; slot < receivers_.size(); ++slot) {
        if (!receivers_[slot]) { continue; }
        for (const Receiver::RetiredOpen& ro : receivers_[slot]->retiredOpens_) {
            if (ro.open.valid() && !ro.key.empty()) { deviceLedger_.claim(ro.key, DeviceHolder::inFlight(DeviceHolder::receiver(slot), ++seq), false); }
        }
    }
    // THE RADIO A PART IS OPENING OR HAS OPEN IS THE ONE IT OPENED ON, not the one the node names now (review D3): re-pointed or deleted while its open is on the worker, or
    // while its radio is open and the pass has not yet closed it, the node names another device or none, and the radio would look free. Held as in flight, against everyone,
    // while the key differs; when it is the node's own, the node's claim below is the hold.
    const auto holdWhileDifferent = [&](const std::map<pc::NodeId, std::string>& keys) {
        for (const auto& [id, key] : keys) {
            if (key.empty()) { continue; }
            const pc::Node* n = patchGraph_.find(id);
            if (n == nullptr || n->device != key) { deviceLedger_.claim(key, DeviceHolder::inFlight(DeviceHolder::patchNode(id), ++seq), false); }
        }
    };
    holdWhileDifferent(patchRadioPendingKey_);
    holdWhileDifferent(patchRadioOpenedKey_);
    for (const pc::Node& n : patchGraph_.nodes()) {
        if (n.kind != pc::NodeKind::Radio || n.device.empty()) { continue; }
        const bool open = (patchRunning_ && n.on) || patchRadios_.count(n.id) != 0 || patchRadioPending_.count(n.id) != 0;
        const DeviceLedger::Claim c = deviceLedger_.claim(n.device, DeviceHolder::patchNode(n.id), open);
        if (!c.granted()) { patchLedgerRefusal_[n.id] = c.refusal; }
    }
}

std::vector<pc::RadioInfo> Engine::patchRadioInfos() const {
    std::vector<pc::RadioInfo> out;
    for (const pc::Node& n : patchGraph_.nodes()) {
        if (n.kind != pc::NodeKind::Radio) { continue; }
        const auto it = patchRadios_.find(n.id);
        if (it != patchRadios_.end()) {
            out.push_back({n.id, it->second->rateHz(), it->second->centreHz()});
        } else {
            // Not running yet: plan against what it is set to, so the patch
            // can be judged before the device has opened.
            out.push_back({n.id, radioRate(n), n.freqHz});
        }
    }
    return out;
}

void Engine::patchReconcile() {
    // THE REPORT CONTEXT NAMES THE PATCH PAGE'S RADIOS (0.99.62), by driver kind,
    // and this is where they start and stop - a radio that opened, one that was
    // switched off or changed, one that faulted and was retired - so the block is
    // rendered on the way out, whichever of the paths below was taken. Without it
    // a fault on a patch radio's thread was reported as a fault with no radio at
    // all (`source: siggen`, `device-open: no`).
    DiagContextOnExit refreshOnExit{*this};
    // THE DEVICE LISTS. Until 0.99.40 the page read the native list and asked
    // for the SoapySDR scan (2026-09-23: a B200 is only found by that scan)
    // on the frame it opened. The scan is still asked for as a WISH, not fired
    // once (patchScanWanted_, run below on the first frame the scan plan
    // allows - a radio still opening defers it), and scanSoapy() still runs
    // beside open radios, leaving their drivers out.
    //
    // NOT ON SHOWING THE VIEW ANY MORE (0.99.40). The patch is now the view
    // the application opens on and is switched to and fro all day. A
    // SoapySDR scan asked for here would run the vendor probe - which opens
    // and resets USB radios - at every launch and every switch, the very
    // thing the constructor refuses to do; and even the native walk (which
    // opens nothing) asks the SDRplay service for its list, which before this
    // happened at launch only for a user restoring a native radio. So the
    // view asks for NO list. They are read when the user asks for one: a
    // Radio's device list opened, "Look for radios", or a Radio part added
    // (it starts on a free radio, so it needs the native list).

    // --- the receiver's radio goes to the patch ------------------------------
    // ONLY WHILE THE PATCH RUNS (0.99.18): an open page with the patch stopped
    // leaves the receiver alone, so a patch can be built while listening.
    // Only a live DEVICE is taken (a file or the generator is not a radio),
    // and never mid-open: the answer is waited for, then taken. The
    // receiver's SOUND CARD is lent the same way (gui::receiverSourceForPatch):
    // left with the receiver, a patch radio on the same card would open a
    // second stream on it, which WASAPI exclusive mode refuses outright. The
    // card is described by what is RUNNING (soundCardLive_), never by the
    // Source section's controls, which may have been edited and not Opened.
    const cascade::gui::ReceiverLoan loan = cascade::gui::receiverSourceForPatch(
        patchRunning_, rx().sourceKind_, rx().device_ != nullptr, rx().deviceOpenPending_, rx().deviceArgs_,
        soundCardOpenPending_, soundCardLive_);
    if (loan.take) {
        PatchMainKeep keep;
        keep.valid = true;
        keep.kind = loan.kind;
        keep.args = loan.args;
        keep.card = loan.card;
        keep.label = loan.kind == "soundcard"
                         ? std::string(tr("Sound card")) + ": " + loan.card.device + " (" +
                               loan.card.hostApi + ")"
                         : rx().deviceModel_;
        keep.rateHz = rx().pipeline_.activeSource().sampleRateHz();
        // The AIR centre, which may be below 0 Hz through a converter; no
        // value only when the radio has never been tuned.
        keep.centreHz = carriedAirCentre();
        cascade::core::diagLogf(
            "patch: the receiver's radio (%s) is handed to the patch page; the receiver "
            "runs on the signal generator until the patch is stopped",
            keptRadioForLog(keep.kind, keep.card, keep.label).c_str());
        selectSource(0);
        // ...AND THE CONFIG STILL NAMES IT: currentConfig() saves the radio
        // held here rather than the generator standing in for it, so a
        // session closed with the page open starts on the radio next time.
        // The Source panel meanwhile says plainly "Signal generator".
        patchMainKeep_ = keep;
        // A patch that has not chosen a device for its radios yet gets this
        // one - the radio the user was just listening to.
        for (const pc::Node& n0 : patchGraph_.nodes()) {
            if (n0.kind != pc::NodeKind::Radio || !n0.device.empty()) { continue; }
            if (pc::Node* n = patchGraph_.mutableNode(n0.id)) {
                n->device = pc::makeDeviceKey(keep.kind, keep.args);
                // A node with a centre of its own keeps it. The carried one is
                // marked chosen, never judged by its value: 0 Hz on the air is
                // a centre (see pc::Node::centreChosen).
                if (!pc::radioCentreSet(*n) && keep.centreHz.has_value()) {
                    n->freqHz = *keep.centreHz;
                    n->centreChosen = true;
                }
                if (n->rateHz <= 0.0) { n->rateHz = keep.rateHz; }
            }
            break;   // one radio only: the device cannot be on two
        }
    }

    // --- answers from hardware opens -------------------------------------------
    for (auto it = patchRadioPending_.begin(); it != patchRadioPending_.end();) {
        if (it->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        const pc::NodeId id = it->first;
        PatchRadioOpen r = it->second.get();
        const std::string as = patchRadioPendingAs_[id];
        const std::string openedKey = patchRadioPendingKey_[id];   // what the worker was opening (the node may name something else by now)
        it = patchRadioPending_.erase(it);
        patchRadioPendingAs_.erase(id);
        patchRadioPendingKey_.erase(id);
        const pc::Node* n = patchGraph_.find(id);
        if (n == nullptr || openedAs(*n) != as || !n->on || !patchRunning_) {
            // The node went, was changed or switched off while the device
            // opened, or the patch stopped: this device is not wanted any
            // more. Dropping r closes it.
            // THE JOURNAL ALREADY SAID THIS OPEN STARTED, so it says how it ended, as for a receiver's open the user moved on from (finishDeviceOpen).
            // A recording is not a radio: both calls file nothing for it.
            const double askedRate = n != nullptr ? radioRate(*n) : 0.0;
            if (!r.src) {
                reportFailedOpen(pc::deviceDriver(openedKey), pc::deviceArgs(openedKey), r.error.empty() ? std::string("the device would not open") : r.error,
                                 cascade::core::radioreport::Trigger::PatchRadio, /*superseded=*/true, askedRate, r.openMs);
            } else {
                journalOpenSuperseded(pc::deviceDriver(openedKey), pc::deviceArgs(openedKey), cascade::core::radioreport::Trigger::PatchRadio, askedRate, r.openMs);
            }
            continue;
        }
        if (!r.src) {
            patchRadioError_[id] = r.error.empty() ? "the device would not open" : r.error;
            patchRadioFailedAs_[id] = as;
            // THE PATCH PAGE'S RADIO THAT WOULD NOT OPEN is counted as the
            // receiver's is (0.99.64, core/health_events.hpp): the driver kind
            // and a reason class, nothing of the message.
            if (const std::string kind = pc::deviceDriver(n->device);
                kind != "file" && kind != "siggen") {
                cascade::core::health::noteRadioFail(kind, patchRadioError_[id]);
            }
            // ...and as its own report (radio reports, D4): the driver key and arguments of the node's device key, the reason as the open gave it. (A
            // recording or the generator is not a physical radio: reportFailedOpen files nothing for them.)
            reportFailedOpen(pc::deviceDriver(n->device), pc::deviceArgs(n->device), patchRadioError_[id], cascade::core::radioreport::Trigger::PatchRadio,
                             /*superseded=*/false, radioRate(*n), r.openMs);
            if (pc::isIqFileKey(n->device)) {
                // The NODE, never the file's name: a path is the user's data, and the
                // reason a recording would not open can carry it.
                cascade::core::diagWarnf("patch: radio node %u: its I/Q recording would not open",
                                         static_cast<unsigned>(id));
                cascade::core::health::noteRecovered(cascade::core::health::Recovered::IqFileGone);   // counted and filed as the start-up restore's recording is
            } else {
                cascade::core::diagWarnf("patch: radio node %u would not open: %s",
                                         static_cast<unsigned>(id), patchRadioError_[id].c_str());
            }
            continue;
        }
        // A RECORDING'S RATE IS THE FILE'S, and the node takes it (the open's worker read the header; the node's 2.4 MS/s default is not what the
        // file holds). Taking it does not reopen the radio: openedAs leaves a recording's rate out.
        if (pc::isIqFileKey(n->device)) {
            if (pc::Node* mn = patchGraph_.mutableNode(id); mn != nullptr && std::fabs(mn->rateHz - r.src->sampleRateHz()) > 0.5) {
                mn->rateHz = r.src->sampleRateHz();
            }
        }
        const cascade::source::IqSource* const opened = r.src.get();   // (the radio below owns it; the journal's "ok" asks it for its firmware)
        adoptHackRfBoardName(*r.src, pc::deviceArgs(n->device));
        // the radio's drivers say what happens to it (a refused setting, a stalled stream) through this object: announce which radio it is
        if (const std::string pk = pc::deviceDriver(n->device); pk != "file" && pk != "siggen") {
            const std::string pa = pc::deviceArgs(n->device);
            cascade::core::radioreport::registerSource(r.src.get(), cascade::core::radioreport::identify(pk, pa, pk == "soapy" ? std::string() : nativeLabelFor(pk, pa)));
        }
        auto radio = std::make_unique<pc::PatchRadio>(id, std::move(r.src), r.label);
        // THE SAME CONVERTER the receiver uses for this device (keyed alike:
        // core::converterRadioKey IS the patch device key), so the node's
        // frequency is an air frequency here too.
        radio->setConverter(converterForKey(n->device));
        // THE SAME CRYSTAL CORRECTION the receiver uses for this device
        // (0.99.56), as the worker applied it before its first tune: in the
        // radio, or by retuning - then the view reads that tune back exactly.
        radio->noteRadioPpm(r.radioPpm);
        if (r.softwarePpm != 0.0) { radio->setSoftwarePpm(r.softwarePpm, r.ppmMemo); }
        std::string err;
        if (!radio->start(err)) {
            patchRadioError_[id] = err;
            patchRadioFailedAs_[id] = as;
            cascade::core::diagWarnf("patch: radio node %u would not start: %s",
                                     static_cast<unsigned>(id), err.c_str());
            // opened and then would not start: the same failure of a radio as one that would not open, filed the same way
            reportFailedOpen(pc::deviceDriver(n->device), pc::deviceArgs(n->device), err, cascade::core::radioreport::Trigger::PatchRadio,
                             /*superseded=*/false, radioRate(*n), r.openMs);
            continue;
        }
        // THE OPEN WORKED AND THE STREAM STARTED: the journal's "ok", as a receiver's open writes it.
        journalPatchOpenOk(pc::deviceDriver(n->device), pc::deviceArgs(n->device), radioRate(*n), r.openMs, radio->centreHz(), opened);
        if (!r.error.empty()) { patchRadioError_[id] = r.error; } else { patchRadioError_.erase(id); }
        patchRadioFailedAs_.erase(id);
        cascade::core::diagLogf("patch: radio node %u running %s at %.0f S/s",
                                static_cast<unsigned>(id), patchRadioForLog(n->device, r.label).c_str(),
                                radio->rateHz());
        patchRadioOpenedAs_[id] = as;
        patchRadioOpenedKey_[id] = n->device;
        patchRadios_[id] = std::move(radio);
        patchRadioSig_.erase(id);
        if (const std::string kind = pc::deviceDriver(n->device); kind != "file" && kind != "siggen") {
            cascade::core::health::noteRadioOpen(kind);
            patchRadioWatch_[id] = kind;
        }
        // (Master also counted the radio for the beta-tester usage record here. That record is the WINDOW's, so the window reads the patch's open radios instead:
        // AppWindow::testerNoteFacts, stub campaign B15.)
    }

    // WHO HOLDS WHICH RADIO, from the state as it stands now: after the receiver's radio has been lent, and before the radios that should run are chosen.
    rebuildDeviceLedger();

    // --- which radios should run ------------------------------------------------
    // A radio runs while the patch runs AND its own switch is on. A radio
    // switched off forgets why it last failed, so switching it on again is
    // also the way to try a device that would not open.
    std::set<pc::NodeId> wanted;
    for (const pc::Node& n : patchGraph_.nodes()) {
        if (n.kind != pc::NodeKind::Radio || n.device.empty()) { continue; }
        if (!n.on) {
            patchRadioFailedAs_.erase(n.id);
            patchRadioError_.erase(n.id);
            continue;
        }
        if (!patchRunning_) { continue; }
        if (patchLedgerRefusal_.count(n.id) != 0) { continue; }   // DeviceTwice (or the limit): never opened; the ledger says who holds it
        wanted.insert(n.id);
    }

    // Stop what is running and not wanted, or wanted differently.
    for (auto it = patchRadios_.begin(); it != patchRadios_.end();) {
        const pc::Node* n = patchGraph_.find(it->first);
        const bool keep = n != nullptr && wanted.count(it->first) != 0 &&
                          patchRadioOpenedAs_[it->first] == openedAs(*n) &&
                          it->second->fault().empty();
        if (keep) {
            ++it;
            continue;
        }
        const pc::NodeId id = it->first;
        if (!it->second->fault().empty()) {
            patchRadioError_[id] = it->second->fault();
            patchRadioFailedAs_[id] = patchRadioOpenedAs_[id];
            // A RECORDING'S FAULT NAMES THE FILE ("I/O error while reading 'IQ file: <name>'"), and
            // a log line never does (0.99.65): the line says which node and that it was a recording;
            // the words, file name and all, are on the node's face for the person who chose it.
            if (n != nullptr && pc::isIqFileKey(n->device)) {
                cascade::core::diagWarnf(
                    "patch: radio node %u stopped: its I/Q recording could not be read any further",
                    static_cast<unsigned>(id));
            } else {
                cascade::core::diagWarnf("patch: radio stopped: %s", it->second->fault().c_str());
                // a patch radio that faulted ended like the receiver's: its driver's own report (when it made one) stands, else this is the ending
                cascade::core::radioreport::noteDeviceFault(nullptr, n != nullptr ? pc::deviceDriver(n->device).c_str() : "", "the patch radio stopped", it->second->fault());
            }
        }
        {
            // A PATCH RADIO'S STOP AND CLOSE ARE BOUNDED WAITS ON THIS THREAD, the same ones a receiver's removal makes (review of fix/freezes part 3, F9): the source's own stop (the device lock,
            // kControlLockWait 1500, and the vendor's deactivate, kVendorCallWait 1500, with the stall restart's give-back, kRestartGiveBack, while one is in flight), then the reader's join
            // (PatchRadio::kStopWaitMs 3000, the pipeline's kSourceJoinWait's twin), then the destructor closes the device (the same lock wait, give-back and vendor call): one radio is
            // stopWaitMs sum + the close = kRemovalWorstMs() (12000 ms with kRestartGiveBack 1500; core/stall_context.hpp), which fits under kStopThresholdMs. The scope names the
            // phase and the beat at the end of EACH radio restarts the clock, so a patch of several radios is judged one radio at a time, as the pass's other stops are.
            const cascade::core::stall::PassPhaseScope inStop(cascade::core::stall::PassPhase::Stop);
            settlePatchRadioSamples(id);   // before the stop, which may let go of what the reader shares
            it->second->stop();
            it = patchRadios_.erase(it);
            controlWatchdog_.heartbeat();
        }
        patchRadioOpenedAs_.erase(id);
        patchRadioOpenedKey_.erase(id);
        patchRadioSig_.erase(id);
        patchSpectra_.erase(id);
        patchRefusedBy_.erase(id);
    }

    // Start what is wanted and not running.
    for (const pc::NodeId id : wanted) {
        pc::Node* n = patchGraph_.mutableNode(id);
        if (n == nullptr) { continue; }
        const std::string as = openedAs(*n);
        if (patchRadios_.count(id) != 0) {
            // Running: follow the node's centre, and learn it from the device
            // when the node has none.
            pc::PatchRadio& r = *patchRadios_[id];
            // A converter changed in the Source section while this radio runs
            // takes effect here; the follow below then retunes the radio so
            // the node's AIR frequency is what it hears.
            const cascade::core::ConverterSetting conv = converterForKey(n->device);
            if (r.converter() != conv) { r.setConverter(conv); }
            // So does a crystal correction switched or changed there (0.99.56):
            // a radio that corrects itself is sent the new value; any other is
            // retuned so the node's frequency is where it really sits.
            const double ppm = ppmForPatchDevice(n->device);
            if (r.radioCorrects()) {
                if (r.radioPpm() != ppm && !r.setRadioPpm(ppm)) {
                    r.noteRadioPpm(ppm);   // asked once; the reason is on the node
                    patchRadioError_[id] = "the radio refused the frequency correction";
                }
            } else if (r.softwarePpm() != ppm) {
                r.setSoftwarePpm(ppm);
                if (pc::radioCentreSet(*n)) { r.setCentreHz(n->freqHz); }
            }
            if (!pc::radioCentreSet(*n)) {
                n->freqHz = r.centreHz();
                n->centreChosen = true;
            } else if (std::fabs(r.centreHz() - n->freqHz) > 0.5) {
                if (!r.setCentreHz(n->freqHz)) {
                    patchRadioError_[id] = "the device refused that frequency";
                } else {
                    patchRadioError_.erase(id);
                }
            }
            continue;
        }
        if (patchRadioPending_.count(id) != 0) { continue; }   // its answer is coming
        if (patchRadioFailedAs_.count(id) != 0 && patchRadioFailedAs_[id] == as) { continue; }
        const double rate = radioRate(*n);
        const double centre = n->freqHz;
        // The node's frequency is AIR; the device is told it through the
        // converter remembered for it (off unless the user set one there).
        const cascade::core::ConverterSetting conv = converterForKey(n->device);
        // AN I/Q RECORDING (0.99.40). Its header is read - an ifstream on a path that can be a network share or a drive that has spun down -
        // and that is the open worker's, like every hardware radio's (stub campaign B19; master did the same in 0.99.65): it was done here,
        // inline, on the pass ("bounded, and no USB walk to wait for" - and still a stall on a slow disk). The answer is collected at the top of
        // this function, where the node's rate is taken from the file (which does not reopen it: openedAs leaves a recording's rate out) and the
        // radio started. Its CENTRE is the node's frequency: the air frequency the recording is baseband around, told to the file as the
        // receiver's file is told one (through the "file" converter, off unless the user set it) - converted HERE, on the thread that owns the
        // setting.
        if (pc::isIqFileKey(n->device)) {
            const double radioHz =
                (pc::radioCentreSet(*n) && cascade::core::airReachable(conv, centre))
                    ? cascade::core::radioFromAir(conv, centre)
                    : 0.0;
            patchRadioPendingAs_[id] = as;
            patchRadioPendingKey_[id] = n->device;
            patchRadioError_.erase(id);
            const auto hook = diskHook();
            patchRadioPending_[id] = std::async(std::launch::async, [device = n->device, radioHz, hook]() {
                // THE HEARTBEAT (core/thread_beats.hpp, 6.27): a patch radio's open is the thread's life.
                cascade::core::beats::Registration beat(cascade::core::beats::kThreadPatchOpen);
                beat.beat("open");
                PatchRadioOpen r;
                r.label = "I/Q recording";
                if (hook) { hook(); }
                std::string err;
                std::unique_ptr<cascade::source::IqFileSource> file = pc::openIqRecording(device, radioHz, err);
                if (!file) {
                    r.error = err;
                    return r;
                }
                r.src = std::move(file);
                return r;
            });
            continue;
        }
        if (pc::isGeneratorKey(n->device)) {
            auto radio = std::make_unique<pc::PatchRadio>(
                id,
                makePatchGenerator(rate, cascade::core::radioFromAir(
                                             conv, pc::radioCentreSet(*n) ? centre : 100.0e6)),
                "Signal generator");
            radio->setConverter(conv);
            std::string err;
            if (!radio->start(err)) {
                patchRadioError_[id] = err;
                patchRadioFailedAs_[id] = as;
                continue;
            }
            if (!pc::radioCentreSet(*n)) {
                n->freqHz = radio->centreHz();
                n->centreChosen = true;
            }
            patchRadioError_.erase(id);
            patchRadioFailedAs_.erase(id);
            patchRadioOpenedAs_[id] = as;
            patchRadios_[id] = std::move(radio);
            patchRadioSig_.erase(id);
            continue;
        }
        const std::string driver = pc::deviceDriver(n->device);
        // A sound card opens as the Source section has it set up when it is
        // the same card (format, channel, centre), plain real mono otherwise.
        const std::string args = driver == "soundcard" ? soundCardPatchArgs(pc::deviceArgs(n->device))
                                                       : pc::deviceArgs(n->device);
        // NOT UNDER A SCAN THAT MAY PROBE IT (2026-09-23). The Source panel
        // greys itself out while a scan runs, so the receiver never opens a
        // radio under one; the patch opens its own radios and did not wait -
        // and a scan probing the dongle being opened is the 0.90.0 fault. It
        // waits for the scan and is started on the frame after it ends.
        if (soapyScanPending_ && cascade::gui::scanMayProbe(soapyScanSkip_, driver, args)) {
            continue;
        }
        const std::string label = patchDeviceLabel(n->device);
        patchRadioPendingAs_[id] = as;
        patchRadioPendingKey_[id] = n->device;
        patchRadioError_.erase(id);
        // Converted HERE, on the GUI thread that owns the remembered settings;
        // the worker only ever sees the radio's own figure. No value = "leave
        // it": a node with no centre yet, or one this radio's converter cannot
        // deliver. The node's AIR centre may be below 0 Hz (see
        // pc::radioCentreSet) - whether it can be sent is airReachable's call.
        const std::optional<double> radioCentre =
            (pc::radioCentreSet(*n) && cascade::core::airReachable(conv, centre))
                ? std::optional<double>(cascade::core::radioFromAir(conv, centre))
                : std::nullopt;
        // This radio's crystal correction, read HERE for the same reason: the
        // worker applies it before the first tune (0 = none, nothing sent).
        const double ppm = ppmForPatchDevice(n->device);
        // THE JOURNAL'S "OPEN STARTED", on disk before the driver is called, as for a receiver's open. The radio is named by the node's own device
        // key, as its other events are.
        journalOpenStart(driver, pc::deviceArgs(n->device), cascade::core::radioreport::Trigger::PatchRadio, rate);
        patchRadioPending_[id] = std::async(std::launch::async, [driver, args, label, rate,
                                                                 centre = radioCentre, ppm]() {
            cascade::core::beats::Registration beat(cascade::core::beats::kThreadPatchOpen);
            beat.beat("open");
            PatchRadioOpen r;
            r.label = label;
            // SoapySDR's modules are loaded by its enumeration, and the
            // receiver only ever opens a SoapySDR device after its own scan
            // has run one. A patch can name a B200 before any scan this
            // session (a saved patch, the page opened first), and then
            // Device::make() answers "no match" in five milliseconds without
            // looking. Loading the modules - guarded, and without probing any
            // device - is what the scan would have done first.
            if (driver == "soapy") {
                std::string names;
                for (const std::string& d : cascade::source::SoapySource::driverNames()) {
                    names += names.empty() ? d : ", " + d;
                }
                cascade::core::diagLogf("patch: SoapySDR drivers loaded: %s",
                                        names.empty() ? "(none)" : names.c_str());
            }
            const auto openT0 = std::chrono::steady_clock::now();
            std::unique_ptr<cascade::source::DeviceSource> dev = makeDeviceSource(driver);
            if (!dev) {
                r.error = "\"" + driver + "\" is not a device this build can open";
                return r;
            }
            const bool opened = dev->open(args);
            const double tookMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - openT0).count();
            r.openMs = static_cast<long long>(tookMs);
            cascade::core::diagLogf("patch: %s open took %.0f ms", driver.c_str(), tookMs);
            if (!opened) {
                const char* why = dev->lastError();
                r.error = (why != nullptr && *why != '\0')
                              ? why
                              : "the device would not open - is another program using it?";
                return r;
            }
            const cascade::core::radioreport::SettingFromScope fromRestore(cascade::core::radioreport::SettingFrom::Restore);   // the patch node's saved settings, put on the radio
            // A rate or a centre the radio refuses is not fatal: it keeps its
            // own, the face shows what it is actually running at, and the
            // reason is kept - as is the reason for a rate the driver COERCED
            // on a call that succeeded (an RX888 in VHF mode, a Pluto above
            // its maximum), which through 0.99.34 was never read.
            const cascade::gui::RateSetOutcome set =
                cascade::gui::applySourceRate(*dev, rate, std::string(), /*explicitRequest=*/false, "open");
            if (!set.ok) {
                r.error = "the radio refused " + std::to_string(rate / 1e6).substr(0, 5) +
                          " MS/s and runs at its own rate";
            } else if (!set.sourceError.empty()) {
                r.error = set.sourceError;
            }
            // THE CRYSTAL CORRECTION, before the first tune (0.99.56): in the radio
            // when it corrects its own crystal, otherwise by telling it the
            // corrected frequency - with a memo of that tune, so the view the radio
            // is handed to reads it back exactly.
            double told = centre.value_or(0.0);
            if (ppm != 0.0) {
                if (dev->hasFrequencyCorrection()) {
                    cascade::core::radioreport::RefusalWatch ppmWatch;   // said here when the driver did not say it (held until the radio is registered)
                    if (dev->setFrequencyCorrectionPpm(ppm)) {
                        r.radioPpm = ppm;
                    } else {
                        ppmWatch.noteRefusalIfSilent(dev.get(), driver.c_str(), cascade::core::radioreport::Control::Ppm, dev->lastError());
                        if (r.error.empty()) { r.error = "the radio refused the frequency correction"; }
                    }
                } else {
                    r.softwarePpm = ppm;
                    if (centre.has_value()) {
                        told = cascade::core::ppmRequestHz(*centre, ppm);
                        r.ppmMemo = cascade::core::PpmMemo{true, *centre, told};
                    }
                }
                cascade::core::diagLogf("patch: %s frequency correction %s ppm %s", driver.c_str(),
                                        cascade::core::ppmText(ppm).c_str(),
                                        r.radioPpm != 0.0 ? "in the radio" : "by retuning");
            }
            if (centre.has_value() && !dev->setCenterFrequencyHz(told)) {
                r.ppmMemo = cascade::core::PpmMemo{};
            }
            // A patch radio has no gain slider of its own yet, so the radio's
            // own automatic gain is used where it has one - a dongle left at
            // its power-on gain hears very little.
            if (dev->autoGainSupported()) { dev->setAutoGain(true); }
            r.src = std::move(dev);
            return r;
        });
    }

    // --- the page's own scan, once the radios above are under way -------------
    // LAST, and that is the fix for the hardware check's finding: asked at the
    // top of this function on the page's first frame, the scan saw no radio
    // yet, went WHOLE-BUS, and the radios below then opened under it. Asked
    // here, a radio just started is pending, the plan defers, and the scan
    // runs once every radio is open - leaving their drivers out.
    if (patchScanWanted_ && !soapyScanPending_ &&
        soapyScanPlan().mode != cascade::gui::SoapyScanMode::Defer) {
        patchScanWanted_ = false;
        scanSoapy();
    }

    // --- every radio: retire dead sets, take the newest spectrum ---------------
    for (auto& [id, radio] : patchRadios_) {
        radio->runner().reap();
        PatchSpectrum& s = patchSpectra_[id];
        radio->spectrum(s.db, s.seq);
    }
}

void Engine::patchPublishSets() {
    if (testHooks_.patchPublishing != nullptr) { testHooks_.patchPublishing(patchGraph_); }
    // --- each speaker's output --------------------------------------------------
    std::set<pc::NodeId> live;
    for (const pc::AudioSinkPlan& sp : patchPlan_.sinks) {
        if (patchRadios_.count(sp.radio) == 0) { continue; }   // nothing to write yet
        const pc::Node* n = patchGraph_.find(sp.sink);
        if (n == nullptr) { continue; }
        live.insert(sp.sink);
        const std::string key = n->device.empty() ? std::string("wav") : n->device;
        const auto made = patchDestMadeFor_.find(sp.sink);
        if (made != patchDestMadeFor_.end() && made->second == key) { continue; }

        std::string err;
        std::shared_ptr<pc::AudioDest> dest;
        const std::string prefix = pc::patchFilePrefix(static_cast<unsigned>(sp.sink), n->name);
        switch (pc::outputKind(key)) {
            case pc::OutputKind::Wav:
                // THE DISK IS NOT WAITED FOR (0.99.64, docs/DIAGNOSTICS.md): the destination exists at once and takes samples, its file is opened
                // by a worker of its own, and a file that could not be made says so through the node's error a pass later.
                dest = pc::makeWavDestAsync(recordDir_, prefix, err, &patchDestSeams_);
                break;
            case pc::OutputKind::Mp3: {
                dest = pc::makeMp3Dest(recordDir_, prefix, err, &patchDestSeams_);
                if (!dest) {
                    // THE FILE STILL GETS WRITTEN: an MP3 this build cannot
                    // make is a WAV, and the face says so.
                    std::string werr;
                    dest = pc::makeWavDestAsync(recordDir_, prefix, werr, &patchDestSeams_);
                    err += dest ? " - writing WAV instead" : "; " + werr;
                }
                break;
            }
            case pc::OutputKind::Speakers:
                // With the receiver's buffer (0.99.73): a fixed setting, or a
                // lead the receiver has had to deepen, is not lost on a speaker
                // made afterwards.
                dest = pc::makeDeviceDest(std::string{}, err, audioLeadNowMs());
                break;
            case pc::OutputKind::Device:
                dest = pc::makeDeviceDest(pc::outputDeviceName(key), err, audioLeadNowMs());
                break;
        }
        bool replaced = false;
        for (auto& d : patchDests_) {
            if (d.first == sp.sink) {
                d.second = dest;
                replaced = true;
            }
        }
        if (!replaced) { patchDests_.emplace_back(sp.sink, dest); }
        patchDestMadeFor_[sp.sink] = key;
        if (err.empty()) {
            patchDestError_.erase(sp.sink);
        } else {
            patchDestError_[sp.sink] = err;
        }
        cascade::core::diagLogf("patch: speaker node %u -> %s%s%s",
                                static_cast<unsigned>(sp.sink), destKind(dest.get()),
                                err.empty() ? "" : " - ", err.c_str());
    }
    // Speakers that stopped playing lose their output. The file is finalised
    // when the running set that still holds it is retired.
    for (auto it = patchDests_.begin(); it != patchDests_.end();) {
        if (live.count(it->first) != 0) {
            ++it;
            continue;
        }
        patchDestMadeFor_.erase(it->first);
        patchDestError_.erase(it->first);
        it = patchDests_.erase(it);
    }

    // --- each radio's set -------------------------------------------------------
    for (auto& [id, radio] : patchRadios_) {
        const double rate = radio->rateHz();
        const std::string sig = pc::radioSignature(patchPlan_, patchEffective_, id, rate,
                                                   &patchCatalogue_, &patchApis_, patchDests_);
        const auto have = patchRadioSig_.find(id);
        if (have != patchRadioSig_.end() && have->second == sig) { continue; }
        std::shared_ptr<pc::StripSet> set = pc::buildRadioSet(
            patchPlan_, patchEffective_, id, rate, &patchCatalogue_, &patchApis_, patchDests_);
        patchRefusedBy_[id] = set->refused;
        for (const auto& d : set->decoders) {
            patchDecoderFaces_.erase(d->node);
            patchFirstLineLogged_.erase(d->node);
            const pc::Node* dn = patchGraph_.find(d->node);
            cascade::core::diagLogf("patch: decoder node %u (%s) started on radio node %u at "
                                    "%.0f S/s",
                                    static_cast<unsigned>(d->node),
                                    dn != nullptr ? dn->plugin.c_str() : "?",
                                    static_cast<unsigned>(id), d->rateHz);
        }
        for (const pc::NodeId r : set->refused) {
            const pc::Node* n = patchGraph_.find(r);
            cascade::core::diagLogf("patch: decoder node %u (%s) refused to start",
                                    static_cast<unsigned>(r),
                                    n != nullptr ? n->plugin.c_str() : "?");
        }
        radio->runner().publish(std::move(set));
        patchRadioSig_[id] = sig;
    }
    // Every demodulator's squelch, live - after any publish, so a new set's
    // channels get the setting from their first block.
    patchPushSquelch();
    patchRefused_.clear();
    for (const auto& [id, list] : patchRefusedBy_) {
        (void)id;
        patchRefused_.insert(patchRefused_.end(), list.begin(), list.end());
    }
}

void Engine::patchStopAll(bool restoreMain) {
    // Every radio is retired below, and the block names the running ones (see
    // patchReconcile), so it is rendered on every way out of here, the early
    // return included. Rendered AFTER the radios are gone: a fault while one is
    // being closed is still reported with that radio running, which is true.
    DiagContextOnExit refreshOnExit{*this};
    if (!patchRadios_.empty()) {
        // Worded apart, so a log says which: a patch stopped (STOP, ALL OFF,
        // the receiver view chosen) or the application closing.
        if (restoreMain) {
            cascade::core::diagLogf("patch: %zu patch radio(s) closing", patchRadios_.size());
        } else {
            cascade::core::diagLogf("patch: shutting down - %zu patch radio(s) closing",
                                    patchRadios_.size());
        }
    }
    // EVERY STOP BELOW IS THE STOP PHASE'S, one radio per beat (review of fix/freezes part 3, F9): each radio's stop is the source's lock wait and vendor call plus the reader's join
    // (PatchRadio::kStopWaitMs 3000), 7500 ms worst (with kRestartGiveBack 1500); the destruction after the loop closes each device (kControlLockWait + kRestartGiveBack +
    // kVendorCallWait, 4500 ms) and beats after each, so the worst between two beats is one radio's removal, kRemovalWorstMs() (core/stall_context.hpp), which fits under kStopThresholdMs
    // however many radios there are. (A reader abandoned past its join is flushed by PatchRadio::stop() itself: that wait is for a plugin's own call and has no bound here.)
    {
        const cascade::core::stall::PassPhaseScope inStop(cascade::core::stall::PassPhase::Stop);
        for (auto& [id, radio] : patchRadios_) {
            settlePatchRadioSamples(id);
            radio->stop();
            controlWatchdog_.heartbeat();
        }
        // Destroying the radios destroys their runners and every set in them - on
        // this thread, after the readers have stopped - which finalises each
        // speaker's file and destroys each decoder handle where the ABI wants it.
        // ONE WAIT FOR EVERY SOUND CARD AMONG THEM: each card's close is handed to
        // its own thread as the radios go, and the batch then waits for all of
        // them against a single kCloseWaitMs deadline - five cards whose closes
        // hang cost one second here, not five.
        {
            cascade::source::SoundCardSource::CloseBatch closes;
            while (!patchRadios_.empty()) {   // (one at a time, so each device's close is followed by a beat: patchRadios_.clear() did the same destructions in one go)
                // FROM THE BACK: on this compiler clear() destroys the map's nodes in DESCENDING key order (xtree: right subtree, node, left), and the radios keep that order (review S1)
                patchRadios_.erase(std::prev(patchRadios_.end()));
                controlWatchdog_.heartbeat();
            }
        }
    }   // (end of the Stop phase)
    patchRadioOpenedAs_.clear();
    patchRadioOpenedKey_.clear();
    patchRadioSig_.clear();
    patchSpectra_.clear();
    patchRefusedBy_.clear();
    patchRadioError_.clear();
    patchRadioFailedAs_.clear();
    patchDests_.clear();
    patchDestMadeFor_.clear();
    patchDestError_.clear();
    // An open still in flight is NOT waited on here - a USB walk can take
    // seconds and this is the GUI thread. Its future moves to a thread of its
    // own that waits for the answer and drops it, which closes the device.
    // THE RADIO IS STILL BEING OPENED until that thread returns, so the ledger keeps it held (inFlightPatchOpens_): a receiver may not open it a second time beside it.
    for (auto& [id, fut] : patchRadioPending_) {
        auto done = std::make_shared<std::atomic<bool>>(false);
        if (const auto key = patchRadioPendingKey_.find(id); key != patchRadioPendingKey_.end() && !key->second.empty()) {
            inFlightPatchOpens_.push_back({id, key->second, done});
        }
        std::thread([f = std::move(fut), done]() mutable {
            if (f.valid()) { (void)f.get(); }   // (the result, and the device it opened, are destroyed here)
            done->store(true);
        }).detach();
    }
    patchRadioPending_.clear();
    patchRadioPendingAs_.clear();
    patchRadioPendingKey_.clear();

    if (!restoreMain || !patchMainKeep_.valid) { return; }
    // A PATCH OPEN STILL ON ITS WORKER FOR THE RADIO THE RECEIVER LENT (review D1): the hand-back is an open of that very radio, so it waits until the detached thread has returned
    // (and dropped what it opened) - the radio is still remembered for the receiver meanwhile (patchMainKeep_), and patchHandBackWhenFree does the hand-back on the first pass after.
    if (inFlightPatchOpenHolds(pc::makeDeviceKey(patchMainKeep_.kind, patchMainKeep_.args))) {
        patchHandBackWaits_ = true;
        cascade::core::diagLogf("patch: the receiver's radio is still being opened by the patch - handing it back when that open has returned");
        return;
    }
    patchHandBackMain();
}

// An open a patch radio handed to a detached thread (STOP) that has not returned, for the radio `key` or one the ledger takes for it.
bool Engine::inFlightPatchOpenHolds(const std::string& key) const {
    if (key.empty()) { return false; }
    for (const InFlightPatchOpen& o : inFlightPatchOpens_) {
        if (o.done && !o.done->load() && pc::sameDevice(o.key, key)) { return true; }
    }
    return false;
}

// The wait of patchStopAll is over when the detached open has returned; until then, nothing. Called at the head of every pass (the page closed or open). The patch running again
// ends the wait without a hand-back: the radio stays kept, and the STOP that follows hands it back as ever. A receiver that was pointed at something else meanwhile keeps that
// choice: the kept radio is forgotten, never handed back over it.
void Engine::patchHandBackWhenFree() {
    if (!patchHandBackWaits_) { return; }
    if (patchRunning_ || !patchMainKeep_.valid) {
        patchHandBackWaits_ = false;
        return;
    }
    if (inFlightPatchOpenHolds(pc::makeDeviceKey(patchMainKeep_.kind, patchMainKeep_.args))) { return; }
    patchHandBackWaits_ = false;
    SlotScope firstRadio(this, 0);
    if (rx().device_ != nullptr || rx().deviceOpenPending_ || rx().sourceKind_ != "siggen") {
        patchMainKeep_ = PatchMainKeep{};   // the receiver was given another source while it waited: that choice stands
        return;
    }
    patchHandBackMain();
}

void Engine::patchHandBackMain() {
    // --- the receiver gets its radio back ---------------------------------------
    const PatchMainKeep keep = patchMainKeep_;
    patchMainKeep_ = PatchMainKeep{};
    // A SOUND CARD goes back through its own row: reopened on a worker AS IT
    // WAS RUNNING when the patch took it (keep.card) - not with whatever the
    // Source section's controls were edited to meanwhile. The patch radio
    // above has already been destroyed, and its close waited for, so the
    // card is free. Until it is back the config goes on naming it (the rule
    // below, for a card: cfg.soundCard names the card and both radio args
    // slots keep what they had); a successful open clears that
    // (pollSoundCard), a failed one leaves it.
    if (keep.kind == "soundcard") {
        if (!rx().restoreKeep_.valid()) {
            rx().restoreKeep_ = cascade::gui::rememberedSourceAfterFailedOpen(
                "soundcard", cfgSoapyArgs_, cfgNativeArgs_, std::string(), keep.rateHz);
            soundCardRemembered_ = keep.card;
            rx().restoreKeepLabel_ = keep.label;
        }
        cascade::core::diagLogf("patch: handing %s back to the receiver",
                                keptRadioForLog(keep.kind, keep.card, keep.label).c_str());
        sourceSel_ = kSoundCardRow;
        launchSoundCardOpen(false, keep.card);
        return;
    }
    // THE RADIO STAYS SAVED UNTIL IT IS BACK (0.99.36). patchMainKeep_ was the
    // only thing making the exit save name it, and it has just been cleared:
    // a hand-back that finds the radio unlisted, or whose open fails, used to
    // leave the config naming the generator. Remembered the way a startup
    // restore that could not open it is; a successful open clears it.
    if (!rx().restoreKeep_.valid()) {
        cascade::gui::RememberedSource r;
        r.kind = keep.kind;
        if (keep.kind == "soapy") {
            r.soapyArgs = keep.args;
            r.nativeArgs = cfgNativeArgs_;
        } else {
            r.nativeArgs = keep.args;
            r.soapyArgs = cfgSoapyArgs_;
        }
        r.sampleRateHz = keep.rateHz;
        rx().restoreKeep_ = r;
        rx().restoreKeepLabel_ = keep.label;
    }
    int row = -1;
    if (keep.kind == "soapy") {
        for (std::size_t i = 0; i < soapyDevices_.size(); ++i) {
            if (soapyDevices_[i].args == keep.args) { row = soapyRowBase() + static_cast<int>(i); }
        }
    } else {
        for (std::size_t i = 0; i < nativeDevices_.size(); ++i) {
            if (nativeDevices_[i].driver == keep.kind && nativeDevices_[i].args == keep.args) {
                row = kNativeRowBase + static_cast<int>(i);
            }
        }
    }
    if (row < 0) {
        std::string buf;
        cascade::core::formatUtf8(buf,
                      tr("the radio the patch page was using (%s) is not listed any more - "
                         "choose it again in Source"),
                      keep.label.c_str());
        rx().sourceError_ = buf;
        cascade::core::diagWarnf("patch: could not hand %s back to the receiver - not listed",
                                 keptRadioForLog(keep.kind, keep.card, keep.label).c_str());
        return;
    }
    // Back where it was tuned when the patch took it: the AIR centre is handed
    // to the open itself, which sends it through THIS radio's converter. (It
    // used to be parked on the generator standing in and read back from
    // there, which lost a centre below 0 Hz on the air.)
    cascade::core::diagLogf("patch: handing %s back to the receiver",
                            keptRadioForLog(keep.kind, keep.card, keep.label).c_str());
    selectSource(row, keep.centreHz);
}

void Engine::patchPressStart() {
    if (patchRunning_) {
        patchRunning_ = false;
        return;
    }
    // START WITH EVERY RADIO SWITCHED OFF SWITCHES THEM ALL ON (see
    // switchOnForStart for why).
    (void)pc::switchOnForStart(patchGraph_);
    patchRunning_ = true;
}

void Engine::patchAllOff() {
    // EVERY RADIO OFF, and the patch stopped: the receiver gets its radio back
    // when patchApplyRunning sees the change.
    (void)pc::switchAllRadiosOff(patchGraph_);
    patchRunning_ = false;
}

void Engine::patchApplyRunning() {
    if (patchRunning_ == patchWasRunning_) { return; }
    patchWasRunning_ = patchRunning_;
    if (patchRunning_) {
        cascade::core::diagLogf("patch: START - the patch's radios open");
    } else {
        cascade::core::diagLogf("patch: STOP - every patch radio closes");
        // Every radio stops, every speaker's file is finalised, and the
        // receiver gets its radio back.
        patchStopAll(true);
    }
    // The receiver's decoders stand down while the patch runs and come back
    // when it stops.
    refreshPluginRunner();
}

// --- THE PATCH RUNTIME'S STEP OF THE PASS (API 0.3 8.12) ------------------------------------------------------
//
// It was the window's frame: drawPatchView rebuilt the catalogue, applied the transport, reconciled the radios,
// compiled and published the sets, and drawPatchPage ran the close rule - which is why the patch lists, the node
// spectra and the event's `running` bit only moved while a window drew the view. All of it is the pass's now, in the
// order the view ran it (the window's edit of the graph is a command, applied at the head of the pass, so the sets
// are built from it in the same pass).

void Engine::syncPatchGraphVersion() {
    if (patchGraphHistory_.empty()) {
        patchGraphHistory_.push_back({patchGraphVersion_, patchGraph_});
        return;
    }
    if (pc::graphsEqual(patchGraph_, patchGraphHistory_.back().graph)) { return; }
    ++patchGraphVersion_;
    patchGraphHistory_.push_back({patchGraphVersion_, patchGraph_});
    while (patchGraphHistory_.size() > kPatchGraphHistory) { patchGraphHistory_.pop_front(); }
}

void Engine::followPatchPlugins() {
    namespace pc = cascade::core::patch;
    // THE LOADED MODULES, with the id the install record gives each file (as lane E22's settings follow: followPluginSettingNames). A module no record names has no id and stays tied to its file name.
    std::vector<pc::FollowModule> modules;
    for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
        if (!lp.loaded) { continue; }
        pc::FollowModule m;
        m.key = cascade::core::pluginKey(lp);
        m.name = lp.name;
        for (const cascade::core::InstalledPlugin& ip : pluginInventory_.plugins) {
            if (!ip.id.empty() && ip.file == m.key) {
                m.id = cascade::core::pluginIdentityKey(ip.source, ip.id);
                break;
            }
        }
        modules.push_back(std::move(m));
    }
    const pc::FollowResult r = pc::followDecoderPlugins(patchGraph_, modules);
    // (the id alone in the log: a plugin site's key carries its address)
    const auto idOf = [](const std::string& key) { return key.substr(key.find_last_of(' ') + 1u); };
    for (const pc::FollowMove& mv : r.moved) {
        cascade::core::diagLogf("patch: decoder node %u follows its plugin: %s is not fitted any more, %s is the same plugin (%s%s)", static_cast<unsigned>(mv.node), mv.from.c_str(),
                                mv.to.c_str(), idOf(mv.id).c_str(), mv.how == pc::FollowHow::ByFileName ? ", found by its file name" : "");
        patchNeedLogged_.erase(std::to_string(mv.node) + "|" + mv.from);
    }
    std::set<std::string> still;
    for (const pc::FollowMissing& ms : r.missing) {
        const std::string tag = std::to_string(ms.node) + "|" + ms.key;
        still.insert(tag);
        if (!patchNeedLogged_.insert(tag).second) { continue; }
        cascade::core::diagLogf("patch: decoder node %u needs the plugin \"%s\" (%s), which is not fitted - the rest of the patch runs", static_cast<unsigned>(ms.node), ms.name.c_str(),
                                ms.key.c_str());
    }
    for (auto it = patchNeedLogged_.begin(); it != patchNeedLogged_.end();) { it = still.count(*it) != 0 ? std::next(it) : patchNeedLogged_.erase(it); }
}

void Engine::compilePatchPlan() {
    // EACH RADIO ITS OWN (0.99.17): every channel is measured against the radio it hangs off - the running device's
    // readback, or the node's settings before it opens.
    patchEffective_ = patchGraph_.effective();   // wire-a second pass: bypassed parts are spliced out of what is planned and built (the document keeps them)
    patchPlan_ = pc::compile(patchEffective_, patchRadioInfos(), &patchCatalogue_);
    // A radio whose device would not open is a problem only the attempt could find, as a refusing plugin is. (It
    // also clears `runnable`.)
    for (const auto& [id, as] : patchRadioFailedAs_) {
        (void)as;
        if (patchRadios_.count(id) == 0 && patchGraph_.find(id) != nullptr) {
            patchPlan_.problems.push_back({id, pc::Problem::RadioFailed});
            patchPlan_.runnable = false;
        }
    }
    // A plugin that refused to create() an instance in the last build is a problem the plan cannot know about - it
    // is only discovered by asking the plugin. It does NOT clear `runnable`: the window always drew "This patch can
    // run." beside a refused plugin, and fact.patch.runnable says the same (API 0.3 8.12).
    for (const pc::NodeId id : patchRefused_) { patchPlan_.problems.push_back({id, pc::Problem::PluginRefused}); }
}

void Engine::pumpPatch() {
    patchHandBackWhenFree();
    syncPatchGraphVersion();
    // A RUNNING PATCH IS KEPT WHEN THE VIEW IS LEFT (lane E38), for a window that said it shows one wherever the person is (patchKeepRunning_): the step below goes on while the patch runs, the
    // page showing or not - the catalogue, the radios, the plan and the sets - so a plugin update, a STOP or a radio's fault is handled as ever. The close rule below is for a patch that is
    // not running (or a window that did not say). WHY IT WAS EVER STOPPED: "a patch still playing from a window you have closed is a receiver whose controls you cannot find"; the window's
    // status-bar chip (PATCH RUNNING, with a Stop) is the way to find them, and the receiver's radio stays lent to the patch exactly as it was (patchMainKeep_).
    const bool keptRunning = !patchPageOpen_ && patchKeepRunning_ && patchRunning_;
    // A STOP FROM ANOTHER PAGE (the chip's key): the patch was kept, now it is not running - the stop is applied by its own path, so the log says STOP, not "view closed".
    if (!patchPageOpen_ && patchKeepRunning_ && !patchRunning_ && patchWasRunning_) { patchApplyRunning(); }
    if (!patchPageOpen_ && !keptRunning) {
        patchLedgerRefusal_.clear();   // nothing is judged while the page is closed
        // CLOSING THE PAGE STOPS THE PATCH. The page took the radios over when it opened, so handing them back when
        // it closes is the only symmetric answer - and a patch still playing from a window you have closed is a
        // receiver whose controls you cannot find. SINCE 0.99.40 "CLOSED" IS "THE RECEIVER VIEW WAS CHOSEN": the
        // page is the main window's patch face, and leaving it does exactly what closing the page did.
        if (patchWasOpen_) {
            cascade::core::diagLogf("patch: view closed%s",
                                    patchRunning_ ? " while running - every patch radio closes and the receiver "
                                                    "gets its radio back"
                                                  : "");
            patchWasOpen_ = false;
            patchRunning_ = false;
            patchWasRunning_ = false;
            // Forgotten with the set, so reopening builds a fresh one.
            patchDspSig_.clear();
            patchRefused_.clear();
            // Every patch radio stops, every speaker's file is finalised, and the receiver gets its radio back
            // (0.99.17)...
            patchStopAll(true);
            // ...and the receiver's decoders come back.
            refreshPluginRunner();
        }
        return;
    }
    // The installed decoder plugins, fresh each pass: a plugin installed from the store a moment ago is a part now,
    // and one the user just stopped is not.
    rebuildPatchCatalogue();
    // THE DECODERS' PLUGINS, by catalogue id (lane E38), before anything is compiled from the graph.
    followPatchPlugins();
    // START AND STOP TAKE EFFECT HERE, before the radios are reconciled: stopping closes every patch radio,
    // finalises every file and gives the receiver its radio back; either way the receiver's decoders follow (they
    // stand down while the patch runs - see refreshPluginRunner).
    patchApplyRunning();
    // The patch's own radios: taken, opened, closed and retuned to match the nodes, before anything is compiled.
    patchReconcile();
    // ONE COMPILE A PASS, so the marks, the lists and the inspector's words are the same answer.
    compilePatchPlan();
    // THE SETS GO TO THE READER THREADS, built here because building them is allocation (a filter per channel, a
    // resampler, a second of ring and, since 0.99.15, create() on every plugin decoder in it): rebuilt ONLY when
    // something the DSP reads has changed (radioSignature), so dragging a node does not restart every decoder.
    patchPublishSets();
    patchWasOpen_ = true;
    // What the runtime changed in the graph this pass (a device or centre named at the take-over, a rate an I/Q
    // recording said) is a version of its own, before the publish.
    syncPatchGraphVersion();
}

void Engine::patchPushSquelch() {
    for (const pc::Node& n : patchGraph_.nodes()) {
        if (n.kind != pc::NodeKind::Demod) { continue; }
        const pc::NodeId chan = demodChannel(patchGraph_, n.id);
        if (chan == pc::kNoNode) { continue; }
        const auto r = patchRadios_.find(pc::radioOf(patchGraph_, chan));
        if (r == patchRadios_.end()) { continue; }
        r->second->runner().setSquelchDb(chan, n.squelch ? n.squelchDb : pc::kSquelchOffDb);
    }
}

}  // namespace cascade::engine
