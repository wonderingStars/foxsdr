// engine_api_lists.cpp - the lists the engine API's read_list serves
// (engine/fox_engine_api.hpp, ApiListBlock), built by the engine on its
// pumping thread from its own members - the same members the Source panel,
// the bookmarks page and the Sinks combo are drawn from.
//
// ONLY WHEN SOMETHING CHANGED. The fingerprint is a hash of everything the
// block would carry, computed without allocating; the block itself (and the
// copy of the bookmark list, which can hold tens of thousands) is rebuilt
// only when the fingerprint moves - and the fingerprint is also what moves
// FoxReceiverState::listSeq, in the same publish.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>

#include "core/i18n.hpp"
#include "core/patch_draft.hpp"
#include "core/rtl_open_case.hpp"
#include "core/patch_levels.hpp"
#include "core/patch_plan.hpp"
#include "core/source_fallback.hpp"
#include "core/plugin_host.hpp"
#include "core/plugin_settings_ui.hpp"
#include "core/serial_port.hpp"
#include "core/device_scan_plan.hpp"
#include "engine/engine.hpp"
#include "core/companion_programs.hpp"   // companion applications shelf
#include "core/plugin_repo_helper.hpp"   // wire-c
#include "engine/fox_engine_api.hpp"
#include "core/receiver_tables.hpp"
#include "engine/server_host.hpp"
#include "engine/wire_a.hpp"   // wire-a
#include "core/soundcard_panel.hpp"
#include "net/web_policy.hpp"
#include "source/airspy_source.hpp"
#include "source/kiwisdr_source.hpp"
#include "source/rtlsdr_source.hpp"
#include "source/rx888_source.hpp"
#include "source/soundcard_source.hpp"

namespace cascade::engine {

namespace {

// FNV-1a, 64 bit: enough to tell one list block from the next.
struct Fingerprint {
    std::uint64_t h = 1469598103934665603ull;
    void bytes(const void* p, std::size_t n) {
        const auto* b = static_cast<const unsigned char*>(p);
        for (std::size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ull;
        }
    }
    void text(const std::string& s) {
        bytes(s.data(), s.size());
        const unsigned char end = 0xFF;  // so "ab","c" differs from "a","bc"
        bytes(&end, 1);
    }
    // A C string, hashed as text() hashes its std::string (no temporary).
    void cstr(const char* s) {
        bytes(s, std::strlen(s));
        const unsigned char end = 0xFF;
        bytes(&end, 1);
    }
    template <class T>
    void value(const T& v) {
        bytes(&v, sizeof(v));
    }
};

// Does a durable list of module file names (the grants the config holds) name `key`? An empty key never matches,
// the rule PluginUi::tuneAllowed and PluginStopSet follow.
bool listHolds(const std::vector<std::string>& list, const std::string& key) {
    return !key.empty() && std::find(list.begin(), list.end(), key) != list.end();
}

// A GAIN STAGE ITS OWN AGC IS DRIVING (API 0.3 8.3, FOXAPI_ITEM_AGC): an
// Airspy's LNA or MIXER with its automatic gain control on. The stage is named
// by the Airspy driver, so the rule is the panel's own (the "driven" test it
// drew greyed sliders by).
bool gainDrivenByAgc(const cascade::source::AirspySource* airspy, const std::string& stage) {
    if (airspy == nullptr) { return false; }
    return (stage == "LNA" && airspy->lnaAgc()) || (stage == "MIXER" && airspy->mixerAgc());
}

// The file name a catalogue entry's build for THIS machine installs under: the sanitised name, exactly what
// Engine::catalogEntryInstalled and installedPluginRecord compare against the host's records. "" with no build for
// this os and architecture, or a name the loader's own rule refuses (API 0.3 8.9, fact.store.<id>.file).
std::string catalogueFileName(const cascade::core::PluginCatalogEntry& e) {
    const cascade::core::PluginPlatform* p = e.thisPlatform();
    if (p == nullptr) { return std::string(); }
    std::string want;
    std::string err;
    if (!cascade::core::PluginRepo::sanitiseFileName(p->file, want, err)) { return std::string(); }
    return want;
}

const char* nodeKindWord(cascade::core::patch::NodeKind k) {
    using K = cascade::core::patch::NodeKind;
    switch (k) {
        case K::Radio: return "radio";
        case K::Channel: return "channel";
        case K::Demod: return "demod";
        case K::Decoder: return "decoder";
        case K::Display: return "display";
        case K::Sink: return "sink";
        case K::Map: return "map";
    }
    return "";
}

const char* idleWord(cascade::core::DecoderIdleReason r) {
    using R = cascade::core::DecoderIdleReason;
    switch (r) {
        case R::Running: return "";
        case R::RateMismatch: return "rate mismatch";
        case R::CreateFailed: return "create failed";
        case R::NoAudioTable: return "no audio table";
        case R::PollFailed: return "poll failed";
        case R::Starting: return "starting";
    }
    return "";
}

// The patch graph's own fingerprint, from its fields: no document text is
// written for it (graphCommandText allocates; this is once a pass).
std::uint64_t graphHash(const cascade::core::patch::Graph& g) {
    Fingerprint f;
    for (const cascade::core::patch::Node& n : g.nodes()) {
        f.value(n.id);
        f.value(n.kind);
        f.text(n.name);
        f.value(n.x);
        f.value(n.y);
        f.value(n.w);
        f.value(n.h);
        f.value(n.freqHz);
        f.value(n.mode);
        f.text(n.plugin);
        f.text(n.device);
        f.value(n.rateHz);
        f.value(n.squelch);
        f.value(n.squelchDb);
        f.value(n.on);
        f.value(n.centreChosen);
    }
    for (const cascade::core::patch::Wire& w : g.wires()) { f.value(w); }
    f.value(g.nextId());
    return f.h;
}

// WHERE A TAKE'S START IS (fact.recorder.start): 0 none out, 1 the file is being opened on its worker, 2 the start was withdrawn and the worker has not answered yet.
int recordStartState(const cascade::gui::RecordStart& s) { return !s.pending() ? 0 : (s.cancelled() ? 2 : 1); }

}  // namespace

void Engine::refreshApiPluginKeys() {
    Fingerprint f;
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        f.text(p.path);
        f.text(p.name);
    }
    if (f.h == apiPluginPathsHash_ && apiPluginKeys_.size() == pluginHost_.plugins().size()) { return; }
    apiPluginPathsHash_ = f.h;
    apiPluginKeys_.clear();
    apiPluginIds_.clear();
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        apiPluginKeys_.push_back(cascade::core::pluginKey(p));
        apiPluginIds_.push_back(cascade::core::pluginRunId(apiPluginKeys_.back()));
    }
}

// THE WORD FOR A RADIO'S STATE (fact.radio.<n>.state): lent while the patch page has its radio, opening while its device is being opened, faulted while its
// pipeline says it has failed, running while it runs, else stopped. (A radio that is not there has no word: its facts are absent.)
const char* Engine::radioStateWord(std::uint32_t radio) {
    if (!receiverLive(radio)) { return "stopped"; }
    // (Read under the slot's scope: the pass is the only caller, and the slot is there.)
    SlotScope scope(this, static_cast<std::size_t>(radio) - 1u);
    if (radio == 1u && patchMainKeep_.valid) { return "lent"; }
    if (rx().deviceOpenPending_) { return "opening"; }
    if (!rx().apiFaultText_.empty()) { return "faulted"; }
    return rx().pipeline_.running() ? "running" : "stopped";
}

// The open radio's name for a person: its model, else what the receiver is on instead of a radio.
std::string Engine::radioLabel() {
    if (scopedSlot() == 0u && patchMainKeep_.valid) { return patchMainKeep_.label; }
    if (rx().device_ != nullptr) { return rx().deviceModel_; }
    if (rx().sourceKind_ == "file") { return "I/Q file"; }
    return "Signal generator";
}

std::uint64_t Engine::apiListsFingerprint() {
    Fingerprint f;
    f.value(rx().modeIndex_);
    f.value(rx().vfoBandwidthHz_);
    f.value(companionStates_.generation());   // a refresh of the companion shelf's states that changed one (core/companion_state_cache.hpp)
    f.value(freqMgr_.version());
    f.value(freqMgr_.list().size());
    // THE WATERFALL'S MARKERS (FREQ_MARKERS, stub campaign B10): the list's own counter - bumped by every drop, remove, clear and note - and the sentence of a
    // damaged or unsaved file; both from members, nothing allocates.
    f.value(freqMarkers_.version());
    f.value(freqMarkers_.size());
    f.value(smeterVersion_);   // the S-meter calibration's tables and its measurement (engine_smeter.cpp)
    f.value(scheduleVersion_);   // the timed recordings: any change of the list, a state or a note (engine_schedule.cpp)
    f.value(macroVersion_);      // the macros: the file, a run, a note (engine_macros.cpp)
    f.value(radioLockVersion_);  // the frequency lock of every radio (FOXAPP_OP_RADIO_LOCK)
    f.value(retuneOfferVersion_);   // what GO BACK offers (engine_retune_offer.cpp)
    f.value(recordNameVersion_); // the recording file-name template (FOXAPP_OP_SET_RECORD_NAME)
    f.value(stereoSystemVersion_);  // the stereo system of every radio (FOXAPP_OP_SET_STEREO_SYSTEM)
    f.value(WireA::of(*this).version());   // wire-a: the tuning / recording / display wiring lane's facts
    f.value(wireBVersion_);         // wire-b: the results and settings of the measurement / source operations (engine_wire_b.cpp)
    f.value(wireBStamp());          // wire-b: what the GPU spectrum of each radio is doing (not its counters)
    f.value(poolVersion_);   // which radios a pool claim holds (engine_pool.cpp)
    f.value(ppmAutoVersion_);   // the pilot ppm measurements (engine_mpx.cpp)
    f.value(mpxVersion_);   // which radios record their multiplex (engine_mpx.cpp)
    // THE SLOW-RADIO BANNER (CF3): which banner each radio has, if any. It appears by the clock alone, so without this the facts would not be rebuilt for it.
    for (std::uint32_t n = 1; n <= kMaxReceivers; ++n) { f.value(slowSerialOf(n - 1u)); }
    for (std::uint32_t n = 1; n <= kMaxReceivers; ++n) {   // screen lane S1: each radio's passband (G1-35, G1-34) and AM detector (G1-19): the settings, whether the band-pass is in the chain, the loop's lock and its carrier to 10 Hz
        if (!receiverLive(n)) { continue; }
        const Receiver& pr = *receivers_[n - 1u];
        f.value(pr.passbandOn_);
        f.value(pr.passbandLowHz_);
        f.value(pr.passbandHighHz_);
        f.value(pr.passbandShiftHz_);
        f.value(pr.pipeline_.passbandActive());
        f.value(pr.amDetector_);
        f.value(pr.pipeline_.amDetectorLocked());
        f.value(static_cast<long long>(std::lround(pr.pipeline_.amDetectorOffsetHz() / 10.0)));
    }
    f.value(static_cast<long long>(sourcePicks_));
    f.value(hotplugVersion_);   // the hot-plug counts (engine_hotplug.cpp)
    f.value(handoffVersion_);   // the radio hand-off question (engine_handoff.cpp)
    f.value(wireCVersion());   // wire-c: the settings of wiring lane C (engine_wire_c.cpp)
    f.text(markerError_);
    // The DSP chain's input rate (API 0.3 8.5, fact.input.rateHz): the source's rate
    // unless the chain refused a change of it, and then the one the display is
    // measured against.
    f.value(rx().pipeline_.inputRateHz());
    f.text(rx().sourceKind_);
    f.text(rx().deviceArgs_);
    for (const auto& d : nativeDevices_) {
        f.text(d.driver);
        f.text(d.label);
        f.text(d.args);
    }
    for (const auto& d : soapyDevices_) {
        f.text(d.label);
        f.text(d.args);
    }
    const bool haveDevice = rx().device_ != nullptr;
    f.value(haveDevice);
    cascade::source::AirspySource* const airspy = asAirspyDevice();
    if (haveDevice) {
        for (double r : rx().deviceRatesHz_) { f.value(r); }
        f.value(rx().pipeline_.activeSource().sampleRateHz());
        for (std::size_t i = 0; i < rx().deviceGainRanges_.size(); ++i) {
            const auto& g = rx().deviceGainRanges_[i];
            f.text(g.name);
            f.value(g.minDb);
            f.value(g.maxDb);
            f.value(g.stepDb);
            f.value(g.unit);  // the GAINS entry's unit token (0.3)
            f.value(gainDrivenByAgc(airspy, g.name));  // FOXAPI_ITEM_AGC (0.3, 8.3)
            if (i < rx().deviceGainsDb_.size()) { f.value(rx().deviceGainsDb_[i]); }
        }
        for (const auto& a : rx().deviceAntennas_) { f.text(a); }
        f.text(rx().deviceAntenna_);
    }
    for (const auto& a : devices_) {
        f.text(a.name);
        f.value(a.index);
    }
    f.value(deviceIndex_);
    refreshApiPluginKeys();
    f.value(apiPluginPathsHash_);
    for (std::size_t i = 0; i < pluginHost_.plugins().size(); ++i) {
        const cascade::core::LoadedPlugin& p = pluginHost_.plugins()[i];
        f.value(p.loaded);
        f.value(pluginRunModeById(apiPluginIds_[i]) == cascade::core::PluginRun::Stopped);  // (by the cached id: nothing allocates)
        // How it runs (PLUGINS value[3]): the run state and whether it is asleep - from the cached ids, nothing allocates.
        f.value(static_cast<int>(pluginRunModeById(apiPluginIds_[i])));
        f.value(pluginRunModeById(apiPluginIds_[i]) == cascade::core::PluginRun::Auto && !pluginShouldRunById(p, apiPluginIds_[i]));
        // API 0.3 8.7: what PLUGINS and DECODERS say beyond that - the capability word, the settings grant and the
        // "mute audio while running" setting. The keys are the cached ones: nothing here allocates.
        f.value(p.capabilities);
        f.value(listHolds(pluginSettingsAllowed_, apiPluginKeys_[i]));
        f.value(pluginMutesFor(p, apiPluginKeys_[i]));
        // API 0.3 8.8, what the fitted-modules window draws a module from: the descriptor's strings and the
        // refusal (which only a rescan changes, and are hashed beside the scan count so a refused file replaced
        // by another refused file cannot keep a stale reason), and the module's newest WARN/ERROR - by level and
        // text, so the same warning said again every pass is no change. In place, from the cached keys.
        f.text(p.version);
        f.text(p.author);
        f.text(p.licence);
        f.text(p.error);
        const auto notice = pluginNotices_.find(apiPluginKeys_[i]);
        if (notice != pluginNotices_.end()) {
            f.value(notice->second.level);
            f.text(notice->second.text);
        } else {
            f.value(std::uint32_t{0});
        }
    }
    f.value(pluginScans_);  // the files' sizes, and everything else a rescan can change, as one value
    f.value(pluginPressureOfferOff_);   // the one setting of the "computer is short" offer (lane TB1)
    f.text(pressureFact_);              // the offer itself: the windows read it as fact.pluginPressure (a person's costs move it about once a second while shown)
    f.value(pluginFaultGen_);  // plugin containment (P1): the guard switched one off, or a person switched it on again
    f.text(pluginDir_);
    // Which modules have asked for a setting, whose command keys changed, and whether any module's idle sentence
    // moved: counters the plugin API and the runner keep, so none of the three builds a vector or copies a row.
    f.value(pluginApi_->settingsRequestersSeq());
    f.value(pluginApi_->commandsSeq());
    // ...and the settings store's generation: PLUGIN_SETTINGS' values are what a settings form shows, and they move when anybody writes one (the form,
    // the plugin's own settings_set, a config load) - stub campaign B9.
    f.value(pluginApi_->settingsGeneration());
    f.value(runnersStatusGeneration());
    for (const auto& kv : pluginRadio_) {   // which radio each plugin runs on (stage 6)
        f.text(kv.first);
        f.value(kv.second);
    }
    // The install records' verdict on each file (integrity: not the file that was installed).
    for (const cascade::core::InstalledPlugin& r : pluginInventory_.plugins) {
        f.text(r.file);
        f.text(r.id);
        f.text(r.source);  // (where the module came from: plugin.origin.<file>, stub campaign B3)
        f.value(r.digestMismatch);
        f.value(static_cast<std::uint64_t>(r.abiVersion));  // (fact.plugin.<file>.record, stub campaign B5: what the Fitted modules window draws of it)
        f.value(static_cast<std::int64_t>(r.installedAtUnix));
    }
    // ...the tune grants held for any module - PLUGINS' TUNE_ALLOWED is a plugin's key in this list, and
    // STALE_GRANTS lists the ones no loaded module holds - the last refused request to tune
    // (fact.plugin.lastDenied), and the plugin-mute cluster (MUTE_CAUSES, fact.mute.*): who is muting, by
    // which module file, and whether the mute is held after a tune-away.
    for (const std::string& g : pluginTuneAllowed_) { f.text(g); }
    f.text(lastDeniedNow());
    for (const std::string& n : mutedBy_) { f.text(n); }
    for (const std::string& k : mutedByKeys_) { f.text(k); }
    f.value(muteKeptRunning_);
    f.text(iqLossText_);   // (fact.plugin.starved, lane MU1)
    // ...and which holders have sound of their own (fact.mute.ownSound / fact.mute.dataOnly, lane MU2). Those two facts' lines are built from mutedBy_ and
    // mutedByKeys_ (both hashed above) plus this one flag per holder, so the flag is all the fingerprint needs and it allocates nothing; hashing the two built
    // texts cost twelve allocations every pass while plugins held the sound.
    for (std::size_t i = 0; i < mutedBy_.size(); ++i) { f.value(muteHolderHasOwnSound(i)); }
    // Which decoders are FED: the keys the pass's publish already took from
    // the runner in ONE acquisition of its lock (the lock its DSP thread
    // takes per block) - never asked again here.
    //
    // HASHED WHETHER OR NOT THE RECEIVER RUNS (API 0.3 8.8): PLUGINS' MATCHED is the runner's answer for any kind
    // of plugin and is read with the receiver stopped. The pass takes the snapshot while stopped as well
    // (fillPublishedState), so this adds no acquisition of the lock.
    f.value(rx().pipeline_.running());
    for (const std::string& k : feedingKeysForLists()) { f.text(k); }
    // --- API 0.3's, and the 0.2 lists step 1 left out ----------------------
    // The store.
    f.value(catalog_.size());
    for (const cascade::core::PluginCatalogEntry& e : catalog_) {
        f.text(e.id);
        f.text(e.version);
        f.value(e.legalNotice.size());
    }
    f.value(pluginBlocked_.size());
    for (const cascade::core::BlockedPlugin& b : pluginBlocked_) {
        f.text(b.installed.file);
        // API 0.3 8.9, fact.blocked.<file>.id and .message: the catalogue id, and the sentence as stored (which
        // the block recomposes in the language in force). A rescan changes both and is hashed itself; they are
        // hashed as well so a row that kept its file name cannot keep a stale id or sentence.
        f.text(b.installed.id);
        f.text(b.message);
    }
    f.value(catalogPending_);
    f.value(installPending_);
    // API 0.3 8.9, the store as its window draws it. EVERYTHING A CATALOGUE ENTRY CARRIES is one counter
    // (catalogSeq_, bumped wherever catalog_ is written; hashing the texts of two dozen entries of up to 3 KB
    // each, every pass, would cost more than the rest of this function), the index the store reads (a path or a
    // URL: nothing else says it changed), and the transfer: the busy NAME is hashed and not only the pending flag,
    // because an ADD ALL run goes from one download to the next inside ONE pump (pollPluginAsync clears
    // installPending_ and pumpAddAll sets it again before the pass publishes), so the flag is the same at both
    // publishes and only the name and the run's position tell them apart.
    f.value(catalogSeq_);
    f.text(pluginCatalogueUrl_);
    f.text(installBusyName_);
    // THE STORE'S OWN (stub campaign B3, engine_store.cpp): the kept copy and how fresh it is, the sites and what each said, the pictures (one
    // counter: the map is walked by nobody here), the clean-up's state and its old copies, whose transfer a card is busy with and whose outcome
    // the page shows. In place, from members: nothing allocates.
    f.value(catalogueFromCache_);
    f.value(catalogueRefreshFailed_);
    f.value(catalogueReadTime_);
    for (const std::string& url : pluginSites_) { f.text(url); }
    for (const SiteStatus& st : siteStatus_) {
        f.text(st.url);
        f.value(st.state);
        f.value(st.listed);
        f.value(st.hiddenSameId);
        f.value(st.hiddenOffHost);
        f.text(st.error);
    }
    f.text(siteError_);
    f.text(regionalState_);
    f.value(regionalAdded_);
    f.value(regionalDropped_);
    f.value(picturesSeq_);
    f.value(screenshotPending_);
    f.value(cleanupPending_);
    for (const cascade::core::SupersededPlugin& o : pluginOldCopies_) {
        f.text(o.file);
        f.text(o.keptFile);
        f.text(o.version);
        f.text(o.keptVersion);
    }
    f.text(pluginCleanupReport_);
    f.text(installBusyId_);
    f.text(installResultId_);
    f.value(addAllRun_.active);
    f.value(addAllRun_.next);
    f.value(addAllRun_.total);
    f.text(addAllRun_.currentName);
    f.value(addAllFailed_);  // the level of the addAllSummary line
    // The transmitter's address and whether it is open.
    f.text(transmitArgs_);
    f.text(rx().sourceKind_);
    f.text(rx().deviceArgs_);
    f.value(transmitter_.haveSink());
    f.value(txOpenPending_);   // fact.transmit.opening
    f.value(receiveOnly_);     // fact.receiveOnly (vehicle mode)
    // Plugin marks, the band plan, the presets people saved.
    f.value(pluginMarkersSeq_);
    f.value(pluginApi_ ? pluginApi_->openSeq() : 0u);   // wire-c: what plugins asked the user to open
    f.text(bandPlanSelection_);
    f.text(bandPlan_.name());
    f.value(bandPlan_.entries().size());
    f.value(bandModeFollow_);   // fact.bandPlan.followMode
    f.value(bandPlanChoices_.size());
    for (const cascade::core::UserPreset& u : userPresets_) {
        f.text(u.plugin);
        f.text(u.label);
        f.value(u.frequencyHz);
        f.value(u.demodMode);
        f.value(u.bandwidthHz);
    }
    // The radio's own switches, its bias tee, its converter.
    f.value(rx().deviceRfNotchPresent_);
    f.value(rx().deviceRfNotch_);
    f.value(rx().deviceDabNotchPresent_);
    f.value(rx().deviceDabNotch_);
    f.value(rx().deviceHdrPresent_);
    f.value(rx().deviceHdr_);
    f.value(rx().deviceAdcSwitchesPresent_);
    f.value(rx().deviceDither_);
    f.value(rx().deviceRandomiser_);
    f.value(rx().deviceDirectPresent_);
    f.value(rx().deviceDirectChoice_);
    f.value(rx().deviceIfBwPresent_);
    f.value(rx().deviceIfBw_);
    f.value(rx().deviceSoapyPresent_);
    for (const auto& kv : rx().deviceSoapyFacts_) { f.value(kv.first); f.value(kv.second); }
    f.value(rx().deviceOffsetTuningPresent_);
    f.value(rx().deviceOffsetTuning_);
    f.value(biasTeePanel_.present);
    f.value(biasTeePanel_.shown);
    for (const auto& c : converters_) {
        f.text(c.first);
        f.value(c.second.mode);
        f.value(c.second.loHz);
        f.value(c.second.inverted);
    }
    // --- the radio panels' facts (API 0.3 8.3, window port group 4) ----------------
    // The bias tee key: a radio that dies changes nothing else (its driver
    // refuses from then on), so the question the key asks is hashed itself; the
    // memory's size decides mayRemember (a full memory keeps no "on"); the test
    // stand-in and the name the dialog shows.
    f.value(biasTeeReachable());
    f.value(biasTeePanel_.remembered.size());
    f.value(biasStandIn_);
    if (rx().device_ != nullptr) { f.cstr(rx().device_->name()); }
    // The converter IN FORCE (what the pipeline applies, which a sound card's
    // format makes differ from the stored setting), what the alias note says,
    // and the sound card the converter key is made from: two cards leave
    // deviceArgs_ empty alike, and the second must still rebuild the lists.
    {
        const cascade::core::ConverterSetting live = rx().pipeline_.converter();
        f.value(live.mode);
        f.value(live.loHz);
        f.value(live.inverted);
    }
    for (const auto& a : converterKeyAlias_) {
        f.text(a.first);
        f.text(a.second);
    }
    for (const std::string& k : converterNotCarried_) { f.text(k); }
    f.text(soundCardLive_.device);
    f.text(soundCardLive_.hostApi);
    f.value(soundCardLive_.format);
    // The converter's name is a translated sentence, built with the block: a
    // language switch has to rebuild it. (The radio's own centre, which moves
    // with every retune, is NOT here: it is read live.)
    f.text(cascade::i18n::current());
    // The serial ports the last scan found.
    f.value(serialPortsScans_);
    // THE AIRBAND MONITOR AND THE SCANNER'S LIST MODE (stub campaign B6): whether it listens or waits, the preset, the block on the air, the
    // squelch and the hold, what it last said, and the list mode's switch. In place, from members: nothing allocates. (The channels' own
    // figures are AIRBAND_CHANNELS, a block of its own; the ticks are BOOKMARKS, hashed with the list's version above.)
    f.value(airbandListening_);
    f.value(airbandStartPending_);
    f.value(airbandSlot_);   // (0.99.121) the radio the monitor is on: its "Listening on radio N" line follows it
    f.value(receiverCount());   // ...and the number of radios decides whether that line is said at all
    f.text(airbandGroup_);
    f.text(airbandNote_);
    f.value(airbandSquelchDb_);
    f.value(airbandHoldS_);
    f.value(airbandBlock_);
    f.value(airbandBlocks_.size());
    f.value(airbandChans_.size());
    f.value(scanTicked_);
    // AUTOMATIC SQUELCH (stub campaign B12): the switch and the floor in whole decibels (a wobble of a tenth must not rebuild the block).
    f.value(rx().squelchAuto_);
    f.value(squelchFloorWhole());
    // A PLUGIN MAY KEY THE TRANSMITTER (stub campaign B13): the window (open, its length, the seconds left - the block is rebuilt once a second while one is open and not
    // otherwise), why it last closed, what the last ARM was refused for, who is on the air, DATA (flat), the grant list, and for each module that declares transmit audio the
    // bits its plate is drawn from. Members and the cached keys: nothing here allocates.
    f.value(txArming_.armed());
    f.value(txArming_.minutes());
    f.value(txArming_.armed() ? txArming_.secondsLeft(cascade::core::TxArming::Clock::now()) : 0);
    f.text(txArming_.lastReason());
    f.value(static_cast<int>(txArmRefusal_.load(std::memory_order_seq_cst)));
    f.value(transmitter_.pluginKeyed());
    f.text(txKeyedName_);
    f.value(txDataFlat_);
    f.value(assistantTxHz_);   // fact.tx.assistant.hz
    f.value(outsideTxHz_);     // fact.tx.outside.hz and .by
    f.text(outsideTxBy_);      // (the member itself: no temporary a pass)
    f.value(txDial_.held);     // fact.tx.dial.held and .moved
    f.value(txDial_.held ? txDial_.goodHz : 0.0);
    f.value(txDial_.held ? txDial_.movedHz : 0.0);
    f.value(transmitSplit_);
    for (const std::string& g : pluginTransmitAllowed_) { f.text(g); }
    for (std::size_t i = 0; i < pluginHost_.plugins().size() && i < apiPluginKeys_.size(); ++i) {
        const cascade::core::LoadedPlugin& tp = pluginHost_.plugins()[i];
        if (!tp.loaded || tp.txAudio == nullptr) { continue; }
        f.value(txPluginBitsOf(apiPluginKeys_[i]));
    }
    // THE DISK'S WORKERS (stub campaign B19): whether an I/Q file's open or a list's export is out (the Source section's Open key and the Export keys are
    // disabled and say so), and the last export's answer - `seq` moves on each, the rest is what the AIRBAND section words. Members: nothing allocates.
    f.value(iqOpenPending());
    f.value(bookmarkExportPending());
    f.value(exportLast_.seq);
    f.value(bookmarkImportPending());
    f.value(importLast_.seq);
    // The status lines.
    for (const std::string* t : {&rx().sourceError_, &gpsRefusal_, &catalogError_, &bandPlanError_, &rx().tuneMismatchNote_,
                                 &transmitError_, &soundCardMissing_, &sdrPlayApiDetail_, &sdrPlayAdvice_,
                                 &rx().recordNotice_, &rx().recordError_, &presetNote_, &pluginEnforceError_,
                                 &rx().restoreKeepLabel_, &rx().audioHealthNote_,  // (audioHealth: API 0.3 8.4)
                                 &bookmarkImportNote_, &bookmarkError_,  // (the Bookmarks section's: 8.6)
                                 &installReport_, &installError_,  // (the plugin install/remove outcome: 8.8)
                                 &catalogStatus_, &addAllSummary_}) {  // (the store window's two more: 8.9)
        f.text(*t);
    }
    // The patch page: its graph, what the plan said, its radios.
    f.value(graphHash(patchGraph_));
    f.value(patchGraphEpoch_);
    f.value(patchGraphVersion_);  // (API 0.3 8.12: whatever moved the graph moved the version, the hash apart)
    f.value(patchRunning_);
    for (const auto& pr : patchPlan_.problems) {
        f.value(pr.node);
        f.value(pr.problem);
    }
    // The plan the page draws (API 0.3 8.12: PATCH_PLAN and fact.patch.runnable): every figure a channel or a
    // decoder carries moves the block.
    f.value(patchPlan_.runnable);
    for (const auto& ch : patchPlan_.channels) {
        f.value(ch.node);
        f.value(ch.offsetHz);
        f.value(ch.decimation);
        f.value(ch.outRateHz);
        f.value(ch.radio);
    }
    for (const auto& d : patchPlan_.decoders) {
        f.value(d.node);
        f.value(d.plugin);
        f.value(d.source);
        f.value(d.inRateHz);
        f.value(d.rateHz);
        f.value(d.centreHz);
        f.value(d.radio);
    }
    for (cascade::core::patch::NodeId n : patchRefused_) { f.value(n); }
    // The parts bin: the content of each entry, not their number (a module replaced by another keeps the count).
    f.value(patchCatalogue_.size());
    for (const auto& d : patchCatalogue_) {
        f.text(d.key);
        f.text(d.name);
        f.value(d.feed);
        f.value(d.requiredRateHz);
        f.value(d.image);
        f.value(d.tracks);
    }
    for (const auto& r : patchRadios_) {
        f.value(r.first);
        f.value(r.second->rateHz());
        f.value(r.second->centreHz());  // (API 0.3 8.12: PATCH_RADIOS value[1])
        f.value(r.second->fault().empty());
    }
    for (const auto& e : patchRadioError_) {
        f.value(e.first);
        f.text(e.second);
    }
    // The device ledger's refusals (fact.patch.refusal.<node>), and the radios (fact.radio.*, multi-radio stage 3): how many there are and each one's state.
    for (const auto& e : patchLedgerRefusal_) {
        f.value(e.first);
        f.text(e.second);
    }
    f.value(receiverMask_.load(std::memory_order_acquire));
    // THE FOUR PER-RADIO LISTS of every added radio (multi-radio stage 6; read_radio_list): the rates, the gains with what they are at now, the antennas and which is in force.
    for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
        Receiver* r = receivers_[slot].get();
        if (r == nullptr) { continue; }
        f.value(slot);
        f.value(r->device_ != nullptr);
        f.value(r->pipeline_.activeSource().sampleRateHz());
        for (double hz : r->deviceRatesHz_) { f.value(hz); }
        for (const std::string& l : r->deviceRateLabels_) { f.text(l); }
        for (std::size_t i = 0; i < r->deviceGainRanges_.size(); ++i) {
            f.text(r->deviceGainRanges_[i].name);
            f.value(r->deviceGainRanges_[i].minDb);
            f.value(r->deviceGainRanges_[i].maxDb);
            f.value(r->deviceGainRanges_[i].stepDb);
            f.value(i < r->deviceGainsDb_.size() ? static_cast<double>(r->deviceGainsDb_[i]) : 0.0);
        }
        for (const std::string& a : r->deviceAntennas_) { f.text(a); }
        f.text(r->deviceAntenna_);
    }
    f.value(soloRadio_);
    f.value(scanner_.active());          // where the one scanner is, and which radio the transmitter follows (fact.scanner.radio, fact.transmit.radio: stage 6)
    f.value(scannerSlot_);
    f.value(transmitRadioSlot());
    for (std::uint32_t n = 1; n <= kMaxReceivers; ++n) {
        if (!receiverLive(n)) { continue; }
        f.text(radioStateWord(n));
        // (stage 4) what the other radio facts say: the route and the device the radio holds move the block too.
        f.value(receivers_[n - 1u]->audioRoute_);
        f.value(receivers_[n - 1u]->pipeline_.oirtActive());   // (fact.radio.<n>.stereo.decoder follows the pipeline's own state, which no command moves)
        f.text(receivers_[n - 1u]->claimedKey_);
        f.text(receivers_[n - 1u]->refusal_);
        f.text(receivers_[n - 1u]->sourceError_);        // (lane RF2: fact.radio.<n>.sourceError and .tuneNote)
        f.text(receivers_[n - 1u]->tuneMismatchNote_);
        f.value(receivers_[n - 1u]->openSeq_);   // (lane HL1) how the last open ended, and whether its samples have begun
        f.value(receivers_[n - 1u]->pipeline_.sourceSamplesRead() > receivers_[n - 1u]->openedSamples_);
        // (a KiwiSDR radio's own facts: its state and mode words, and its level in 3 dB steps so a moving signal does not rebuild the block every pass)
        if (const auto* kiwi = dynamic_cast<const cascade::source::KiwiSdrSource*>(receivers_[n - 1u]->device_)) {
            f.text(kiwi->stateWord());
            f.text(kiwi->serverMode());
            f.value(kiwi->haveSmeter() ? static_cast<int>(std::floor(kiwi->rssiDbm() / 3.0)) : 0);
        }
        {
            // (stage 7) the device's tunable range: asked while it is unknown, forgotten with the device
            Receiver& rr = *receivers_[n - 1u];
            if (rr.device_ == nullptr) {
                rr.rangeKnown_ = false;
            } else if (!rr.rangeKnown_) {
                double lo = 0.0, hi = -1.0;
                if (rr.device_->frequencyRangeHz(lo, hi) && lo <= hi) {
                    rr.rangeKnown_ = true;
                    rr.rangeLoHz_ = lo;
                    rr.rangeHiHz_ = hi;
                }
            }
            f.value(rr.rangeKnown_);
            f.value(rr.rangeLoHz_);
            f.value(rr.rangeHiHz_);
        }
    }
    // The I/Q recordings the Radio's device list offers (API 0.3 8.12: PATCH_DEVICES, with each one's rate): by what each
    // names, not their number - a relisting that finds other files must rebuild the list.
    f.value(patchRecordings_.size());
    for (const auto& r : patchRecordings_) {
        f.text(r.key);
        f.text(r.fileName);
        f.value(r.rateHz);
    }
    // The receiver's radio as the patch names it (fact.patch.receiverRadio): the lent one - and the open one, which
    // sourceKind_, deviceArgs_ and device_ above already hash - and the labels the lent radio is offered by. Whether
    // the radio has ever been tuned (fact.patch.receiverCentre exists) is hashed, its VALUE is not: a retune would
    // rebuild the block, as the comment on the converter's centre says.
    f.value(patchMainKeep_.valid);
    f.text(patchMainKeep_.kind);
    f.text(patchMainKeep_.args);
    f.text(patchMainKeep_.label);
    f.value(carriedAirCentre().has_value());
    // The recorders: whether each is taking, and to which file (the bytes
    // are read live, never fingerprinted).
    f.value(rx().iqRecorder_.recording());
    f.value(rx().audioRecorder_.recording());
    // ...and whether a take's file is still being opened or its start has been withdrawn (fact.recorder.start, stub campaign B18): raw words, no string built.
    f.value(recordStartState(rx().iqStart_));
    f.value(recordStartState(rx().audioStart_));
    f.value(rx().iqRecordStartS_);
    f.value(rx().audioRecordStartS_);
    f.text(recordDir_);
    // The usage switch, the install id it minted, and the session counters (API 0.3 8.13: fact.telemetry.* and fact.diag.*).
    f.value(telemetryEnabled_);
    f.text(telemetryInstallId_);
    f.value(telemetryLaunches_);
    f.value(telemetryCrashes_);
    // The servers (API 0.3 8.16): the host's one version moves with the configuration, a listener's report and the password's hash
    // starting and finishing - and with nothing a connection does (the counters are read live).
    f.value(servers_.version());
    // An Airspy's own choices.
    if (airspy != nullptr) {
        f.value(airspy->gainMode());
        f.value(airspy->decimation());
        f.value(airspy->hardwareSampleRateHz());
    }
    // --- API 0.3 8.10, the Source section and the sound card as their pages draw them ----------------------------
    // Every input of the facts, lists and flags below that the rows above do not already hash. In place: nothing here
    // allocates (the sound card list and the unbound dongles are small, and are hashed by what they carry).
    //  - the combo's own row, and what the section says about the radio being kept / being opened
    f.value(sourceSel_);
    for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {   // each further radio's own row (fact.radio.<n>.source.row; drive fixes 2, item 3): a pick for radio 3 must move the fingerprint or the fact stays as it was
        if (receivers_[slot] && !receivers_[slot]->removing_) { f.value(receivers_[slot]->sourceSel_wide_); }
    }
    // each radio's "samples are being dropped" episode (fact.radio.<n>.dropNote, 0.99.114): active, its number, its advice and whether it is the signal generator
    for (std::size_t slot = 0; slot < kMaxReceivers; ++slot) {
        if (receivers_[slot] && !receivers_[slot]->removing_) {
            const cascade::core::dropwarn::State& w = receivers_[slot]->dropWarn_;
            f.value(w.active() ? w.episode() : std::uint64_t{0});
            f.value(static_cast<int>(w.advice()));
            f.value(w.signalGenerator());
        }
    }
    f.text(rx().restoreKeep_.kind);
    f.value(rx().deviceOpenPending_);
    f.text(rx().deviceBusyLabel_);
    f.text(rx().deviceModel_);
    //  - the scan's state, and the inputs of the gate (soapyScanGated) and of the plan behind scanSkip that nothing
    //    above hashes: the process-wide count of open SoapySDR radios (an abandoned one keeps the scan gated for the
    //    rest of the session with no radio installed) and the patch radios still opening. The gate's ANSWER is not
    //    hashed: it is a function of these and of members hashed above.
    f.value(soapyScanPending_);
    f.value(soapyScanned_);
    f.value(soapyScanPartial_);
    f.value(cascade::source::SoapySource::openDeviceCount());
    for (const auto& p : patchRadioPending_) { f.value(p.first); }
    f.value(lookForNetworkUsrps_);
    for (const std::string& d : soapyAbsentDrivers_) { f.text(d); }
    //  - what the last scan said about UHD's firmware images (0.99.90 merge: fact.source.uhdNoImages / fact.source.usrpOnUsb)
    f.value(soapyUhdNoImages_);
    f.value(soapyUsrpOnUsb_);
    f.value(sdrPlayRowsFound_);
    //  - the Pluto's address, the dongles that cannot be opened, what the last scans said about drivers and the
    //    runtime (the evidence as one counter: its rows are paths)
    f.cstr(plutoUri_);
    f.cstr(rtlTcpAddr_);
    //  - the audio buffer setting and what automatic last did (0.99.73 / 0.99.83: fact.audio.*)
    f.value(audioBufferMs_);
    f.value(audioLeadNowMs());
    //  - the crystal correction's facts (0.99.56: fact.ppm.*), hashed from the members they are built from: this runs on
    //    every pass and allocates nothing (test_engine_publish_alloc), so the fact strings are not built here.
    f.value(ppmCorrectionOn_);
    f.value(ppmRadioApplied_);
    f.text(ppmError_);
    f.text(rx().sourceKind_);
    f.text(rx().deviceArgs_);
    f.text(rx().deviceModel_);
    for (const auto& kv : ppmValues_) {
        f.text(kv.first);
        f.value(kv.second);
    }
    //  - what automatic last did to the audio buffer (the parts of fact.audio.leadNote)
    f.value(static_cast<int>(rx().audioLeadNote_));
    f.value(rx().audioLeadNoteMs_);
    f.value(rx().audioLeadNoteCount_);
    for (const cascade::usb::UsbDeviceInfo& u : nativeUnbound_) {
        f.value(u.vid);
        f.value(u.pid);
        f.text(u.description);
    }
    f.value(vmwareHold_.devices);   // lane VM1: the sentence is built from this and restoreKeepLabel_ (hashed above), when the block is
    for (const std::string& d : faultedDrivers_) { f.text(d); }
    for (const std::string& d : faultedNoRetry_) { f.text(d); }
    for (const std::string& d : timedOutDrivers_) { f.text(d); }
    f.value(scanEvidenceSeq_);
    //  - the radio's fault sentence WHOLE (STATUS_LINES deviceFault) and the rates' captions
    f.text(rx().apiFaultText_);
    if (haveDevice) {
        for (const std::string& l : rx().deviceRateLabels_) { f.text(l); }
    }
    //  - the sound card: where the listing stands, the form, and the inputs it listed
    f.value(soundCardListed_);
    f.value(soundCardScanPending_);
    f.value(soundCardOpenPending_);
    f.text(soundCard_.device);
    f.text(soundCard_.hostApi);
    f.value(soundCard_.format);
    f.value(soundCard_.channel);
    f.value(soundCard_.swapIq);
    f.value(soundCard_.iqCentreHz);
    f.value(soundCard_.cardRateHz);
    f.value(soundCard_.pickedFromList);
    for (const cascade::source::SoundCardDevice& d : soundCardDevices_) {
        f.text(d.name);
        f.text(d.hostApi);
        f.value(d.defaultRateHz);
        for (const cascade::source::SoundCardRate& r : d.rates) {
            f.value(r.hz);
            f.value(r.exclusive);
        }
    }
    return f.h;
}

std::shared_ptr<const ApiListBlock> Engine::buildApiLists(std::uint64_t fingerprint) {
    auto b = std::make_shared<ApiListBlock>();
    b->fingerprint = fingerprint;
    b->mode = cascade::gui::abiDemodForModeIndex(rx().modeIndex_);
    b->bandwidthHz = rx().vfoBandwidthHz_;
    // The bookmarks: shared with the previous block unless they changed.
    if (apiLists_ != nullptr && apiListsBookmarkVersion_ == freqMgr_.version() && apiLists_->bookmarks) {
        b->bookmarks = apiLists_->bookmarks;
    } else {
        b->bookmarks = std::make_shared<const std::vector<cascade::core::Bookmark>>(freqMgr_.list());
        apiListsBookmarkVersion_ = freqMgr_.version();
    }
    // The Source list, in the desktop combo's order: the generator, the
    // native rows, the SoapySDR rows (the ids SELECT_SOURCE takes -
    // Engine::selectSourceById matches them against these same lists).
    // API 0.3 8.10: the combo's two fixed rows are entries too (an entry's index is its row in the combo), and every id
    // is the one spelling sourceIdForRow gives the combo.
    b->devices.push_back({"Signal generator", sourceIdForRow(0), rx().sourceKind_ == "siggen"});
    b->devices.push_back({"IQ file", sourceIdForRow(1), rx().sourceKind_ == "file"});
    b->devices.push_back({"Sound card", sourceIdForRow(kSoundCardRow), rx().sourceKind_ == "soundcard"});
    for (std::size_t i = 0; i < nativeDevices_.size(); ++i) {
        const auto& d = nativeDevices_[i];
        b->devices.push_back({d.label, sourceIdForRow(kNativeRowBase + static_cast<int>(i)),
                              rx().sourceKind_ == d.driver && rx().deviceArgs_ == d.args});
    }
    for (std::size_t i = 0; i < soapyDevices_.size(); ++i) {
        const auto& d = soapyDevices_[i];
        b->devices.push_back({d.label, sourceIdForRow(soapyRowBase() + static_cast<int>(i)),
                              rx().sourceKind_ == "soapy" && rx().deviceArgs_ == d.args});
    }
    if (rx().device_ != nullptr) {
        b->rates = rx().deviceRatesHz_;
        for (std::size_t i = 0; i < rx().deviceRatesHz_.size(); ++i) {
            b->rateLabels.push_back(i < rx().deviceRateLabels_.size() ? rx().deviceRateLabels_[i] : cascade::gui::rateLabel(rx().deviceRatesHz_[i]));
        }
        b->rateHz = rx().pipeline_.activeSource().sampleRateHz();
        const cascade::source::AirspySource* const airspy = asAirspyDevice();
        for (std::size_t i = 0; i < rx().deviceGainRanges_.size(); ++i) {
            const auto& g = rx().deviceGainRanges_[i];
            b->gains.push_back({g.name, g.minDb, g.maxDb, g.stepDb,
                                i < rx().deviceGainsDb_.size() ? static_cast<double>(rx().deviceGainsDb_[i]) : 0.0,
                                cascade::gui::gainUnitWire(g.unit), gainDrivenByAgc(airspy, g.name)});
        }
        b->antennas = rx().deviceAntennas_;
        b->antenna = rx().deviceAntenna_;
    }
    for (int i = 0; i < static_cast<int>(devices_.size()); ++i) {
        const auto& a = devices_[static_cast<std::size_t>(i)];
        b->audioDevices.push_back({a.name, a.index, i == deviceIndex_});
    }
    // API 0.3 8.8: who has asked to change a setting (one vector for the whole block, asked once).
    const std::vector<std::string> settingsAskers = pluginApi_->settingsRequesters();
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        ApiListBlock::Plugin w;
        w.name = p.name;
        const std::size_t slash = p.path.find_last_of("/\\");
        w.fileName = slash == std::string::npos ? p.path : p.path.substr(slash + 1);
        w.key = cascade::core::pluginKey(p);
        w.loaded = p.loaded;
        w.decoder = p.decoder != nullptr || p.iqDecoder != nullptr || p.imageDecoder != nullptr;
        w.running = w.decoder && p.loaded && !pluginIsStopped(w.key);
        w.status = p.loaded ? std::string() : p.error;
        // API 0.3 8.7.
        w.capabilities = p.capabilities;
        w.stopped = p.loaded && pluginIsStopped(w.key);
        // PLUGINS value[3] (stub campaign B2): bits 0-1 the run state (0 auto, 1 always, 2 stopped), bit 2 (4) asleep - AUTO and nothing
        // is using it, so it has no instance. A refused file has neither.
        if (p.loaded) {
            w.runWord = static_cast<std::uint32_t>(pluginRunMode(w.key)) |
                        ((pluginIsIdle(w.key)) ? 4u : 0u) |
                        // bit 3 (8): the guard switched it off this session (plugin containment P1); the window offers RE-ENABLE
                        (pluginIsQuarantinedId(cascade::core::pluginRunId(w.key)) ? 8u : 0u);
        }
        w.tuneAllowed = listHolds(pluginTuneAllowed_, w.key);
        w.settingsAllowed = listHolds(pluginSettingsAllowed_, w.key);
        w.mutes = w.decoder && pluginMutesFor(p, w.key);
        // API 0.3 8.8. The size is the one the SCAN measured (LoadedPlugin::fileBytes, kept for exactly this since 0.99.61); 0 is "not measured". It was a stat
        // here, one for every module on every rebuild, on the control thread (lane E28): a rebuild must not wait on a disk, a scanner or a synchronised folder.
        // MATCHED is the runner's own isFeeding answer for every kind of plugin, taken from the snapshot the pass already holds (the receiver running or not).
        w.sizeBytes = p.fileBytes;
        if (const auto n = pluginNotices_.find(w.key); n != pluginNotices_.end()) { w.noticeLevel = n->second.level; }
        w.matched = !w.key.empty() &&
                    std::find(feedingKeysForLists().begin(), feedingKeysForLists().end(), w.key) != feedingKeysForLists().end();
        w.radio = radioOfPlugin(w.key);
        w.askedSettings = !w.key.empty() && std::find(settingsAskers.begin(), settingsAskers.end(), w.key) != settingsAskers.end();
        w.digestMismatch = !cascade::core::PluginRepo::changedSinceInstallNote(pluginInventory_.plugins, w.key).empty();
        b->plugins.push_back(std::move(w));
    }
    buildApiLists03(*b);
    buildRadioLists(*b);
    return b;
}

// THE FOUR LISTS THAT DESCRIBE ONE RADIO, for radios 2 to 8 (multi-radio stage 6): what buildApiLists copies out of rx() for the first radio, taken from each added radio under its own
// scope, and the DECODERS of every radio (every decoder plugin, running ON THAT RADIO or not).
void Engine::buildRadioLists(ApiListBlock& b) {
    const std::vector<cascade::core::DecoderStatus> status = publishDecoderStatus();
    for (std::size_t slot = 1; slot < kMaxReceivers && slot < ApiListBlock::kRadios; ++slot) {
        if (!receivers_[slot] || receivers_[slot]->removing_) { continue; }
        RadioWork w(*this, slot);
        ApiListBlock::RadioLists& rl = b.radios[slot];
        rl.present = true;
        if (rx().device_ != nullptr) {
            rl.rates = rx().deviceRatesHz_;
            for (std::size_t i = 0; i < rx().deviceRatesHz_.size(); ++i) {
                rl.rateLabels.push_back(i < rx().deviceRateLabels_.size() ? rx().deviceRateLabels_[i] : cascade::gui::rateLabel(rx().deviceRatesHz_[i]));
            }
            rl.rateHz = rx().pipeline_.activeSource().sampleRateHz();
            const cascade::source::AirspySource* const airspy = asAirspyDevice();
            for (std::size_t i = 0; i < rx().deviceGainRanges_.size(); ++i) {
                const auto& g = rx().deviceGainRanges_[i];
                rl.gains.push_back({g.name, g.minDb, g.maxDb, g.stepDb, i < rx().deviceGainsDb_.size() ? static_cast<double>(rx().deviceGainsDb_[i]) : 0.0,
                                    cascade::gui::gainUnitWire(g.unit), gainDrivenByAgc(airspy, g.name)});
            }
            rl.antennas = rx().deviceAntennas_;
            rl.antenna = rx().deviceAntenna_;
        }
        const bool radioRunning = rx().pipeline_.running();
        for (const ApiListBlock::Plugin& p : b.plugins) {
            if (!p.decoder) { continue; }
            ApiListBlock::Decoder d;
            d.name = p.name;
            d.key = p.key;
            d.radio = p.radio;
            d.running = p.running && p.radio == slot + 1u;
            d.mutes = p.mutes;
            d.fed = d.running && radioRunning &&
                    std::find(feedingKeysForLists().begin(), feedingKeysForLists().end(), p.key) != feedingKeysForLists().end();
            for (const cascade::core::DecoderStatus& st : status) {
                if (st.key == p.key && st.reason != cascade::core::DecoderIdleReason::Running) {
                    d.status = st.detail.empty() ? idleWord(st.reason) : st.detail;
                    d.idleKind = static_cast<std::uint32_t>(st.reason);
                    d.wantRateHz = st.reason == cascade::core::DecoderIdleReason::RateMismatch ? st.wantRateHz : 0.0;
                }
            }
            if (!p.loaded) { d.status = p.status; }
            rl.decoders.push_back(std::move(d));
        }
    }
}

// API 0.3's collections, and the 0.2 lists step 1 left out
// (docs/api-0.3-additions.md). The pumping thread, only when the fingerprint
// moved.
void Engine::buildApiLists03(ApiListBlock& b) {
    auto fact = [&b](const std::string& key, std::string value, bool localOnly = false) {
        b.facts[key] = ApiListBlock::Fact{std::move(value), localOnly};
    };
    // The runner's rows, copied once for the block: DECODERS' idle word and the fitted modules' idle sentence.
    const std::vector<cascade::core::DecoderStatus> status = publishDecoderStatus();
    // DECODERS: every decoder plugin, running or not, and why not.
    {
        for (const ApiListBlock::Plugin& p : b.plugins) {
            if (!p.decoder) { continue; }
            ApiListBlock::Decoder d;
            d.name = p.name;
            d.key = p.key;
            d.radio = p.radio;
            d.running = p.running && p.radio == 1u;   // (ON THE FIRST RADIO: the list is radio 1's; the other radios' are read_radio_list's)
            d.mutes = p.mutes;
            {
                // FED = its own radio's receiver is running and some runner is feeding it (stage 6; with one radio this is the line it always was).
                const std::size_t slot = static_cast<std::size_t>(p.radio) - 1u;
                const bool radioRunning = slot < kMaxReceivers && receivers_[slot] && receivers_[slot]->pipeline_.running();
                d.fed = p.radio == 1u && radioRunning && std::find(feedingKeysForLists().begin(), feedingKeysForLists().end(), p.key) != feedingKeysForLists().end();
            }
            for (const cascade::core::DecoderStatus& st : status) {
                if (st.key == p.key && st.reason != cascade::core::DecoderIdleReason::Running) {
                    d.status = st.detail.empty() ? idleWord(st.reason) : st.detail;
                    d.idleKind = static_cast<std::uint32_t>(st.reason);   // lane E36: the number and the wanted rate ride DECODERS value[2] / value[1]
                    d.wantRateHz = st.reason == cascade::core::DecoderIdleReason::RateMismatch ? st.wantRateHz : 0.0;
                }
            }
            if (!p.loaded) { d.status = p.status; }
            b.decoders.push_back(std::move(d));
        }
    }
    // THE FITTED MODULES (API 0.3 8.8): the plugins folder, and for every record the host holds the whole texts a
    // list item would cut (the file's path, the descriptor's strings, the refusal, the runner's idle sentence,
    // the module's newest notice, the integrity note) - each present for every record, "" when there is none, so
    // "known and empty" is told from NOT_FOUND - and the command keys of the loaded ones. The facts are keyed by
    // the module file name (PLUGINS' detail): the table's reader takes the leaf from the right.
    fact("plugin.dir", pluginDir_, true);
    fact("plugin.markerLimit", std::to_string(CASCADE_MAX_MARKERS_PER_PLUGIN));   // the marks one plugin may have set at once (plugin_abi.h; 256 from 0.99.109, it was 64)
    // "Retuned for X, go back" (FOXAPP_OP_RETUNE_UNDO): what is offered, "" when nothing is, and the radio it is.
    fact("retune.what", retuneOffer_.have ? retuneOffer_.what : std::string());
    fact("retune.radio", retuneOffer_.have ? std::to_string(retuneOffer_.slot + 1u) : std::string());
    // THE START NOTICES (plugin containment P1): one line a plugin the crash-loop breaker acted on at this start, "<run id>\t<version>\t<strikes>\t
    // <permanent 1/0>\t<phase word>" - what the window says once ("X faulted last session - started without it"). Empty when it acted on none.
    // And whether this is safe mode (every plugin refused). Names a plugin by its run id, which is its file name less its version: local only.
    {
        std::string lines;
        for (const cascade::core::StartNotice& n : containment_.notices()) {
            lines += n.id + '\t' + n.version + '\t' + std::to_string(n.strikes) + '\t' + (n.permanent ? "1" : "0") + '\t' + n.phase + '\n';
        }
        fact("plugins.fault.notices", std::move(lines), true);
        fact("plugins.safe", containment_.safeMode() ? "1" : "0");
    }
    {
        const auto& records = pluginHost_.plugins();
        for (std::size_t i = 0; i < b.plugins.size() && i < records.size(); ++i) {
            const ApiListBlock::Plugin& w = b.plugins[i];
            if (w.key.empty()) { continue; }
            const cascade::core::LoadedPlugin& p = records[i];
            const std::string k = "plugin." + w.key + ".";
            fact(k + "path", p.path, true);
            fact(k + "radio", std::to_string(w.radio));   // the radio the plugin runs on (stage 6; PLUGIN_RADIO sets it)
            fact(k + "version", p.version);
            fact(k + "author", p.author);
            fact(k + "licence", p.licence);
            fact(k + "error", p.error);
            // PLUGIN CONTAINMENT (P1): the verdict word of a refusal made from the file or the records (empty otherwise), and - for a plugin the
            // containment holds off, at this start or by the guard this session - the sentence that says so. The window offers RE-ENABLE against a
            // row whose `fault` is not empty (and is not safe mode, which has no per-plugin key).
            fact(k + "verdict", p.verdict);
            {
                std::string fault;
                if (p.verdict == "faulted-last-session" || p.verdict == "switched-off") {
                    fault = p.error;
                } else if (p.loaded && pluginIsQuarantinedId(cascade::core::pluginRunId(w.key))) {
                    fault = pluginFaultSentence(w.key);
                }
                fact(k + "fault", std::move(fault));
            }
            // The runner's own sentence for the FIRST row of this module that is not Running, quoted whole.
            std::string idle;
            for (const cascade::core::DecoderStatus& st : status) {
                if (st.key == w.key && st.reason != cascade::core::DecoderIdleReason::Running) {
                    idle = st.detail;
                    break;
                }
            }
            fact(k + "idle", std::move(idle));
            const auto notice = pluginNotices_.find(w.key);
            fact(k + "notice", notice != pluginNotices_.end() ? notice->second.text : std::string());
            fact(k + "integrity",
                 cascade::core::PluginRepo::changedSinceInstallNote(pluginInventory_.plugins, w.key));
            if (w.loaded) {
                for (const cascade::core::HostCommand& hc : pluginApi_->commands(w.key)) {
                    b.pluginCommands.push_back({hc.id, hc.label, w.key, hc.rowOnly});
                }
            }
        }
    }
    // THE SETTINGS FORMS the loaded modules declare (API 0.3 9.7, stub campaign B9): PLUGIN_SETTINGS' fields, from each module's STATIC table (memory, not
    // a call into its code - the rule the presets keep), and what each shows now - the stored text, else the plugin's default - whole, as facts: the item
    // carries none of it. Index-aligned with `plugins` like the facts above. LOCAL only: a callsign, a path on this machine.
    {
        const auto& records = pluginHost_.plugins();
        for (std::size_t i = 0; i < b.plugins.size() && i < records.size(); ++i) {
            const ApiListBlock::Plugin& w = b.plugins[i];
            const cascade::core::LoadedPlugin& p = records[i];
            if (w.key.empty() || !w.loaded || p.settingsUi == nullptr) { continue; }
            for (const cascade::core::SettingField& sf : cascade::core::settingFieldsFrom(p.settingsUi, p.settingChoices)) {
                ApiListBlock::PluginSetting s;
                s.file = w.key;
                s.key = sf.key;
                s.label = sf.label;
                s.placeholder = sf.placeholder;
                s.value = cascade::core::settingFieldValue(*pluginApi_, p.name, sf);
                s.kind = sf.kind;
                s.maxLength = static_cast<std::uint32_t>(sf.maxLength);
                const std::string k = "plugin.setting." + std::to_string(b.pluginSettings.size() + 1u);
                fact(k, s.value, true);
                fact(k + ".spec", s.key + '\x1F' + s.placeholder, true);
                if (!sf.choices.empty()) {   // wire-c: the named options, "value US label" pairs joined by RS (0x1E); absent for a plain box
                    std::string opts;
                    for (const cascade::core::SettingField::Choice& ch : sf.choices) {
                        if (!opts.empty()) { opts += '\x1E'; }
                        opts += ch.value + '\x1F' + ch.label;
                    }
                    fact(k + ".choices", opts, true);
                }
                b.pluginSettings.push_back(std::move(s));
            }
        }
    }
    // THE WATERFALL'S MARKERS (API 0.3 9.8, stub campaign B10): the list as it is now, in the order they were dropped, copied for the block (at most 200 rows,
    // and the block is rebuilt only when the counter in the fingerprint moved). The notes are the local operator's own words and as long as they typed, so each is
    // a fact of its own, whole (the item's name is cut); the counter and the file's error sentence are facts too - and LOCAL only, like the list.
    {
        b.freqMarkers.reserve(freqMarkers_.size());
        for (const cascade::core::FreqMarker& m : freqMarkers_.list()) {
            b.freqMarkers.push_back(ApiListBlock::FreqMarkerRow{m.number, m.freqHz, m.notedUnix, m.note});
            fact("markers.note." + std::to_string(m.number), m.note, true);
        }
        fact("markers.version", std::to_string(freqMarkers_.version()), true);
        fact("markers.error", markerError_, true);
    }
    // THE STORE: the catalogue, what is refused, what would update - and the
    // long texts an entry carries, as facts.
    // The update plans, once for the whole block (planUpdates walks the catalogue against the install records):
    // STORE_UPDATES, and each entry's updateReason below.
    const std::vector<cascade::core::PluginUpdate> updates = plannedPluginUpdates();
    // BY KEY, ONCE (lane E28): each entry used to search the whole plan, building every plan's key again to compare it. The first plan of a key wins, as it did.
    std::unordered_map<std::string, const std::string*> updateReasons;
    updateReasons.reserve(updates.size());
    for (const cascade::core::PluginUpdate& u : updates) { updateReasons.emplace(cascade::core::PluginRepo::catalogueKey(u.source, u.id), &u.reason); }
    // WHAT THE INSTALL CHECKS READ OF THE FITTED MODULES, once for the block (engine.hpp, InstallView), and what they answered, kept for the web status.
    const InstallView installed = installView();
    catalogInstalledListed_.assign(catalog_.size(), 0u);
    catalogBlockedListed_.assign(catalog_.size(), std::string());
    const std::vector<std::size_t> wireCOrder = wireCStoreOrder();   // wire-c: the list's order (key store.sort; the catalogue's own by default)
    for (const std::size_t wireCAt : wireCOrder) {   // wire-c (was: for (e : catalog_))
        const cascade::core::PluginCatalogEntry& e = catalog_[wireCAt];
        const cascade::core::PluginPlatform* const here = e.thisPlatform();
        // BY CATALOGUE KEY (0.99.74): the id for an official plugin - every name and key that existed before sites is unchanged - and
        // "<id>@<site label>" for a plugin from a site the user added.
        const std::string key = cascade::core::PluginRepo::catalogueKey(e.source, e.id);
        ApiListBlock::StoreEntry se;
        se.id = key;
        se.name = e.name;
        se.installed = catalogEntryInstalled(e, installed);
        catalogInstalledListed_[wireCAt] = se.installed ? 1u : 0u;
        se.compatible = e.compatible;
        // API 0.3 8.9: the entry's ABI, the size of the build for this machine (0: not stated or no build) and
        // whether there is one.
        se.abiVersion = e.abiVersion;
        se.sizeBytes = here != nullptr ? here->sizeBytes : 0u;
        se.buildHere = here != nullptr;
        b.store.push_back(std::move(se));
        const std::string k = "store." + key + ".";
        fact(k + "legal", e.legalNotice);
        // wire-c: a GPL helper plugin (core/plugin_repo_helper.hpp): the one-line badge, the detail lines (newline separated) and whether the user has consented ("" when not a helper)
        fact(k + "helper", cascade::core::helperstore::rowLine(e));
        {
            std::string lines;
            for (const std::string& l : cascade::core::helperstore::detailLines(e)) { lines += (lines.empty() ? "" : "\n") + l; }
            fact(k + "helper.detail", lines);
            fact(k + "helper.consent", e.helper.present ? (wireCHelperConsent_.count(key) != 0 ? "1" : "0") : "");
        }
        // companion applications shelf (core/companion_programs.hpp): what the shelf shows before anything is fetched, and what this copy can do about the program. Only a
        // companion row has these; the window reads a missing one as "".
        if (e.companion.present && e.source.empty()) {
            fact(k + "companion", "1");
            fact(k + "companion.upstream", e.companion.upstream);
            fact(k + "companion.licence", e.companion.licence);
            fact(k + "companion.why", e.companion.whySeparate);
            fact(k + "companion.source", e.companion.source);
            fact(k + "companion.hide", e.companion.identifierLine);
            fact(k + "companion.program", e.companion.program.file);
            {
                // From the cache, memory only (core/companion_state_cache.hpp): no file is read on the pass. Empty until the first refresh lands.
                cascade::core::companion::State cs = cascade::core::companion::State::NotAvailable;
                fact(k + "companion.state", companionStates_.lookup(e.id, cs) ? cascade::core::companion::stateWord(cs) : "");
            }
        }
        fact(k + "summary", e.summary);
        fact(k + "description", e.description);
        fact(k + "homepage", e.homepage);
        fact(k + "version", e.version);
        // API 0.3 8.9: the rest of what the store's plate letters, every key for every entry ("" when there is
        // none). The builds are joined as the window letters them, "windows/x64, linux/x64"; the file is the name
        // this machine's build installs under, which joins the entry to PLUGINS' detail; the reason is the update
        // plan's own sentence, in English.
        fact(k + "author", e.author);
        fact(k + "licence", e.licence);
        std::string platforms;
        for (const cascade::core::PluginPlatform& pf : e.platforms) {
            if (!platforms.empty()) { platforms += ", "; }
            platforms += pf.os + "/" + pf.arch;
        }
        fact(k + "platforms", std::move(platforms));
        fact(k + "floor", e.minSupportedVersion);
        fact(k + "file", catalogueFileName(e));
        const auto reason = updateReasons.find(key);
        fact(k + "updateReason", reason != updateReasons.end() ? *reason->second : std::string());
    }
    // The index the store reads: a URL, or a path on this machine (the header of the store window says a local
    // index.json is how it is exercised offline), so LOCAL. No id has a leaf-less key, so it cannot collide.
    fact("store.url", pluginCatalogueUrl_, true);
    for (int i = 0; i < static_cast<int>(catalog_.size()); ++i) {
        const cascade::core::PluginCatalogEntry& ce = catalog_[static_cast<std::size_t>(i)];
        std::string& blocked = catalogBlockedListed_[static_cast<std::size_t>(i)];
        blocked = pluginInstallBlockedReason(i, true, installed);
        fact("store." + cascade::core::PluginRepo::catalogueKey(ce.source, ce.id) + ".blocked", blocked);
    }
    for (const cascade::core::BlockedPlugin& x : pluginBlocked_) {
        b.storeBlocked.emplace_back(x.installed.file, x.message);
        // API 0.3 8.9: what STORE_BLOCKED's detail cannot say. The id the Update plan is matched on, and the
        // sentence WHOLE and composed NOW, in the language in force: x.message was composed when the plugins were
        // loaded, before any language was chosen, and detail cuts it at 159 bytes. The fingerprint hashes the
        // language, so a switch rebuilds the block and with it this sentence (as fact.converter.name).
        const std::string kb = "blocked." + x.installed.file + ".";
        fact(kb + "id", x.installed.id);
        fact(kb + "message", cascade::core::PluginRepo::pluginBlockMessage(x.installed, x.policy));
    }
    for (const cascade::core::PluginUpdate& u : updates) {
        b.storeUpdates.emplace_back(cascade::core::PluginRepo::catalogueKey(u.source, u.id), u.fromVersion + " -> " + u.toVersion);
    }
    // The kept copy, the sites, the pictures, the old copies and each file's origin (engine_store.cpp).
    buildApiListsStore(b, installed);
    // The Airband monitor's facts and the scanner's list mode (engine_airband.cpp).
    buildApiListsAirband(b);
    buildApiListsSquelch(b);
    buildApiListsTxPlugin(b);
    // API 0.3 8.9, STORE_ACTIVITY: the transfer in flight and the ADD ALL run. What is read live (the progress)
    // is not here: the block keeps the repo.
    {
        ApiListBlock::StoreActivity& a = b.storeActivity;
        a.repo = &pluginRepo_;
        if (catalogPending_ || installPending_) {
            a.transfer = true;
            a.transferKind = installPending_ ? 2 : 1;
            if (installPending_) { a.transferName = installBusyName_; }
        }
        if (addAllRun_.active) {
            a.addAll = true;
            a.addAllTotal = addAllRun_.total;
            // THE MODULE IN FLIGHT, 1-based. `next` is the index of the NEXT id to start and pumpAddAll has already
            // stepped it past the one it just started, so while module k downloads next == k: that is the position.
            // (The window used to letter min(next + 1, total), which reads k + 1: the first module as "2 of 23",
            // and the last two both as "23 of 23". Before the first starts, next is 0 and the name is empty: 1.)
            a.addAllPosition = std::clamp<std::uint64_t>(static_cast<std::uint64_t>(addAllRun_.next), 1u, addAllRun_.total);
            a.addAllName = addAllRun_.currentName;
        }
    }
    // THE TRANSMITTER's one "device": the address TX_OPEN is given.
    // Until the page has seeded (or somebody typed) one, the seed it would use.
    b.txArgs = transmitArgs_.empty() ? transmitArgsSeed() : transmitArgs_;
    b.txOpen = transmitter_.haveSink();
    fact("transmit.args", b.txArgs, true);
    // AN OPEN IS UNDER WAY (the connect is on a worker): "1" from the accepted TX_OPEN until the answer lands, is dropped or is abandoned. LOCAL, like the address. Both windows read it
    // to letter "Opening ..." and to leave Open and the address box alone; TX_OPEN's OK means ACCEPTED, the failure arrives later as the transmit error.
    fact("transmit.opening", txOpenPending_ ? "1" : "0", true);
    // VEHICLE MODE'S RECEIVE-ONLY HOLD (FOXAPP_OP_RECEIVE_ONLY): "1" while every way of keying is refused.
    fact("receiveOnly", receiveOnly_ ? "1" : "0");
    // PLUGIN MARKS on the spectrum.
    for (const cascade::core::HostMarker& m : pluginMarkers_) {
        if (m.m.credit[0] != '\0') { fact("plugin.marker.credit." + std::to_string(b.markers.size() + 1u), m.m.credit, true); }   // wire-c: the credit a data source asks for, by the mark's place in the list
        b.markers.push_back({m.m.id, m.m.label, m.name, m.m.freqHz, m.m.widthHz, m.m.colourRgba,
                             m.m.kind == CASCADE_MARKER_SPAN, (m.m.flags & CASCADE_MARKER_FLAG_DASHED) != 0u,
                             (m.m.flags & CASCADE_MARKER_FLAG_SPECTRUM_ONLY) != 0u});
    }
    // THE PLUGIN-MUTE CLUSTER (API 0.3 8.7): who is muting the receiver's audio (the names and, beside them,
    // the module files the Stop key acts on), whether the mute is held after a tune-away, and the sentence
    // that names them - whole, where the state's audioMutedBy is cut.
    for (std::size_t i = 0; i < mutedBy_.size(); ++i) {
        b.muteCauses.push_back({mutedBy_[i], i < mutedByKeys_.size() ? mutedByKeys_[i] : std::string(), muteKeptRunning_});
    }
    fact("mute.subject", muteSubjectText());
    fact("mute.keptRunning", muteKeptRunning_ ? "1" : "0");
    // WHICH OF THEM HAVE SOUND OF THEIR OWN (lane MU2): "<module file><TAB><name>" a line each. A holder with CASCADE_CAP_AUDIO_OUT that plays nothing is "held"; a data
    // decoder's silence is how things are. Additive: fact.mute.subject above means what it always did.
    fact("mute.ownSound", muteHolderLines(true));
    fact("mute.dataOnly", muteHolderLines(false));
    // THE I/Q DECODERS DENIED MORE THAN 2 % OF THE LAST TEN SECONDS OF THE STREAM (lane MU1): "<module file>\t<name>" a line, "" when none. A fact, not a state field: the
    // windows say it beside the mute note; no interface field changed its meaning.
    fact("plugin.starved", iqLossText_);
    // THE TUNE GRANTS (API 0.3 8.7): the last request to tune that was refused (the module file name, as the
    // grants are keyed), and the grants no LOADED module holds - removed, renamed aside, or refused - each
    // flagged when the host holds a record of that file that did not load.
    fact("plugin.lastDenied", lastDeniedNow());
    for (const std::string& g : pluginTuneAllowed_) {
        bool loadedHere = false;
        bool present = false;
        for (const ApiListBlock::Plugin& p : b.plugins) {
            if (p.key != g) { continue; }
            present = true;
            loadedHere = loadedHere || p.loaded;
        }
        if (!loadedHere) { b.staleGrants.push_back({g, present}); }
    }
    // THE BAND PLAN in force, and the plans there are.
    for (const cascade::core::BandEntry& e : bandPlan_.entries()) {
        b.bandPlan.push_back({e.name, e.service, e.startHz, e.endHz, e.colorRgba});
    }
    for (const cascade::core::PlanInfo& pl : bandPlanChoices_) {
        b.bandPlans.push_back({pl.id, pl.name, pl.id == bandPlanSelection_});
    }
    // The name of the plan LOADED, as the Display section captions it (8.4): the
    // chain "ITU Region 1 + United Kingdom", which no single BAND_PLANS entry names.
    fact("bandPlan.name", bandPlan_.name());
    // The Radio section's "Follow the band plan's mode when retuning" (SET_BAND_FOLLOW), "1" or "0".
    fact("bandPlan.followMode", bandModeFollow_ ? "1" : "0");
    // PRESETS: a plugin's own (asked of its code only when the plugins
    // changed - kept from the last block otherwise), and the ones saved here.
    if (apiLists_ != nullptr && apiLists_->presets && apiLists_->presetsFingerprint == apiPluginPathsHash_) {
        b.presets = apiLists_->presets;
    } else {
        auto v = std::make_shared<std::vector<ApiListBlock::Preset>>();
        const std::vector<std::vector<cascade::gui::IndexedPreset>>& fitted = fittedPresets();
        std::size_t record = 0;
        for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
            const std::size_t at = record++;
            if (!p.loaded) { continue; }
            for (const cascade::gui::IndexedPreset& ip : fitted[at]) {
                v->push_back({ip.preset.label, p.name, ip.preset.frequencyHz, ip.preset.bandwidthHz,
                              ip.preset.demodMode, ip.index, (ip.preset.flags & CASCADE_PRESET_DEVICE_CENTRE) != 0u,
                              ip.preset.sampleRateHz > 0.0 ? ip.preset.sampleRateHz : 0.0});
            }
        }
        b.presets = std::move(v);
    }
    b.presetsFingerprint = apiPluginPathsHash_;
    for (std::size_t i = 0; i < userPresets_.size(); ++i) {
        const cascade::core::UserPreset& u = userPresets_[i];
        b.userPresets.push_back({u.label, u.plugin, u.frequencyHz, u.bandwidthHz, u.demodMode,
                                 static_cast<std::uint32_t>(i)});
    }
    // THE RADIO'S OWN SWITCHES (SET_DEVICE_OPTION's names), where present.
    if (rx().device_ != nullptr) {
        if (rx().deviceRfNotchPresent_) { b.deviceOptions.emplace_back("rf_notch", rx().deviceRfNotch_); }
        if (rx().deviceDabNotchPresent_) { b.deviceOptions.emplace_back("dab_notch", rx().deviceDabNotch_); }
        if (rx().deviceHdrPresent_) { b.deviceOptions.emplace_back("hdr", rx().deviceHdr_); }
        if (rx().deviceAdcSwitchesPresent_) {
            b.deviceOptions.emplace_back("dither", rx().deviceDither_);
            b.deviceOptions.emplace_back("randomiser", rx().deviceRandomiser_);
        }
        if (rx().deviceOffsetTuningPresent_) { b.deviceOptions.emplace_back("offset_tuning", rx().deviceOffsetTuning_); }
        if (rx().deviceIfBwPresent_) { b.deviceOptions.emplace_back("if_bandwidth", rx().deviceIfBw_ != 0); }   // (value: chosen; the Hz itself is fact.radio.n.ifBandwidth)
        if (rx().deviceSoapyPresent_) { b.deviceOptions.emplace_back("soapy_bandwidth", true); }   // (the driver's own bandwidth and settings: fact.radio.n.soapy.*)
        if (rx().deviceDirectPresent_) { b.deviceOptions.emplace_back("direct_sampling", rx().deviceDirectChoice_ != 0); }   // (value: forced; the choice itself is fact.radio.n.directSampling)
    }
    b.serialPorts = serialPorts_;
    buildApiListsSource(b);
    // THE STATUS LINES, every one (the list shows the ones with text).
    {
        struct Line {
            const char* key;
            const std::string* text;
            int level;
        };
        const Line lines[] = {
            {"sourceError", &rx().sourceError_, 3},        {"gpsRefusal", &gpsRefusal_, 3},
            {"catalogError", &catalogError_, 3},      {"bandPlanError", &bandPlanError_, 3},
            {"tuneMismatchNote", &rx().tuneMismatchNote_, 2}, {"transmitError", &transmitError_, 3},
            {"soundCardMissing", &soundCardMissing_, 2}, {"sdrPlayApiDetail", &sdrPlayApiDetail_, 2},
            {"sdrPlayAdvice", &sdrPlayAdvice_, 2},    {"recordNotice", &rx().recordNotice_, 1},
            {"recordError", &rx().recordError_, 3},        {"presetNote", &presetNote_, 1},
            {"pluginEnforceError", &pluginEnforceError_, 3}, {"restoreKeepLabel", &rx().restoreKeepLabel_, 1},
            // 8.4: the audio watchdog's note under the Sinks section's device combo, a warning.
            {"audioHealth", &rx().audioHealthNote_, 2},
            // 8.6: the Bookmarks section's note (what an import, an export or a group removal did)
            // and its red line (the bookmark file could not be read or saved).
            {"bookmarkNote", &bookmarkImportNote_, 1},
            {"bookmarkError", &bookmarkError_, 3},
            // 8.8: what the last plugin install or removal did, and why the last one failed (the store window
            // and the fitted-modules window show the same pair).
            {"installReport", &installReport_, 1},
            {"installError", &installError_, 3},
            // 8.9: the catalogue status line ("N plugins in the catalogue", set by a fetch that landed, cleared when
            // one starts) and what the last ADD ALL run did (red when it had failures).
            {"catalogStatus", &catalogStatus_, 1},
            {"addAllSummary", &addAllSummary_, addAllFailed_ ? 3 : 1},
            // 8.10: the radio's fault sentence WHOLE (FoxReceiverState::faultMessage cuts it at 127 bytes, and the
            // zombie-source sentence is 134): the pipeline's, or the test stand-in's.
            {"deviceFault", &rx().apiFaultText_, 3},
        };
        for (const Line& l : lines) {
            b.statusLines.push_back({l.key, *l.text, l.level});
            fact(std::string("status.") + l.key, *l.text);
        }
    }
    // CONVERTERS: every radio's remembered setting; ACTIVE is the open one's.
    {
        const std::string now = converterRadioKeyNow();
        for (const auto& c : converters_) {
            // The list item's detail holds 159 bytes and a radio key can be longer: the whole key of item <n>, for a reader that finds it cut.
            fact("converter.key." + std::to_string(b.converters.size() + 1), c.first, true);
            const bool active = c.first == now;
            b.converters.push_back({c.first, static_cast<int>(c.second.mode), c.second.loHz, c.second.inverted,
                                    active, active ? &converterRadioCentre_ : nullptr});
        }
        fact("converter.radioKey", now, true);
        const cascade::core::ConverterSetting live = rx().pipeline_.converter();
        fact("converter.name", converterName(live));
        // API 0.3 8.3: the converter IN FORCE ("<mode> <LO Hz> <inverted>", the
        // LO to the digit it round-trips by), the note the Source section may
        // add, the modes it offers, and whether a stored Up goes unused.
        char liveText[96];
        std::snprintf(liveText, sizeof(liveText), "%d %.17g %d", static_cast<int>(live.mode), live.loHz,
                      live.inverted ? 1 : 0);
        fact("converter.live", liveText);
        fact("converter.alias", converterAliasState());
        fact("converter.modes", converterModesText());
        fact("converter.upIgnored", converterUpIgnored() ? "1" : "0");
    }
    // THE BIAS TEE's key: which radio it would be remembered for. With the test
    // stand-in active (a bounded run's FOXSDR_FORCE_BIAS_KEY, or the test hook)
    // the key is drawn over it, so it is reachable: the window knows nothing of it.
    fact("biasTee.reachable", biasTeeReachable() || biasStandInActive() ? "1" : "0");
    fact("biasTee.mayRemember", biasKeyMayRememberNow() ? "1" : "0");
    fact("biasTee.radioKey", biasKeyRadioNow(), true);
    fact("biasTee.radioName", biasKeyRadioName());
    // THE TUNING SURFACE (API 0.3 8.5). The bookmark store's own version counter -
    // the one the fingerprint hashes, bumped by every add, edit, star and
    // removal - so an interface copies its marker rows when the STORE changed,
    // not whenever listSeq moves (a decoder printing a line moves it too). And
    // the DSP chain's input rate, to the digit it round-trips by: what the
    // spectrum's axis, the VFO's reach and the click-to-tune are measured
    // against; the source's own rate (sampleRateHz) differs from it after a
    // change of rate the chain refused.
    fact("bookmarks.version", std::to_string(freqMgr_.version()));
    // THE LIST'S EXPORT IS ON A WORKER (stub campaign B19): "1" while one is being written; and the last one's answer - how many finished (seq), whether it
    // wrote the file, whether it was a preset's CSV (the AIRBAND section words that one; the Bookmarks section's is the engine's note), the rows and the
    // path the note names.
    // The same for the import (stub campaign B19): the file is read on a worker, so what it found is a fact, not the op's answer. `note` is the whole
    // sentence (the answer's message is cut at 127 bytes): "Could not import: the file ... could not be opened" for a read that found nothing.
    fact("bookmarks.importing", bookmarkImportPending() ? "1" : "0");
    fact("bookmarks.import.seq", std::to_string(importLast_.seq));
    fact("bookmarks.import.ok", importLast_.ok ? "1" : "0");
    fact("bookmarks.import.note", importLast_.note);
    fact("bookmarks.import.path", importLast_.path, true);
    fact("bookmarks.exporting", bookmarkExportPending() ? "1" : "0");
    fact("bookmarks.export.seq", std::to_string(exportLast_.seq));
    fact("bookmarks.export.ok", exportLast_.ok ? "1" : "0");
    fact("bookmarks.export.preset", exportLast_.preset ? "1" : "0");
    fact("bookmarks.export.count", std::to_string(exportLast_.count));
    fact("bookmarks.export.path", exportLast_.shown, true);
    {
        char rateText[40];
        std::snprintf(rateText, sizeof(rateText), "%.17g", rx().pipeline_.inputRateHz());
        fact("input.rateHz", rateText);
    }
    // AN AIRSPY's gain modes and decimation factors.
    if (cascade::source::AirspySource* a = asAirspyDevice()) {
        const int mode = static_cast<int>(a->gainMode());
        const char* const names[] = {"Linearity", "Sensitivity", "Free"};
        for (int i = 0; i < 3; ++i) { b.gainModes.push_back({names[i], static_cast<double>(i), 0.0, i == mode}); }
        for (unsigned d : a->decimationChoices()) {
            b.decimations.push_back({std::string(), static_cast<double>(d), a->hardwareSampleRateHz() / d,
                                     d == a->decimation()});
        }
    }
    // THE PATCH PAGE: the graph (and its document), what the plan said, the
    // parts it may use, its radios.
    for (const cascade::core::patch::Node& n : patchGraph_.nodes()) {
        ApiListBlock::PatchNode pn;
        pn.id = n.id;
        pn.name = n.name;
        pn.kind = nodeKindWord(n.kind);
        pn.x = n.x;
        pn.y = n.y;
        pn.freqHz = n.freqHz;
        pn.rateHz = n.rateHz;
        pn.on = n.on;
        pn.refused = std::find(patchRefused_.begin(), patchRefused_.end(), n.id) != patchRefused_.end();
        const auto r = patchRadios_.find(n.id);
        pn.fault = (r != patchRadios_.end() && !r->second->fault().empty()) || patchRadioError_.count(n.id) != 0;
        b.patchNodes.push_back(std::move(pn));
    }
    for (const cascade::core::patch::Wire& w : patchGraph_.wires()) {
        b.patchWires.push_back({w.from, w.fromPort, w.to, w.toPort});
    }
    for (const auto& pr : patchPlan_.problems) {
        b.patchProblems.push_back({pr.node, std::to_string(static_cast<int>(pr.problem)),
                                   cascade::core::patch::problemText(pr.problem)});
    }
    for (const cascade::core::patch::DecoderInfo& d : patchCatalogue_) {
        b.patchParts.push_back({d.name, d.key, static_cast<double>(d.feed), d.requiredRateHz, d.tracks});
    }
    // THE DEVICES A RADIO CAN BE SET TO (API 0.3 8.12: PATCH_DEVICES), in the order the Radio's Device combo lists them,
    // each key whole in a LOCAL fact beside the entry (its detail is cut at 159 bytes), and a recording's own rate.
    {
        const std::vector<PatchDeviceChoice> choices = patchDeviceChoices();
        for (std::size_t i = 0; i < choices.size(); ++i) {
            ApiListBlock::PatchDevice d;
            d.label = choices[i].label;
            d.key = choices[i].key;
            for (const cascade::core::patch::RecordingInfo& r : patchRecordings_) {
                if (r.key == d.key) { d.rateHz = r.rateHz; }
            }
            fact("patch.device." + std::to_string(i + 1), d.key, true);
            b.patchDevices.push_back(std::move(d));
        }
    }
    // The receiver's radio as a Radio node would name it (the lent one, else the open one), and the air centre it was
    // last tuned to ("" when it never was): what a new Radio starts on.
    fact("patch.receiverRadio", patchReceiverRadioKey(), true);
    // A Radio node the device ledger refused (multi-radio stage 2): the words that name who holds its device ("in use by patch radio 3",
    // "in use by Radio 1"), or that state the limit on open radios. One fact per refused node, by node id; absent for a node that was not refused.
    for (const auto& [node, why] : patchLedgerRefusal_) { fact("patch.refusal." + std::to_string(node), why, false); }
    // THE RADIOS (multi-radio stage 3): how many the engine has and the most it can have (a client reads the limit here and never hard-codes it), and for
    // each radio that exists, keyed by its number from 1: its state (empty is never published - a radio that is not there has no facts - opening, running,
    // stopped, faulted, lent), the device it holds ("" on the generator or a file: the key a patch Radio node would name), its label, its audio route
    // (both, left, right, none: only "both" until slots 1 and up carry audio) and the decoder plugins running on it, their module files separated by commas.
    scheduleFacts([&fact](const std::string& name, const std::string& value) { fact(name, value, true); });   // (LOCAL: a recording plan is the operator's)
    recplayFacts([&fact](const std::string& name, const std::string& value) { fact(name, value, true); });   // screen lane S3 (LOCAL)
    sessionFacts([&fact](const std::string& name, const std::string& value) { fact(name, value, true); });   // sessions (RB1; LOCAL)
    macroFacts([&fact](const std::string& name, const std::string& value) { fact(name, value, true); });   // (LOCAL: a macro is the operator's)
    WireA::of(*this).facts([&fact](const std::string& name, const std::string& value) { fact(name, value, true); });   // wire-a (LOCAL)
    wireBFacts([&fact](const std::string& name, const std::string& value) { fact(name, value, true); });   // wire-b (LOCAL: a measurement of the signal is the operator's)
    wireCFacts([&fact](const std::string& name, const std::string& value) { fact(name, value, true); });   // wire-c (LOCAL: the operator's own settings file)
    // THE S-METER CALIBRATION (engine wiring lane 1; LOCAL: a device's key can name a serial number): what the last measurement did, and how many devices hold a calibration.
    if (!recordNameLoaded_) { loadRecordName(); }   // (the file is read once, here or at the first take, whichever asks first)
    fact("record.nameTemplate", recordNameTemplate_, true);   // (LOCAL: a file-name template can carry a person's own words)
    fact("smeter.cal.state", smeterState_, true);
    fact("smeter.cal.message", smeterMessage_, true);
    fact("smeter.cal.devices", std::to_string(smeterCal_.size()), true);
    // HOT-PLUG (engine serial lane A, R10): whether the device-change notice is running and what it has counted (counts only).
    handoffFacts([&fact](const std::string& name, const std::string& value) { fact(name, value, true); });   // field fix A2 (LOCAL: a radio's serial ending is the operator's)
    fact("hotplug.on", hotplugWatch_ ? "1" : "0");
    fact("hotplug.bursts", std::to_string(hotplugBursts_));
    fact("hotplug.arrivals", std::to_string(hotplugArrivalsTotal_));
    fact("hotplug.removals", std::to_string(hotplugRemovalsTotal_));
    fact("radio.count", std::to_string(receiverCount()));
    fact("radio.max", std::to_string(kMaxReceivers));
    fact("radio.solo", std::to_string(soloRadio_));   // the radio heard alone, 0 = nobody (RADIO_SOLO's read-back; multi-radio stage 5 addition)
    // WHERE THE ONE SCANNER IS (stage 6): the number of the radio it was started on while it is active, else 0; and WHICH RADIO THE TRANSMITTER FOLLOWS (the Pluto's radio, else 1).
    fact("scanner.radio", std::to_string(scanner_.active() ? scannerSlot_ + 1u : 0u));
    fact("transmit.radio", std::to_string(transmitRadioSlot() + 1u));
    // THE "THIS COMPUTER IS SHORT" OFFER (lane TB1; core/plugin_pressure.hpp decodeOffer reads it): "" while there is none. And its one setting, "1" = do not offer.
    fact("pluginPressure", pressureFact_);
    fact("pluginPressureOff", pluginPressureOfferOff_ ? "1" : "0");
    {
        // WHAT THE LAST RESTORE OF THE SAVED RADIOS COULD NOT DO (engine stage 5): one sentence per radio, by number and by the device's name, separated by newlines;
        // absent when every saved radio came back.
        std::string notes;
        for (const std::string& n : radioRestoreNotes_) {
            if (!notes.empty()) { notes += '\n'; }
            notes += n;
        }
        if (!notes.empty()) { fact("radio.restore", notes); }
    }
    for (std::uint32_t n = 1; n <= kMaxReceivers; ++n) {
        if (!receiverLive(n)) { continue; }
        const std::string pre = "radio." + std::to_string(n) + ".";
        fact(pre + "state", radioStateWord(n));
        {
            // "The <radio> is slow to respond." (CF3): "<serial>;<an SDRplay radio>;<it is the open that is slow>", and the radio's name. Absent while it is not.
            SlowRadio slow;
            if (slowRadioOf(n - 1u, slow)) {
                fact(pre + "slow", std::to_string(slow.serial) + ";" + (slow.sdrplay ? "1" : "0") + ";" + (slow.open ? "1" : "0"));
                fact(pre + "slowName", slow.name);
            }
        }
        fact(pre + "locked", receivers_[n - 1u]->tuneLocked_ ? "1" : "0");
        fact(pre + "claimed", receivers_[n - 1u]->claimed_ ? "1" : "0");
        fact(pre + "mpx", receivers_[n - 1u]->mpxRecorder_.recording() ? "1" : "0");
        fact(pre + "ifrec", receivers_[n - 1u]->ifRecorder_.recording() ? "1" : "0");
        {   // screen lane S1 (G1-35, G1-34): the passband's edges and shift, whether it is on and whether it is really in the chain ("<on>;<low>;<high>;<shift>;<active>", Hz)
            const Receiver& pr = *receivers_[n - 1u];
            char pb[96];
            std::snprintf(pb, sizeof(pb), "%d;%.6g;%.6g;%.6g;%d", pr.passbandOn_ ? 1 : 0, pr.passbandLowHz_, pr.passbandHighHz_, pr.passbandShiftHz_, pr.pipeline_.passbandActive() ? 1 : 0);
            fact(pre + "passband", pb);
            char am[96];
            std::snprintf(am, sizeof(am), "%d;%d;%.1f;%.3f", pr.amDetector_, pr.pipeline_.amDetectorLocked() ? 1 : 0, pr.pipeline_.amDetectorOffsetHz(), pr.pipeline_.amDetectorPresence());
            fact(pre + "amdet", am);   // G1-19: the AM detector in force, and the loop's lock, carrier offset and carrier presence
        }
        // THE RTL-SDR'S DIRECT-SAMPLING CHOICE (0 automatic, 1 never, 2 the I branch, 3 the Q branch; screen lane S5): present only while the radio has the setting, so the screen can tell "none" from "automatic".
        // THE RTL-SDR'S ANALOGUE IF BANDWIDTH in Hz (0 automatic; screen lane S5b, G1-14): present only on the native RTL-SDR driver.
        if (receivers_[n - 1u]->deviceIfBwPresent_) { fact(pre + "ifBandwidth", std::to_string(receivers_[n - 1u]->deviceIfBw_)); }
        // THE SDRPLAY'S LOW-IF CHOICE (G1-13, screen lane S5b): read from the source itself; present only on an SDRplay radio. The note is the sentence of a fallback or a refusal.
        if (auto* sp = dynamic_cast<cascade::source::SdrPlaySource*>(receivers_[n - 1u]->device_)) {
            fact(pre + "sdrplay.lowIf", sp->lowIfChosen() ? "1" : "0");
            fact(pre + "sdrplay.lowIfNote", sp->lowIfNote());
        }
        // THE SOAPY DRIVER'S OWN BANDWIDTH AND SETTINGS (screen lane S5b, G1-15): what the driver reported (LOCAL: a setting's value can carry a serial number or an address), absent when it reported nothing.
        for (const auto& kv : receivers_[n - 1u]->deviceSoapyFacts_) { fact(pre + "soapy." + kv.first, kv.second, true); }
        if (receivers_[n - 1u]->deviceDirectPresent_) { fact(pre + "directSampling", std::to_string(receivers_[n - 1u]->deviceDirectChoice_)); }
        recplayRadioFacts(n, [&fact](const std::string& name, const std::string& value) { fact(name, value, true); });   // screen lane S3 (LOCAL)
        {
            const cascade::core::ppmauto::Result pr = receivers_[n - 1u]->ppmAuto_.result(clockS());
            const char* word = pr.state == cascade::core::ppmauto::State::Measuring ? "measuring" : (pr.state == cascade::core::ppmauto::State::Done ? "done" : (pr.state == cascade::core::ppmauto::State::Failed ? "failed" : "idle"));
            {
                const std::size_t zf = receivers_[n - 1u]->pipeline_.ifZoomFftSize();
                if (zf == 0) {
                    fact(pre + "zoom", "off");
                } else {
                    char zb[96];
                    const double chan = receivers_[n - 1u]->pipeline_.channelRateHz();
                    const double m = std::max(1.0, std::floor(chan / receivers_[n - 1u]->ifZoomSpanHz_ + 0.5));
                    std::snprintf(zb, sizeof zb, "%zu bins of %.3f Hz over %.0f Hz", zf, chan / m / static_cast<double>(zf), chan / m);
                    fact(pre + "zoom", zb);
                }
            }
            fact(pre + "ppmauto.state", word);
            if (pr.state != cascade::core::ppmauto::State::Idle) {
                char pb[48];
                std::snprintf(pb, sizeof pb, "%.3f", pr.progress);
                fact(pre + "ppmauto.progress", pb);
                std::snprintf(pb, sizeof pb, "%d", pr.readings);
                fact(pre + "ppmauto.readings", pb);
                if (pr.readings > 0) {
                    std::snprintf(pb, sizeof pb, "%.2f", pr.ppm);
                    fact(pre + "ppmauto.ppm", pb);
                    std::snprintf(pb, sizeof pb, "%.3f", pr.uncertaintyPpm);
                    fact(pre + "ppmauto.uncertainty", pb);
                }
            }
        }
        {
            const int sys = receivers_[n - 1u]->stereoSystem_;
            fact(pre + "stereo.system", sys == 1 ? "pilot" : (sys == 2 ? "oirt" : "auto"));
            fact(pre + "stereo.decoder", receivers_[n - 1u]->pipeline_.oirtActive() ? "oirt" : "pilot");
        }
        {
            SlotScope scope(this, static_cast<std::size_t>(n) - 1u);
            fact(pre + "device", n == 1u ? patchReceiverRadioKey()
                                         : (rx().device_ != nullptr ? cascade::core::patch::makeDeviceKey(rx().sourceKind_, rx().deviceArgs_) : std::string()));
            fact(pre + "label", radioLabel());
            // WHAT KIND OF SOURCE THIS RADIO IS ON (stage 7): "siggen", "file", "pluto", "rtltcp", "soapy" or a native driver's key; the generator while a source is still opening.
            fact(pre + "source", rx().sourceKind_);
            // "SAMPLES ARE BEING DROPPED" (0.99.114, core/drop_warning.hpp): "" while there is no episode, else "<episode> <advice> <radio|signal>"; the window makes the sentence from the words.
            fact(pre + "dropNote", cascade::core::dropwarn::factValue(rx().dropWarn_));
            // THE SOURCE LIST'S SELECTED ROW OF THIS RADIO (drive fixes 2, item 3): "source.row" (buildApiListsSource) is the first radio's, the engine-wide mirror; another radio keeps its own in sourceSel_wide_.
            // A window whose controls follow radio 3 reads this one: reading radio 1's, a source picked for radio 3 looked as if it had been dropped.
            fact(pre + "source.row", std::to_string(n == 1u ? sourceSel_ : receivers_[n - 1u]->sourceSel_wide_));
            // A KIWISDR RADIO (engine wiring lane 1): what the receiver is doing, in the client's words, never its address. state is one of idle, connecting, playing, busy, password,
            // down, redirect, failed, dropped, malformed, closed; mode is the receiver's mode word; rssi (dBm, only once the receiver has sent a level) and dropped (audio samples
            // the engine could not take in time).
            if (const auto* kiwi = dynamic_cast<const cascade::source::KiwiSdrSource*>(rx().device_)) {
                fact(pre + "kiwi.state", kiwi->stateWord());
                fact(pre + "kiwi.detail", kiwi->stateSentence());
                fact(pre + "kiwi.mode", kiwi->serverMode());
                if (kiwi->haveSmeter()) {
                    char rssi[32];
                    std::snprintf(rssi, sizeof(rssi), "%.1f", kiwi->rssiDbm());
                    fact(pre + "kiwi.rssi", rssi);
                }
                fact(pre + "kiwi.dropped", std::to_string(kiwi->droppedSamples()));
            }
            // THE TUNABLE RANGE of the open device, "<lowest>,<highest>" centre frequency in Hz exactly as the driver reports it (DeviceSource::frequencyRangeHz, asked once the device is
            // open and kept); absent for the generator, an I/Q file (its centre is nominal and takes any value) and a device that reports none. (stage 7)
            if (rx().rangeKnown_) {
                char range[64];
                std::snprintf(range, sizeof(range), "%.0f,%.0f", rx().rangeLoHz_, rx().rangeHiHz_);
                fact(pre + "range", range);
            }
            fact(pre + "audio", radioRouteWord(rx().audioRoute_));
            // WHY THE RADIO IS NOT ON ITS DEVICE: the refusal RADIO_ADD kept, else - for a further radio, which has no Source panel to show it - the source's own error (an I/Q file that did not open,
            // an rtl_tcp server that could not be reached: those answer on a later pass, after RADIO_ADD said yes). Screen stage S6, B3.
            if (!rx().refusal_.empty()) { fact(pre + "refusal", rx().refusal_); }
            // ONLY WHEN THE RADIO IS ON THE GENERATOR BECAUSE ITS SOURCE DID NOT OPEN: a radio that opened carries source errors that are notices ("Sample rate coerced",
            // a Pluto's rate refusal), which are not a refusal of the radio (test_engine_api_source_kinds; stage 7's noteAsyncOpenEnded writes the same fact for the same case).
            else if (n != 1u && rx().device_ == nullptr && rx().sourceKind_ == "siggen" && !rx().sourceError_.empty()) { fact(pre + "refusal", rx().sourceError_); }
            // AN ADDED RADIO'S OWN LINES (lane RF2): what the status lines say for the first radio. A refused gain, rate, antenna or frequency was written on the radio and
            // published nowhere. A source line can name a radio's address: this computer's screens only.
            if (n != 1u) {
                if (rx().device_ != nullptr && !rx().sourceError_.empty()) { fact(pre + "sourceError", rx().sourceError_, true); }
                if (!rx().tuneMismatchNote_.empty()) { fact(pre + "tuneNote", rx().tuneMismatchNote_); }
            }
            // HOW THE LAST OPEN ENDED (lane HL1): the count of ended opens, the reason of a failed one, whether samples have arrived since a good one, and the whole
            // sentence of a stream that stopped. Reasons can name a radio's address: this computer's screens only.
            fact(pre + "openSeq", std::to_string(rx().openSeq_));
            fact(pre + "openError", rx().openError_, true);
            fact(pre + "data", rx().pipeline_.sourceSamplesRead() > rx().openedSamples_ ? "1" : "");
            fact(pre + "fault", rx().faultSentence(), true);
        }
        // (The first radio's route is read from its own slot like any other's.)
        std::string running;
        for (const ApiListBlock::Plugin& p : b.plugins) {
            if (!p.decoder || !p.running || p.radio != n) { continue; }
            if (!running.empty()) { running += ','; }
            running += p.key;
        }
        fact(pre + "plugins", running);
    }
    {
        std::string centre;
        if (const std::optional<double> c = carriedAirCentre()) {
            char text[40];
            std::snprintf(text, sizeof(text), "%.17g", *c);
            centre = text;
        }
        fact("patch.receiverCentre", std::move(centre));
    }
    // THE CONVERTER IN FORCE FOR EACH RADIO NODE'S DEVICE ("<mode> <LO Hz> <inverted>", as fact.converter.live spells
    // it): what decides whether a centre a user types can be taken (core::radioCentreTakeable).
    for (const cascade::core::patch::Node& n : patchGraph_.nodes()) {
        if (n.kind != cascade::core::patch::NodeKind::Radio || n.device.empty()) { continue; }
        const cascade::core::ConverterSetting conv = converterForKey(n.device);
        char text[96];
        std::snprintf(text, sizeof(text), "%d %.17g %d", static_cast<int>(conv.mode), conv.loHz, conv.inverted ? 1 : 0);
        fact("patch.conv." + std::to_string(n.id), text);
    }
    for (const auto& r : patchRadios_) {
        ApiListBlock::PatchRadio pr;
        pr.node = r.first;
        pr.device = r.second->label();
        pr.rateHz = r.second->rateHz();
        pr.centreHz = r.second->centreHz();
        pr.open = true;
        pr.fault = !r.second->fault().empty();
        pr.error = r.second->fault();
        // API 0.3 8.12: a RUNNING radio can carry a line that is not a fault - the open refused the rate asked for
        // and runs at its own, the device would not take a retune - and the face prints it. The line the face prints
        // (patchRadioError_, which holds a fault too) is the detail, the FAULT flag stays the fault's alone.
        const auto note = patchRadioError_.find(r.first);
        if (note != patchRadioError_.end()) { pr.error = note->second; }
        b.patchRadios.push_back(std::move(pr));
    }
    // A radio whose open is still on its worker: its device, and nothing else yet.
    for (const auto& p : patchRadioPending_) {
        if (patchRadios_.count(p.first) != 0) { continue; }
        ApiListBlock::PatchRadio pr;
        pr.node = p.first;
        pr.pending = true;
        if (const cascade::core::patch::Node* n = patchGraph_.find(p.first)) { pr.device = patchDeviceLabel(n->device); }
        b.patchRadios.push_back(std::move(pr));
    }
    for (const auto& e : patchRadioError_) {
        if (patchRadios_.count(e.first) != 0 || patchRadioPending_.count(e.first) != 0) { continue; }
        ApiListBlock::PatchRadio pr;
        pr.node = e.first;
        pr.error = e.second;
        pr.fault = true;
        b.patchRadios.push_back(std::move(pr));
    }
    // THE PLAN: a channel's offset, rate, decimation and radio; a decoder's rates, centre and source.
    for (const auto& ch : patchPlan_.channels) {
        ApiListBlock::PatchPlanEntry e;
        e.node = ch.node;
        e.v[0] = ch.offsetHz;
        e.v[1] = ch.outRateHz;
        e.v[2] = static_cast<double>(ch.decimation);
        e.v[3] = static_cast<double>(ch.radio);
        b.patchPlan.push_back(std::move(e));
    }
    for (const auto& d : patchPlan_.decoders) {
        ApiListBlock::PatchPlanEntry e;
        e.node = d.node;
        e.decoder = true;
        if (d.plugin < patchCatalogue_.size()) { e.key = patchCatalogue_[d.plugin].key; }
        e.source = d.source == cascade::core::patch::DecoderSource::Radio     ? "decoder:radio"
                   : d.source == cascade::core::patch::DecoderSource::Channel ? "decoder:channel"
                                                                              : "decoder:audio";
        e.v[0] = d.rateHz;
        e.v[1] = d.inRateHz;
        e.v[2] = d.centreHz;
        e.v[3] = static_cast<double>(d.radio);
        b.patchPlan.push_back(std::move(e));
    }
    // THE GRAPH, ITS VERSION AND ITS EPOCH: three facts of ONE block, so an interface that reads all three holds
    // one publish (API 0.3 8.12). `runnable` is the plan's verdict as the page lettered it.
    fact("patch.graph", cascade::core::patch::graphCommandText(patchGraph_), true);
    fact("patch.version", std::to_string(patchGraphVersion_));
    fact("patch.epoch", std::to_string(patchGraphEpoch_));
    fact("patch.runnable", patchPlan_.runnable ? "1" : "0");
    b.patchEpoch = patchGraphEpoch_;
    b.patchVersion = patchGraphVersion_;
    b.patchRunning = patchRunning_;
    // THE USAGE SWITCH AND THE SESSION'S COUNTERS (API 0.3 8.13), all LOCAL: consent to usage reporting is given at this
    // machine (FOXAPI_OP_TELEMETRY_ENABLE is refused from everyone; the desktop's FOXAPP_OP_TELEMETRY_CONSENT is the one
    // door), and the id it mints is the one identifier this product holds - "" while reporting is off, because then it does
    // not exist. The counters are the diagnostics bundle's (launches, and crashes: the runs that never wrote their clean-exit
    // marker).
    fact("telemetry.enabled", telemetryEnabled_ ? "1" : "0", true);
    fact("telemetry.installId", telemetryEnabled_ ? telemetryInstallId_ : std::string(), true);
    fact("diag.launches", std::to_string(telemetryLaunches_), true);
    fact("diag.crashes", std::to_string(telemetryCrashes_), true);
    // THE SERVERS (API 0.3 8.16), all LOCAL: what the local operator configured through SERVER_CONFIG, what the policy makes of it and
    // what the listeners say of themselves. NEVER the password or its record - only whether one is set.
    {
        const ServerConfig sc = servers_.config();
        const ServerHost::Listener wl = servers_.web();
        const ServerHost::Listener cl = servers_.cat();
        cascade::net::WebServerConfig probe = sc.web;
        probe.enabled = true;  // "would it be allowed", whether or not it is switched on
        const cascade::net::BindDecision decision = cascade::net::evaluateBind(probe);
        fact("web.enabled", sc.web.enabled ? "1" : "0", true);
        fact("web.bindAddress", sc.web.bindAddress, true);
        fact("web.port", std::to_string(sc.web.port), true);
        fact("web.username", sc.web.username, true);
        fact("web.hasPassword", sc.web.passwordRecord.empty() ? "0" : "1", true);
        fact("web.passwordPending", servers_.passwordPending() ? "1" : "0", true);
        // HTTPS and the shared-receiver listeners (engine lane E1): what was configured, and what the running server says of itself. Nothing here names a listener, an address
        // or a password: counts, switches and the certificate's own public figures (the fingerprint is what a person compares with the browser's warning).
        fact("web.tls", sc.web.tlsEnabled ? "1" : "0", true);
        fact("web.tls.thumbprintSet", sc.web.tlsCertThumbprint.empty() ? "0" : "1", true);
        {
            fact("web.tls.active", wl.tls ? "1" : "0", true);
            fact("web.tls.fingerprint", wl.tlsFingerprint, true);
            fact("web.tls.selfSigned", wl.tlsSelfSigned ? "1" : "0", true);
            fact("web.tls.notAfter", wl.tls ? std::to_string(wl.tlsNotAfter) : std::string(), true);
        }
        fact("web.listeners", sc.web.listenersEnabled ? "1" : "0", true);
        fact("web.hasListenerPassword", sc.web.listenerPasswordRecord.empty() ? "0" : "1", true);
        fact("web.listenerPasswordPending", servers_.listenerPasswordPending() ? "1" : "0", true);
        fact("web.maxListeners", std::to_string(sc.web.maxListeners), true);
        fact("web.listenerIdleSeconds", std::to_string(sc.web.listenerIdleSeconds), true);
        fact("web.listenerSessionSeconds", std::to_string(sc.web.listenerSessionSeconds), true);
        fact("web.listenersMayTune", sc.web.listenersMayTune ? "1" : "0", true);
        fact("web.chat", sc.web.chatEnabled ? "1" : "0", true);
        fact("web.listeners.now", std::to_string(servers_.webServer().listenerCount()), true);
        fact("web.reachable", decision.allowed() && decision.reachableOffMachine ? "1" : "0", true);
        fact("web.authRequired", decision.allowed() && decision.authRequired ? "1" : "0", true);
        fact("web.policy", decision.allowed() ? std::string() : decision.reason, true);
        std::string addresses;
        for (const std::string& a : wl.addresses) { addresses += (addresses.empty() ? "" : "\n") + a; }
        fact("web.addresses", addresses, true);
        fact("cat.enabled", sc.cat.enabled ? "1" : "0", true);
        fact("cat.bindAll", sc.cat.bindAll ? "1" : "0", true);
        fact("cat.port", std::to_string(sc.cat.port), true);
        fact("cat.allow", sc.cat.allow, true);
        const auto add = [&b](const char* name, const ServerHost::Listener& l, bool enabled, int configuredPort,
                              const ServerHost::Counters& live) {
            ApiListBlock::Server s;
            s.name = name;
            s.running = l.running;
            s.port = l.running && l.boundPort > 0 ? l.boundPort : configuredPort;
            s.refusal = l.refusal;
            s.fault = enabled && !l.running && !l.refusal.empty();
            s.live = &live;
            b.servers.push_back(std::move(s));
        };
        add("web", wl, sc.web.enabled, sc.web.port, servers_.webCounters());
        add("cat", cl, sc.cat.enabled, sc.cat.port, servers_.catCounters());
        // THE TCI SERVER AND AUDIO OVER THE NETWORK (docs/API.md 6.22), all LOCAL, as facts only: FOXAPI_LIST_SERVERS stays two entries (an interface that
        // counts them is not surprised). The live figures (clients, commands, accepted, datagrams) are read at the call: fact.tci.clients, .commands,
        // .accepted and fact.udp.sent, .errors.
        const ServerHost::Listener tl = servers_.tci();
        const ServerHost::Listener ul = servers_.udp();
        fact("tci.enabled", sc.tci.enabled ? "1" : "0", true);
        fact("tci.bindAll", sc.tci.bindAll ? "1" : "0", true);
        fact("tci.port", std::to_string(sc.tci.port), true);
        fact("tci.listening", tl.running ? "1" : "0", true);
        fact("tci.boundPort", std::to_string(tl.running ? tl.boundPort : 0), true);
        fact("tci.refusal", tl.refusal, true);
        fact("tci.allow", sc.tci.allow, true);
        fact("tci.scope", sc.tci.bindAll ? "reachable only from the computers you listed (" + sc.tci.allow + "), without a password" : "this computer only", true);
        fact("udp.enabled", sc.udp.enabled ? "1" : "0", true);
        fact("udp.host", sc.udp.host, true);
        fact("udp.port", std::to_string(sc.udp.port), true);
        fact("udp.radio", std::to_string(sc.udp.radio), true);
        fact("udp.packetFrames", std::to_string(sc.udp.packetFrames), true);
        fact("udp.sending", ul.running ? "1" : "0", true);
        fact("udp.refusal", ul.refusal, true);
    }
    // THE RECORDINGS: the two recorders' takes (current or last), then the
    // patch's files.
    fact("recorder.dir", recordDir_, true);
    // THE OPEN OF A TAKE'S FILE IS ON A WORKER (engine/record_start.hpp), so between a press of Record and the file being there the Recorder section has a state
    // to say that neither the take flags nor the RECORDINGS list carries: two characters, the I/Q take's and the audio take's, each '0' no start out, '1' the file
    // is being opened, '2' the start was withdrawn and the worker has not answered yet. (Stub campaign B18; it was a field of the window's own recorder before the
    // split.)
    fact("recorder.start", std::string{static_cast<char>('0' + recordStartState(rx().iqStart_)), static_cast<char>('0' + recordStartState(rx().audioStart_))}, true);
    // A FINISHED TAKE'S FILE IS BEING CLOSED ON A WORKER (RecordFinisher, 0.99.65): two characters, the I/Q take's and the audio take's, '1' while its file is still being written out. The window says "Saving" on
    // that take's key until it is done; a Record pressed meanwhile is remembered and starts when the file is closed (window-gaps-2, ledger rows 1369 and 1374).
    fact("recorder.finishing", std::string{takeFinishing(true) ? '1' : '0', takeFinishing(false) ? '1' : '0'}, true);
    for (int k = 0; k < 2; ++k) {
        const cascade::core::Recorder& rec = k == 0 ? rx().iqRecorder_ : rx().audioRecorder_;
        const std::string path = rec.path();
        fact(k == 0 ? "recorder.iq.path" : "recorder.audio.path", path, true);
        if (path.empty()) { continue; }
        ApiListBlock::Recording r;
        const std::size_t slash = path.find_last_of("/\\");
        r.name = slash == std::string::npos ? path : path.substr(slash + 1);
        r.path = path;
        r.kind = k + 1;
        r.rateHz = k == 0 ? rx().iqRecordRateHz_ : cascade::core::Pipeline::kAudioRateHz;
        r.active = rec.recording();
        r.recorder = &rec;
        b.recordings.push_back(std::move(r));
    }
    for (const cascade::core::patch::RecordingInfo& ri : patchRecordings_) {
        ApiListBlock::Recording r;
        r.name = ri.fileName;
        r.path = ri.path;
        r.kind = 3;
        r.rateHz = ri.rateHz;
        b.recordings.push_back(std::move(r));
    }
}

// THE SOURCE SECTION AND THE SOUND CARD (API 0.3 8.10): everything the section draws that the lists above do not
// carry, built with the block and only when the fingerprint moved - the facts (whole texts and ids), the dongles that
// cannot be opened, the runtime's evidence, and the sound card's inputs, rates and form.
void Engine::buildApiListsSource(ApiListBlock& b) {
    const auto fact = [&b](const std::string& key, std::string value, bool localOnly = false) {
        b.facts[key] = ApiListBlock::Fact{std::move(value), localOnly};
    };
    const auto joined = [](const std::vector<std::string>& v) {
        std::string out;
        for (const std::string& x : v) { out += (out.empty() ? "" : ", ") + x; }
        return out;
    };
    // The combo's own row, the kind of radio kept for the config, the radio being opened.
    fact("source.row", std::to_string(sourceSel_));
    fact("source.keep", rx().restoreKeep_.kind);
    fact("source.picks", std::to_string(sourcePicks_), true);
    fact("source.searchProblem", soapySearchProblem_);   // "" or the sentence for an install whose radio-search helper program is missing (hw-findings item 6)
    // (lane RF2: a saved sound card that is not connected has its own line and leaves the error line empty)
    fact("source.standin", cascade::gui::generatorStandsIn(rx().sourceKind_, rx().sourceError_) || (rx().sourceKind_ == "siggen" && !soundCardMissing_.empty() && rx().restoreKeep_.kind == "soundcard") ? "1" : "0");   // the generator stands in for a radio that did not open (hw-findings item 4)
    // WHAT THE ERROR LINE CAN BE FIXED WITH, as a word: "rtl-driver" while the line says an RTL-SDR is plugged in on the wrong Windows driver (core/rtl_open_case.hpp), else "".
    // Read off the open's own sentence, in the engine that produced it, so a user's pick and the start-up restore (both wrap the sentence in the same stand-in line) say it alike.
    fact("source.fix", cascade::core::rtlopen::saysWrongDriver(rx().sourceError_) ? "rtl-driver" : std::string());
    fact("source.opening", rx().deviceOpenPending_ ? rx().deviceBusyLabel_ : std::string());
    // The scan beside an open radio: the name the two deferral sentences quote, and the drivers a scan leaves out
    // ("" with the whole SoapySDR scan deferred, and with nothing gating it).
    {
        const bool gated = soapyScanGated();
        std::string gate;
        std::string skip;
        if (gated) {
            gate = cascade::gui::shownRadioName(soapyScanGateDevice(), rx().pipeline_.activeSource().name());
            const cascade::gui::SoapyScanPlan plan = soapyScanPlan();
            if (plan.mode == cascade::gui::SoapyScanMode::SkipSome) { skip = joined(plan.skipDrivers); }
        }
        fact("source.scanGate", std::move(gate));
        fact("source.scanSkip", std::move(skip));
    }
    fact("source.faultedDrivers", joined(faultedDrivers_));
    fact("source.timedOutDrivers", joined(timedOutDrivers_));   // the ones of the crashed list whose last retry ran out its time (the note says "did not finish in time")
    fact("source.faultedNoRetry", joined(faultedNoRetry_));   // the ones of those a Refresh no longer asks (the note says "left out until FoxSDR is restarted")
    // WHAT THE LAST SCAN SAID ABOUT UHD'S FIRMWARE IMAGES (master 0.99.85, re-expressed in the 0.99.90 merge): "1" when UHD itself
    // reported it has none, and (separately) when the scan's USB listing held a USRP. The Source section draws
    // gui::uhdImagesMissingHint(both) under the list, and the radio-setup page's images finding reads the first.
    // AN I/Q FILE'S OPEN IS ON A WORKER (stub campaign B19): "1" while the header is being read, so the key is disabled and the line says it waits for the disk.
    fact("source.iqOpening", iqOpenPending() ? "1" : "0");
    fact("source.uhdNoImages", soapyUhdNoImages_ ? "1" : "0");
    // A USB DEVICE VMWARE HOLDS (lane VM1): "" or the whole sentence, the saved radio's label in it only when that radio did not open (restoreKeepLabel_ names an I/Q file or a card too, so
    // only a radio's kind counts). The Source section shows it beside the saved-radio line in both windows, and the radio setup page has the same words from its own bus read.
    fact("source.vmwareHold", cascade::core::radiosetup::vmwareHoldNotice(
                                  vmwareHold_, rx().restoreKeep_.valid() && rx().restoreKeep_.kind != "file" && rx().restoreKeep_.kind != "soundcard" ? rx().restoreKeepLabel_ : std::string()));
    fact("source.usrpOnUsb", soapyUsrpOnUsb_ ? "1" : "0");
    fact("source.plutoUri", plutoUri_, true);
    fact("source.rtlTcpAddr", rtlTcpAddr_, true);
    // The Sinks rail's AUDIO BUFFER (0.99.73): the chosen value (0 = AUTOMATIC) and the sentence's parts when automatic last moved the lead
    // ("raised|restored|lowered <ms> <count>", empty when nothing). The lead in force is the state's audioLeadMs.
    fact("audio.bufferMs", std::to_string(audioBufferMs_), true);
    fact("audio.leadNote", audioLeadNoteFact(), true);
    fact("audio.leadMs", std::to_string(audioLeadNowMs()), true);
    // THE CRYSTAL CORRECTION (0.99.56): the switch, how it is applied to the open radio ("na" nothing to correct, "radio", "retune"),
    // this radio's value, whether the radio takes whole ppm only, why it refused, the card's value, and which radio the value is for.
    {
        const PpmFacts p = ppmFacts();
        char num[48];
        std::snprintf(num, sizeof num, "%.17g", p.stored);
        fact("ppm.on", p.on ? "1" : "0");
        fact("ppm.method", p.method);
        fact("ppm.value", num);
        fact("ppm.whole", p.wholeRadio ? std::to_string(p.wholeValue) : std::string());
        fact("ppm.error", p.error);
        fact("ppm.card", p.cardValue);
        fact("ppm.model", p.model, true);
        fact("ppm.serial", p.serial, true);
        fact("ppm.key", p.key, true);
    }   // the lead in force, ms (the rail's AUTOMATIC preview)
    // Every DEVICES entry's whole id, keyed by the entry's own id (index + 1): the item's detail cuts at 159 bytes
    // and the Pluto's, with its address, can run past it.
    for (std::size_t i = 0; i < b.devices.size(); ++i) { fact("source.id." + std::to_string(i + 1), b.devices[i].id); }
    // UNBOUND_RADIOS: the family is the one the Source section's sentence is worded by.
    for (const cascade::usb::UsbDeviceInfo& u : nativeUnbound_) {
        ApiListBlock::UnboundRadio r;
        r.description = u.description;
        r.vid = u.vid;
        r.pid = u.pid;
        for (const cascade::usb::UsbId& id : cascade::source::rtlSdrUsbIds()) {
            if (u.vid == id.vid && u.pid == id.pid) { r.family = "rtl"; }
        }
        for (const cascade::usb::UsbId& id : cascade::source::rx888UsbIds()) {
            if (u.vid == id.vid && u.pid == id.pid) { r.family = "rx888"; }
        }
        b.unbound.push_back(std::move(r));
    }
    // SCAN_EVIDENCE: vendor installs, search paths, modules - the order the section's tree draws them in.
    for (const cascade::source::VendorRoot& v : scanEvidence_.vendors) { b.evidence.push_back({1, v.name, v.root}); }
    for (const std::string& p : scanEvidence_.searchPaths) { b.evidence.push_back({2, std::string(), p}); }
    for (const std::string& m : scanEvidence_.modules) { b.evidence.push_back({3, std::string(), m}); }
    // THE SOUND CARD. The inputs as the last listing found them (ACTIVE: the entry the form's card is, by the same
    // matching the open uses), the rates that entry offers in the form's format, and the form itself - whole texts
    // in the LOCAL facts, the figures and flags in the list entry.
    const int at = cascade::source::matchSoundCard(soundCardDevices_, soundCard_.device, soundCard_.hostApi,
                                                   soundCard_.pickedFromList)
                       .at;
    for (std::size_t i = 0; i < soundCardDevices_.size(); ++i) {
        const cascade::source::SoundCardDevice& d = soundCardDevices_[i];
        b.soundCards.push_back({cascade::source::soundCardDeviceLabel(d), d.hostApi, static_cast<int>(i) == at});
    }
    if (at >= 0) {
        for (const cascade::source::SoundCardRate& r :
             cascade::source::soundCardRatesFor(soundCardDevices_[static_cast<std::size_t>(at)], soundCard_.format)) {
            b.soundCardRates.push_back({r.hz, r.exclusive, r.hz == soundCard_.cardRateHz});
        }
    }
    {
        ApiListBlock::SoundCardForm& f = b.soundCardForm;
        f.device = soundCard_.device;
        f.hostApi = soundCard_.hostApi;
        f.rateHz = soundCard_.cardRateHz;
        f.centreHz = soundCard_.iqCentreHz;
        f.channel = soundCard_.channel == 1 ? 1 : 0;
        f.iqStereo = soundCard_.format == cascade::source::SoundCardFormat::IqStereo;
        f.swapIq = soundCard_.swapIq;
        f.picked = soundCard_.pickedFromList;
    }
    fact("soundcard.device", soundCard_.device, true);
    fact("soundcard.hostApi", soundCard_.hostApi, true);
    // What the FORM's card would receive on the air - through the converter kept for that card (an I/Q card takes
    // none), "<lo Hz> <hi Hz>" to the digit each reads back by - the "Receives ... to ..." line's two figures.
    {
        const cascade::core::ConverterSetting stored = cascade::core::converterFor(
            converters_, resolveConverterKey(cascade::gui::soundCardConverterKey(soundCard_.device, soundCard_.hostApi)));
        const cascade::gui::SoundCardAirSpan span = cascade::gui::soundCardAirSpan(soundCard_, stored);
        char text[80];
        std::snprintf(text, sizeof(text), "%.17g %.17g", span.loHz, span.hiHz);
        fact("soundcard.span", text);
    }
}

// A PICTURE ARRIVED from a decoder's runner (pumpDecoderOutput, the pumping thread): it is moved in WHOLE behind a
// `const` pointer and given the next id, replacing the node's previous picture. Nothing writes it again, and nothing
// here is read from another thread - an interface reads the set syncPatchImages builds from these.
void Engine::takePatchImage(cascade::core::patch::NodeId node, cascade::core::HostImage&& img) {
    if (img.pixels.empty()) { return; }
    PatchImage& slot = patchImages_[node];
    slot.id = ++patchImageLastId_;
    const cascade::core::patch::Node* n = patchGraph_.find(node);
    slot.caption = n != nullptr ? n->name : img.plugin;
    slot.image = std::make_shared<const cascade::core::HostImage>(std::move(img));
    patchImagesDirty_ = true;
    if (std::find(patchImagesFresh_.begin(), patchImagesFresh_.end(), node) == patchImagesFresh_.end()) {
        patchImagesFresh_.push_back(node);
    }
}

// Once a pass, before PATCH_LIVE is taken: the pictures that belong to this graph, the set read_image serves, and the
// events that announce the pass's arrivals - in that order, so an interface that is told can read.
void Engine::syncPatchImages() {
    // A new patch document is a new set of nodes that may carry the old ones' ids: nothing of the old graph's is
    // shown on them.
    if (patchGraphEpoch_ != patchImagesEpoch_) {
        patchImagesEpoch_ = patchGraphEpoch_;
        if (!patchImages_.empty()) {
            patchImages_.clear();
            patchImagesDirty_ = true;
        }
    }
    // ...and a node the graph no longer holds takes its picture with it.
    for (auto it = patchImages_.begin(); it != patchImages_.end();) {
        if (patchGraph_.find(it->first) == nullptr) {
            it = patchImages_.erase(it);
            patchImagesDirty_ = true;
        } else {
            ++it;
        }
    }
    if (patchImagesDirty_) {
        auto set = std::make_shared<ApiImageSet>();
        set->entries.reserve(patchImages_.size());
        for (const auto& pic : patchImages_) {
            ApiImageSet::Entry e;
            e.node = pic.first;
            e.id = pic.second.id;
            e.caption = pic.second.caption;
            e.image = pic.second.image;
            set->entries.push_back(std::move(e));
        }
        apiImages_ = std::move(set);
        api_->setPatchImages(apiImages_);
        patchImagesDirty_ = false;
    }
    for (const cascade::core::patch::NodeId node : patchImagesFresh_) {
        const auto it = patchImages_.find(node);
        if (it != patchImages_.end()) { api_->patchImageArrived(node, it->second.id, it->second.caption); }
    }
    patchImagesFresh_.clear();
}

// PATCH_LIVE (API 0.3 8.12): what the running patch nodes are doing now, taken once a pass. The readings are first
// collected as numbers (patchLiveRaw_, whose room is kept) and fingerprinted with the text that can move without a
// number moving (a speaker's error); only when the fingerprint has moved is a block built, with the texts. A pass that
// finds the same readings builds nothing, allocates nothing and hands the host nothing.
void Engine::refreshPatchLive() {
    namespace pc = cascade::core::patch;
    std::vector<PatchLiveRaw>& raw = patchLiveRaw_;
    raw.clear();
    // A demodulator's squelch gate: the level it judges and whether it is open (the channel it listens to, on the radio
    // that channel is cut from). Keyed by the DEMOD node, which is the node whose face and inspector show it.
    for (const pc::Node& n : patchGraph_.nodes()) {
        if (n.kind != pc::NodeKind::Demod) { continue; }
        const pc::NodeId chan = cascade::gui::demodChannel(patchGraph_, n.id);
        if (chan == pc::kNoNode) { continue; }
        const auto r = patchRadios_.find(pc::radioOf(patchGraph_, chan));
        if (r == patchRadios_.end()) { continue; }
        float level = 0.0f;
        bool open = false;
        if (!r->second->runner().squelchState(chan, level, open)) { continue; }
        raw.push_back({n.id, 1, static_cast<double>(level), 0.0, open, nullptr});
    }
    // A speaker's output: its newest peak and how much it has written. Only its error is hashed with the figures: describe() changes once at most (a
    // sound device's gains "Playing on" when its stream starts) and is read again with the next figure that moves.
    for (const auto& d : patchDests_) {
        if (!d.second) { continue; }
        raw.push_back({d.first, 2, static_cast<double>(d.second->peak()), static_cast<double>(d.second->samples()), false,
                       d.second.get()});
    }
    // ...and a speaker whose output could not be made.
    for (const auto& e : patchDestError_) { raw.push_back({e.first, 5, 0.0, 0.0, false, &e.second}); }
    // A channel's level, measured off the spectrum of the radio it is cut from.
    for (const auto& ch : patchPlan_.channels) {
        const auto rs = patchSpectra_.find(ch.radio);
        const auto rr = patchRadios_.find(ch.radio);
        if (rs == patchSpectra_.end() || rr == patchRadios_.end()) { continue; }
        const pc::Level lv = pc::channelLevelDb(rs->second.db, rr->second->rateHz(), ch.offsetHz);
        if (lv.valid) { raw.push_back({ch.node, 3, static_cast<double>(lv.db), 0.0, false, nullptr}); }
    }
    // A running decoder's face: how many lines it has said (a decoder that has said none is "0 lines": it is running),
    // and its newest. One that refused to start has none.
    for (const auto& dp : patchPlan_.decoders) {
        if (std::find(patchRefused_.begin(), patchRefused_.end(), dp.node) != patchRefused_.end()) { continue; }
        const auto it = patchDecoderFaces_.find(dp.node);
        raw.push_back({dp.node, 4, it != patchDecoderFaces_.end() ? static_cast<double>(it->second.lines) : 0.0, 0.0,
                       false, it != patchDecoderFaces_.end() ? &it->second : nullptr});
    }
    // A picture decoder's newest picture (read_image takes the id): kept while the node is in the graph, so the row is
    // there with the patch stopped too. The id is its identity - a new picture is a new id - and `open` says the decoder
    // has finished it.
    for (const auto& pic : patchImages_) {
        raw.push_back({pic.first, 6, static_cast<double>(pic.second.id),
                       static_cast<double>(pic.second.image->pixels.size()), pic.second.image->complete, &pic.second});
    }
    Fingerprint f;
    for (const PatchLiveRaw& r : raw) {
        f.value(r.node);
        f.value(r.kind);
        f.value(r.v0);
        f.value(r.v1);
        f.value(r.open);
        if (r.kind == 2) { f.text(static_cast<const cascade::core::patch::AudioDest*>(r.ref)->error()); }
        if (r.kind == 5) { f.text(*static_cast<const std::string*>(r.ref)); }
        if (r.kind == 4 && r.ref != nullptr) { f.text(static_cast<const PatchDecoderFace*>(r.ref)->last); }
    }
    if (apiLive_ != nullptr && apiLive_->fingerprint == f.h) { return; }
    auto b = std::make_shared<ApiLiveBlock>();
    b->fingerprint = f.h;
    b->entries.reserve(raw.size());
    for (const PatchLiveRaw& r : raw) {
        ApiLiveBlock::Entry e;
        e.node = r.node;
        e.kind = r.kind;
        e.v0 = r.v0;
        e.v1 = r.v1;
        e.open = r.open;
        if (r.kind == 2) {
            const auto* d = static_cast<const cascade::core::patch::AudioDest*>(r.ref);
            e.name = d->describe();
            e.detail = d->error();
        } else if (r.kind == 5) {
            e.detail = *static_cast<const std::string*>(r.ref);
        } else if (r.kind == 4 && r.ref != nullptr) {
            e.detail = static_cast<const PatchDecoderFace*>(r.ref)->last;
            e.priv = static_cast<const PatchDecoderFace*>(r.ref)->privateData;
        } else if (r.kind == 6) {
            e.name = static_cast<const PatchImage*>(r.ref)->caption;
        }
        b->entries.push_back(std::move(e));
    }
    apiLive_ = std::move(b);
    api_->setPatchLive(apiLive_);
}

// AIRBAND_CHANNELS (API 0.3 9.6, stub campaign B6): the channels the Airband monitor plays, taken once a pass. The readings are fingerprinted as
// numbers - a level to half a decibel, the heard time to a tenth of a second, so the block is not rebuilt for a wobble nobody can see - and only
// when the fingerprint has moved is a block built, with the names. A pass that finds the same readings builds nothing, allocates nothing and hands
// the host nothing. Empty while the monitor is not listening.
void Engine::refreshAirbandLive() {
    const cascade::core::AirbandBlock* onAir =
        (airbandListening_ && airbandTuned_ && airbandBlock_ < airbandBlocks_.size()) ? &airbandBlocks_[airbandBlock_] : nullptr;
    const auto inBlock = [onAir](std::size_t i) {
        return onAir != nullptr && std::find(onAir->members.begin(), onAir->members.end(), i) != onAir->members.end();
    };
    const std::size_t n = airbandListening_ ? airbandChans_.size() : 0u;
    Fingerprint f;
    f.value(n);
    for (std::size_t i = 0; i < n; ++i) {
        const AirbandChan& c = airbandChans_[i];
        f.value(c.freqHz);
        f.value(c.bandwidthHz);
        f.value(c.open);
        f.value(inBlock(i));
        f.value(static_cast<long long>(std::lround(static_cast<double>(c.levelDb) * 2.0)));
        f.value(static_cast<long long>(std::llround(c.pendingHeardS * 10.0)));
        f.value(c.rowId);
    }
    if (apiAirband_ != nullptr && apiAirband_->fingerprint == f.h) { return; }
    auto b = std::make_shared<ApiAirbandBlock>();
    b->fingerprint = f.h;
    b->entries.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        const AirbandChan& c = airbandChans_[i];
        ApiAirbandBlock::Entry e;
        e.id = static_cast<std::uint64_t>(i) + 1u;
        e.name = c.name;
        e.freqHz = c.freqHz;
        e.bandwidthHz = c.bandwidthHz;
        e.levelDb = static_cast<double>(c.levelDb);
        e.heardS = c.pendingHeardS;
        e.open = c.open;
        e.onAir = inBlock(i);
        b->entries.push_back(std::move(e));
    }
    apiAirband_ = std::move(b);
    api_->setAirbandLive(apiAirband_);
}

// WHICH RUNNING I/Q DECODERS ARE BEING DENIED PART OF THE STREAM (engine.hpp, core/iq_loss_watch.hpp). Every half second at most: each radio's runner answers
// from its bounded publish read (never longer than the reads the pass already makes, and never the DSP thread's lock for good), and the judgement is a
// plain function of the counts and the time. No thread, no timer: the pass is the clock.
void Engine::refreshIqLoss() {
    const auto now = std::chrono::steady_clock::now();
    if (iqLossAt_.time_since_epoch().count() != 0 && now - iqLossAt_ < std::chrono::milliseconds(500)) { return; }
    iqLossAt_ = now;
    const double nowS = std::chrono::duration<double>(now.time_since_epoch()).count();
    bool changed = false;
    std::vector<cascade::core::IqShedRow> rows;
    for (std::size_t slot = 0; slot < kMaxReceivers; ++slot) {
        double rateHz = 0.0;
        rows.clear();
        if (slot == 0u || radioRunners_[slot]) { runnerOf(slot).publishIqShed(rows, rateHz); }
        changed = iqLoss_[slot].sample(nowS, rateHz, rows) || changed;
    }
    if (!changed) { return; }
    std::string text;
    for (const auto& w : iqLoss_) {
        const std::string t = w.text();
        if (t.empty()) { continue; }
        if (!text.empty()) { text += '\n'; }
        text += t;
    }
    iqLossText_ = std::move(text);
}

// Once a pass, on the pumping thread, before the state is published: a new
// block for the table when anything in it changed. Returns the fingerprint
// the publish carries into listSeq.
std::uint64_t Engine::publishApiLists() {
    // A change made to the patch graph since it was last looked at (the runtime's own, a command applied after
    // pumpPatch) is a version before it is published (API 0.3 8.12).
    syncPatchGraphVersion();
    syncPatchImages();
    refreshPatchLive();
    refreshAirbandLive();
    refreshIqLoss();
    companionStates_.tick(catalog_, pluginDir_);   // collects / starts the worker that reads the companion shelf's files; never blocks
    const std::uint64_t fp = apiListsFingerprint();
    if (apiLists_ == nullptr || apiLists_->fingerprint != fp) {
        apiLists_ = buildApiLists(fp);
        api_->setLists(apiLists_);
    }
    // The decoder-output backlog goes to the host's own fixed ring (no block
    // rebuild per line). Its count does NOT move listSeq (API 0.3 8.7, D3): a busy decoder (ADS-B, tens of
    // lines a second) would otherwise move it once a line and make every interface re-read every list it
    // keeps, once a line. The count is a measurement, decoderLinesTotal, which an interface that wants the
    // backlog watches.
    api_->takeDecoderLines(decoderLog_, decoderLinesTotal_);
    return fp;
}

}  // namespace cascade::engine
