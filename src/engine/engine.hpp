// engine.hpp - THE RECEIVER'S ENGINE: its state and, from stage 3a on, its
// machinery, moved out of the window (engine extraction stage 3a; the plan is
// docs/ENGINE-EXTRACTION.md in the foxsdr-api repository, the record of this
// stage docs/engine-stage3.md).
//
// WHAT IT OWNS. The Pipeline, the open radio and the workers that open and
// scan radios, the recorders, the transmitter, the plugin host, runner and
// host services, the patch page's runtime and its radios, the scanner, the
// bookmarks, the receiver part of the configuration, the telemetry sender,
// and the one receiver snapshot every reader answers from. The window
// (gui::AppWindow) holds a reference to one and asks it; the window keeps
// what is drawn and how.
//
// THE LINE IS ENFORCED, NOT REMEMBERED: this file and everything in
// src/engine compile into cascade_engine, which may not include a gui/
// header, imgui, GLFW or OpenGL (checked at configure time and by
// cascade_engine_link_check).
//
// THREADING. Stage 3a changes none: everything here is still called on the
// GUI thread, exactly where the window called it before (the per-frame order
// is in docs/engine-stage3.md). Stage 3b moves it onto the engine's own
// control thread; every GUI-THREAD-ONLY note in the code below is a checklist
// item for that (docs/engine-stage3.md lists them).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_ENGINE_ENGINE_HPP
#define CASCADE_ENGINE_ENGINE_HPP

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core/sys_device_watch.hpp"
#include "core/macros.hpp"
#include "core/schedule.hpp"
#include "core/airband_monitor.hpp"
#include "core/airspy_settings.hpp"
#include "core/decoder_wrap.hpp"
#include "core/app_commands.hpp"
#include "core/tx_program_guard.hpp"
#include "core/band_plan.hpp"
#include "core/config.hpp"
#include "core/freq_import.hpp"
#include "core/freq_manager.hpp"
#include "core/gps_reader.hpp"
#include "core/hang_watchdog.hpp"
#include "source/hpsdr_netsearch.hpp"   // lane F2: the network search for openHPSDR radios
#include "core/noise_floor_tracker.hpp"
#include "core/patch_graph.hpp"
#include "core/patch_plan.hpp"
#include "core/patch_radio.hpp"
#include "core/radio_setup.hpp"   // lane VM1: VmwareHold, UsbBusDevice
#include "core/patch_recordings.hpp"
#include "core/consent_file.hpp"
#include "core/patch_runner.hpp"
#include "core/pipeline.hpp"
#include "core/smeter_cal.hpp"
#include "core/ppm_correction.hpp"
#include "core/phase_clock.hpp"
#include "core/freq_markers.hpp"
#include "core/background_saver.hpp"
#include "core/record_finish.hpp"
#include "engine/record_start.hpp"
#include "core/plugin_cleanup.hpp"
#include "core/plugin_directive.hpp"
#include "core/plugin_dir_signature.hpp"
#include "core/plugin_fault.hpp"
#include "core/plugin_marker.hpp"
#include "core/plugin_reload_phases.hpp"
#include "core/plugin_host.hpp"
#include "core/plugin_repo.hpp"
#include "core/companion_state_cache.hpp"   // the shelf's companion states, read off the pass
#include "core/plugin_pressure.hpp"
#include "core/plugin_runner.hpp"
#include "core/plugin_run.hpp"
#include "core/plugin_ui.hpp"
#include "core/receiver_snapshot.hpp"
#include "core/recorder.hpp"
#include "core/retune_coalescer.hpp"
#include "core/scanner.hpp"
#include "core/diag_history.hpp"
#include "core/foreign_modules.hpp"
#include "core/exit_cause.hpp"
#include "core/health_events.hpp"
#include "core/telemetry.hpp"
#include "core/radio_reporter.hpp"
#include "core/session_env.hpp"
#include "core/transmitter.hpp"
#include "core/audio_open.hpp"
#include "core/bias_tee.hpp"
#include "core/device_scan_plan.hpp"
#include "engine/device_ledger.hpp"
#include "engine/engine_host.hpp"
#include "engine/engine_types.hpp"
#include "engine/wire_c.hpp"   // wire-c
#include "engine/fox_engine_api.hpp"
#include "engine/server_host.hpp"
#include "engine/pass_stats.hpp"
#include "engine/receiver.hpp"
#include "core/running_view.hpp"
#include "core/source_fallback.hpp"
#include "engine/saved_radio_retry.hpp"
#include "core/tune_control.hpp"
#include "source/airspy_source.hpp"
#include "source/airspyhf_source.hpp"
#include "source/aor_source.hpp"
#include "source/hackrf_source.hpp"
#include "source/hydrasdr_source.hpp"
#include "source/iq_file_source.hpp"
#include "source/mirisdr_source.hpp"
#include "source/pluto_source.hpp"
#include "source/pluto_tx.hpp"
#include "source/rtlsdr_source.hpp"
#include "source/rtl_tcp_source.hpp"
#include "source/rx888_source.hpp"
#include "source/sdrplay_source.hpp"
#include "source/soapy_source.hpp"
#include "source/soundcard_source.hpp"
#include "usb/bounded_enumeration.hpp"
#include "usb/usb_device.hpp"

// The window's tests are named, never included: the engine does not depend on them. (The window itself reaches the engine only through the
// engine API's table - and, in a bounded run, the two hooks its host installs, core/bounded_hooks.hpp - since shell retirement R9; before it, through
// the shell, a narrow door header, since the fence, stage 4 step 5; the shell was deleted in R10.)
namespace cascade::gui {
struct AppWindowTestAccess;
}  // namespace cascade::gui

namespace cascade::engine {

class BoundedHost;   // engine/host_measure.cpp: a bounded run's stepping and measurement, the host's (shell retirement R9)

// The vocabulary the engine shares with its front end (ControlThreadOptions, PassPart, TrackFeedInfo, TrackFeed, BasemapFacts, FrontEndFacts,
// PluginUiReport, EngineStatusText) moved to the shell header with the fence (engine extraction stage 4, step 5), and out of it in R10: the ones the window needs are
// core/ data (engine_vocab.hpp, status_text.hpp, pass_part.hpp, plugin_ui_port.hpp), the ones only the engine speaks are engine/engine_types.hpp. All are named in
// namespace cascade::engine still.

// WHAT THE TABLE'S HOST TELLS THE ENGINE ABOUT THE SESSION THAT HOLDS THE ARMING WINDOW (stub campaign B13, engine_tx_plugin.cpp): the host is the only
// thing that knows a session's heartbeat, so the engine's plugin-key step is handed the answer once a drive (ApiHostImpl::txPass), never a session to look up.
// A window armed by a session lasts while that session is open on this machine, keeps its heartbeat and keeps saying its TRANSMIT page is on screen.
struct TxPluginLease {
    bool sessionPresent = false;   // the session that armed the window is open (not closed, not detached)
    bool sessionRemote = false;    // ...and a REMOTE session never holds a window (it cannot open one; this is the second lock)
    std::int64_t beatAgeMs = 0;    // milliseconds since that session's last heartbeat
};

// The engine's disk workers, behind an opaque pointer (stub campaign B19; engine_disk_state.hpp has the why).
struct EngineDiskWork;
struct EngineDiskWorkDeleter {
    void operator()(EngineDiskWork* p) const;   // engine_disk_work.cpp: the one file that sees the struct whole
};

// The function a front end installs to apply one plugin directive to the plugin UI it owns (Engine::setPluginUiApplier).
using PluginUiApplier = std::function<void(const cascade::core::PluginDirective&)>;
struct WireBState;   // wire-b: engine_wire_b.hpp
namespace wireb { struct SourceKind; struct StitchSettings; }   // wire-b: wire_b_sources.hpp

class WireA;   // wire-a (engine/wire_a.hpp)

class Engine {
public:
    // A HEADLESS ENGINE: its host is its own EngineHost, whose answers are
    // the defaults in engine_host.cpp (clocks from std::chrono, no views).
    Engine();
    // An engine held by a front end that answers the host's questions itself
    // (gui::AppWindow). `host` must outlive the engine.
    explicit Engine(EngineHost& host);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

private:
    // THE WINDOW IS NOT A FRIEND (stage 4, the fence), and since shell retirement R9 it has no door either: the one class here besides the table's
    // host and the tests' accessor that reaches the members below is the bounded run's HOST harness (engine/host_measure.cpp), which steps the pass
    // for the window and takes the measurement run's one step a frame over the pipeline.
    friend class BoundedHost;
    friend struct cascade::gui::AppWindowTestAccess;
    // The engine API's host (engine/fox_engine_api.cpp) applies commands
    // through applyCommand and reads the snapshot, the source generation and
    // the pipeline's spectrum slot - nothing else of this class.
    friend class ApiHostImpl;

    // WHO THIS ENGINE ASKS (engine_host.hpp). Declared first, so it is there
    // before anything that could ask it is built.
    EngineHost ownHost_;
    // A POINTER, NOT A REFERENCE, on purpose (engine/stage3b-pre, the Low
    // fallback-teardown item): ~Engine's fallback path (below) must be able
    // to REDIRECT every remaining host_ call to ownHost_ before it runs, and
    // a reference cannot be reseated. Everywhere else this reads exactly as
    // the reference did (host_->x instead of host_.x); the pointer is never
    // null after construction (the constructor takes it from a reference
    // parameter) and is never cleared.
    //
    // (It was RESEATED by Engine::setHost / resetHost from shell retirement R6 to R8, so that the window application could install itself as the
    // host after the service's restore; shell retirement R9, 2026-10-28, removed both: the engine's host is the one it was built with, for life - the
    // window's hang watchdog is paused by the window itself, around the stepped run's wait, AppWindow::stepPass. It stays a pointer for the
    // fallback teardown above.)
    EngineHost* host_;

    // THE RECEIVERS (engine/receiver.hpp): one radio each, kMaxReceivers slots, slot 0 always present and today's receiver. Declared before every
    // member that is one radio's, because the references of the same name below are bound to slot 0 when the engine is built.
    std::array<std::unique_ptr<Receiver>, kMaxReceivers> receivers_;
    // WHICH SLOTS HOLD A RECEIVER, bit i = slot i (multi-radio stage 3). Slot 0 always does. The engine API host reads it from the thread that submits
    // a command, to answer at once whether a command's target names a radio (engine/radio_scope.hpp); the slots themselves are the pass's. One word, so
    // the engine's limit (kMaxReceivers) must fit in 32 bits - it does, with room (static_assert below).
    std::atomic<std::uint32_t> receiverMask_{1u};
    static_assert(kMaxReceivers <= 32, "receiverMask_ is one 32-bit word");
    // Whether the engine has a radio numbered `radio` (from 1; false for 0 and for any number past kMaxReceivers).
    bool receiverLive(std::uint32_t radio) const {
        return radio >= 1u && radio <= kMaxReceivers && ((receiverMask_.load(std::memory_order_acquire) >> (radio - 1u)) & 1u) != 0u;
    }
    // How many radios the engine has (fact.radio.count).
    std::size_t receiverCount() const;
    // The state word and the label of a radio for fact.radio.<n>.* (engine_api_lists.cpp).
    const char* radioStateWord(std::uint32_t radio);
    std::string radioLabel();
    // The source generation of radio `radio` (a live one): the guard that drops a command asked of a radio that has gone since.
    std::uint64_t receiverSourceGen(std::uint32_t radio) const {
        std::shared_lock<std::shared_mutex> lk(receiverSlotsMutex_);
        return receivers_[radio - 1u] ? receivers_[radio - 1u]->sourceGen_.load() : 0u;
    }

    // THE RECEIVER AN ENGINE FUNCTION ACTS ON (multi-radio stage 4). Every function of the engine that touches "the radio" names it through rx(): the
    // receiver slot the calling thread has selected with a SlotScope, or slot 0 (the receiver every client has always used) when none is. The control
    // pass selects a slot for a command addressed to it (applyCommand), for each radio's own housekeeping (the per-radio polls) and for each radio's
    // publish. The selection is per THREAD and per ENGINE (a scope of another engine, or none, reads as slot 0), restored when the scope ends, and
    // never held across a thread: a worker that a slot starts carries its answer back in its own result (DeviceOpenResult), and the pass applies it
    // under that slot's scope. The same-named references in Engine (below) remain, bound to slot 0, for the friends and the tests that name them.
    inline static thread_local const Engine* tlsScopeEngine_ = nullptr;
    inline static thread_local std::size_t tlsScopeSlot_ = 0;
    Receiver& rx() const { return *receivers_[tlsScopeEngine_ == this ? tlsScopeSlot_ : 0u]; }
    // The slot the calling thread has selected on this engine (0 = the first radio).
    std::size_t scopedSlot() const { return tlsScopeEngine_ == this ? tlsScopeSlot_ : 0u; }
    class SlotScope {
    public:
        SlotScope(const Engine* e, std::size_t slot) : prevEngine_(tlsScopeEngine_), prevSlot_(tlsScopeSlot_) {
            tlsScopeEngine_ = e;
            tlsScopeSlot_ = slot;
        }
        ~SlotScope() {
            tlsScopeEngine_ = prevEngine_;
            tlsScopeSlot_ = prevSlot_;
        }
        SlotScope(const SlotScope&) = delete;
        SlotScope& operator=(const SlotScope&) = delete;
    private:
        const Engine* prevEngine_;
        std::size_t prevSlot_;
    };
    // A RADIO'S WORK: a SlotScope, plus - for a radio other than the first - the swap of the engine-wide mirrors that are one radio's (Receiver::*_wide_:
    // the Source list's selected row, the I/Q file's path, the two saved-config device spellings), so that what a command addressed to radio 3 writes there
    // is radio 3's and the first radio's are put back when the call ends. Not nested: a RadioWork inside another on the same engine only moves the slot.
    class RadioWork {
    public:
        RadioWork(Engine& e, std::size_t slot) : e_(e), scope_(&e, slot), slot_(slot) {
            if (slot_ != 0u && !tlsWorkSwapped_) {
                swap();
                tlsWorkSwapped_ = true;
                swapped_ = true;
            }
        }
        ~RadioWork() {
            if (swapped_) {
                swap();
                tlsWorkSwapped_ = false;
            }
        }
        RadioWork(const RadioWork&) = delete;
        RadioWork& operator=(const RadioWork&) = delete;
    private:
        void swap() {
            Receiver& r = *e_.receivers_[slot_];
            std::swap(e_.sourceSel_, r.sourceSel_wide_);
            std::swap(e_.iqOpenPath_, r.iqOpenPath_wide_);
            std::swap(e_.cfgSoapyArgs_, r.cfgSoapyArgs_wide_);
            std::swap(e_.cfgNativeArgs_, r.cfgNativeArgs_wide_);
            std::swap(e_.biasTeePanel_, r.biasTeePanel_wide_);
            std::swap(e_.manualGainsBeforeAgc_, r.manualGainsBeforeAgc_wide_);
            std::swap(e_.ppmRadioApplied_, r.ppmRadioApplied_wide_);
        }
        Engine& e_;
        SlotScope scope_;
        std::size_t slot_;
        bool swapped_ = false;
    };
    inline static thread_local bool tlsWorkSwapped_ = false;

    // WHO A COMMAND WITH NO TARGET IS FOR (set by the API host for the length of one apply: the sending session's focus, or the number it resolved), read by
    // applyCommand when no RadioWork is active. 1 = the first radio, which is what a command with no session (the window's queue, a test's direct call) means.
    std::uint32_t commandFocus_ = 1;
    // A lock for the readers that are NOT the pass (the API host's threads) of a slot other than the first: held shared while they touch receivers_[n] and
    // exclusively by the pass only for the instant a slot is put in or taken out (the Receiver itself is built before and destroyed after, outside it).
    mutable std::shared_mutex receiverSlotsMutex_;
    // The radio a SCANNER_RUN last started the one scanner on (slot index): the scanner's frame, its tunes and its flag belong to that radio.
    std::size_t scannerSlot_ = 0;
    // The lists fingerprint of the last publish of the first radio's state, which every other radio's state carries (the lists are the engine's, one set).
    std::uint64_t lastListsFingerprint_ = 0;
    // The solo rule: the radio number that is heard alone (0 = none: every radio plays by its own route and mute). Pass thread only.
    std::uint32_t soloRadio_ = 0;

    // Runs `f` once for each radio there is, in slot order, each under its own RadioWork (the teardown and the shutdown steps, which are every radio's).
    template <class F>
    void forEachReceiver(F&& f) {
        for (std::size_t slot = 0; slot < kMaxReceivers; ++slot) {
            if (!receivers_[slot]) { continue; }
            RadioWork w(*this, slot);
            f();
        }
    }
    // --- PLUGINS PER RADIO (stage 6; engine_plugin_radio.cpp) ---
    // The runner of radio `slot`+1 (slot 0: pluginRunner_); a slot with no runner reads as the first radio's. runner() is the scoped radio's.
    cascade::core::PluginRunner& runnerOf(std::size_t slot) { return (slot == 0u || slot >= kMaxReceivers || !radioRunners_[slot]) ? pluginRunner_ : *radioRunners_[slot]; }
    const cascade::core::PluginRunner& runnerOf(std::size_t slot) const { return (slot == 0u || slot >= kMaxReceivers || !radioRunners_[slot]) ? pluginRunner_ : *radioRunners_[slot]; }
    cascade::core::PluginRunner& runner() { return runnerOf(scopedSlot()); }
    template <class F>
    void forEachRunner(F&& f) {
        f(pluginRunner_);
        for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
            if (radioRunners_[slot]) { f(*radioRunners_[slot]); }
        }
    }
    template <class F>
    void forEachRunner(F&& f) const {
        f(pluginRunner_);
        for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
            if (radioRunners_[slot]) { f(*radioRunners_[slot]); }
        }
    }
    bool anyExtraRunner() const {
        for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
            if (radioRunners_[slot]) { return true; }
        }
        return false;
    }
    // THE RADIO A PLUGIN RUNS ON (by module file name or plugin id): its saved choice if that radio is open, else radio 1. A plugin that transmits (CASCADE_CAP_TX_AUDIO)
    // always runs on radio 1: the transmitter's audio ring has one writer, and the transmitter follows radio 1's frequency (see transmitRadioSlot).
    std::uint32_t radioOfPlugin(const std::string& moduleKeyOrId) const;
    // The loaded plugins that run on radio `slot`+1, in load order (what that radio's runner is built from).
    std::vector<cascade::core::LoadedPlugin> pluginsOnRadio(std::size_t slot) const;
    // Rebuilds the decoders of ONE radio against its own source (the rate and the centre it has now) and attaches its runner to its pipeline; detaches and clears them
    // while the patch runs (the receiver's decoders stand down then, for every radio).
    void rebuildRunnerOf(std::size_t slot);
    void rebuildAllRunners();
    // Makes radio `slot`+1's runner when the radio is added; destroys it (and puts every plugin that ran on the radio back on radio 1, stopped) when it is removed.
    void createRadioRunner(std::size_t slot);
    void destroyRadioRunner(std::size_t slot);
    // PLUGIN_RADIO: moves a plugin to a radio. False with `why` when it cannot be (no such radio, a plugin that transmits).
    bool movePluginToRadio(const std::string& moduleKey, std::uint32_t radio, std::string& why);
    FoxCommandResult pluginRadioOp(const FoxCommand& c, const std::string& text, FoxCommandResult res);
    // Anywhere: whether any runner is feeding the plugin; stops the plugin on every runner; the first plugin that holds the speakers; every runner's status rows.
    bool pluginFeedingAnywhere(const std::string& moduleKey) const;
    void stopPluginEverywhere(const std::string& moduleKey);
    std::string playingPluginKeyAnywhere() const;
    std::vector<cascade::core::DecoderStatus> allDecoderStatus() const;
    // The publish's two: the rows and their number as publish can have them without waiting on a module (PluginRunner::publishStatus), and the number is of
    // those rows. The list fingerprint hashes runnersStatusGeneration(), which is the publish one.
    std::vector<cascade::core::DecoderStatus> publishDecoderStatus() const;
    std::uint64_t runnersStatusGeneration() const;
    // The pictures of every runner in one accumulator (the image feed's poll): exactly the first runner's own with no other radio.
    void pollAllImages(std::vector<cascade::core::HostImage>& out);
    std::array<std::vector<cascade::core::HostImage>, kMaxReceivers> imageAcc_;
    // The module keys fed on ANY radio (the plugin lists' matched and fed), and the scoped radio's when it is not the first.
    std::vector<std::string> feedingKeysAll_;
    std::vector<std::string> feedingKeysExtraScratch_;
    const std::vector<std::string>& feedingKeysForLists() const { return anyExtraRunner() ? feedingKeysAll_ : feedingKeysScratch_; }
    // The four lists that describe one radio, for radios 2 to 8 (read_radio_list), made with the rest of the list block.
    void buildRadioLists(ApiListBlock& b);
    // THE RADIO THE TRANSMITTER FOLLOWS (slot index): the radio whose device is the transmitter's own (the Pluto), else the first. A Pluto cannot be opened as a second radio
    // in this build (its panel selects and does not connect), so this answers 0 unless a test says otherwise; it is the one place the question is asked.
    std::size_t transmitRadioSlot() const;
    // --- radios 2 to 8 (engine_radios.cpp) ---
    // RADIO_ADD / RADIO_REMOVE / RADIO_AUDIO / RADIO_SOLO, applied by applyCommand (res is the command's result so far; the answer is returned).
    void rememberAskedRadio(const std::string& key, const std::string& text);   // lane RF2: what an added radio is saved as while it is not yet (or never was) that radio
    FoxCommandResult radioAddOp(const FoxCommand& c, const std::string& text, FoxCommandResult res);
    FoxCommandResult radioRemoveOp(const FoxCommand& c, FoxCommandResult res);
    FoxCommandResult radioAudioOp(const FoxCommand& c, FoxCommandResult res);
    FoxCommandResult radioSoloOp(const FoxCommand& c, FoxCommandResult res);
    // Closes radio `slot` (index): stops it, ends its takes, lets go of its device, joins its threads. The slot is empty after.
    void removeReceiverSlot(std::size_t slot);
    // The housekeeping and the publish of every radio but the first, once a pass (the first radio's are the pass's own functions, unchanged).
    void pumpExtraReceivers();
    void publishExtraReceivers();
    // What the solo rule says each radio's sink does (AudioOut::setSilenced) and each radio's route (AudioOut::setRoute), from soloRadio_ and the routes.
    void applyAudioRoutes();
    // The slot's device-open poll (the tail of pollSourceAsync, which the first radio still runs from there).
    void pollDeviceOpen();
    // --- SAVED RADIOS (engine stage 5; engine_radio_saved.cpp) ---
    // The settings of radio `slot` (index 1..) as the file keeps them: read out of its Receiver and its *_wide_ fields, so it runs under the slot's RadioWork.
    cascade::core::SavedRadio savedRadioOf(std::size_t slot);
    // The saved settings of every radio but the first, in slot order (fillConfig assigns them to cfg.radios).
    std::vector<cascade::core::SavedRadio> savedRadios();
    // Restores cfg.radios through RADIO_ADD and the ordinary ops, in order (applyConfig, after the first radio). A radio that will not come back is reported by name
    // (the log, fact.radio.restore) and does not stop the others.
    void restoreSavedRadios(const cascade::core::AppConfig& cfg);
    // The device branch of a restore for a radio other than the first: opens `kind` with `args` on THIS thread, as the first radio's start-up restore does, under
    // the slot's RadioWork. A device that will not open leaves the radio on the generator, naming the device, and remembered for the next save.
    void restoreExtraRadioFile(const std::string& path, double rateHz, double centerHz);
    void restoreExtraRadioDevice(const std::string& kind, const std::string& args, double rateHz, const std::string& antenna, double centerHz);
    // WHICH RADIO EACH PLUGIN RUNS ON (stage 6; engine_plugin_radio.cpp): plugin id (pluginRunId) -> radio number 2..8. A plugin with no entry is on radio 1.
    std::map<std::string, int> pluginRadio_;
    // Takes cfg.pluginRadio as the file kept it (a plugin whose radio is not open is read as radio 1, in the log).
    void restorePluginRadios(const cascade::core::AppConfig& cfg);
    // The entry restoreSavedRadios is restoring, for the length of its RADIO_ADD: with it set, a device is opened with the start-up restore's synchronous open
    // (restoreExtraRadioDevice) and not with the scanned lists' worker.
    const cascade::core::SavedRadio* restoreEntry_ = nullptr;
    // What the last restore could not do, one sentence per radio ("" when it all came back): fact.radio.restore.
    std::vector<std::string> radioRestoreNotes_;
    // THE HIGHEST NUMBER OF RECEIVERS RUNNING AT ONCE this session (the usage report's radios_max), updated once a pass.
    std::uint32_t telemetryRadiosMax_ = 1;
    void telemetryNoteRadios();
    // The prefix a take's file name carries ("" for the first radio while it is the only one).
    std::string takePrefix(bool iq);
    // A radio's snapshot, taken under the slot lock so a reader on another thread never meets a slot being closed (null for a radio that is not there).
    std::shared_ptr<cascade::core::ReceiverSnapshot> snapshotOf(std::uint32_t radio) const;

    // NO DEFAULT MEMBER INITIALISERS, on purpose: GCC refuses them on a
    // nested struct used by an inline static member of the enclosing class
    // ("required before the end of its enclosing class"). testHooks_ below is
    // value-initialised, which makes both pointers null all the same.
    //
    // WHAT scanNative's HOOKED WALK RETURNS (testHooks_.nativeScanDetail): the rows, and the rest of what the real
    // walk leaves behind - the dongles present but not bound to WinUSB, the SDRplay API's advice and where it
    // looked, and whether an API row was found - so the Source section's sentences about them are reachable with
    // no USB walk and no SDRplay install (API 0.3 8.10).
    struct NativeScanResult {
        std::vector<cascade::source::NativeDeviceInfo> devices;
        std::vector<cascade::usb::UsbDeviceInfo> unbound;
        std::string sdrPlayAdvice;
        std::string sdrPlayApiDetail;
        bool sdrPlayRowsFound = false;
    };
    // WHAT THE SOAPYSDR RUNTIME SAYS ABOUT ITSELF, and what this process knows of earlier scans
    // (testHooks_.scanDiagnostics): the modules loaded, the vendor installs and the module search paths, and the
    // drivers whose scan child died this session. The real answers cross into SoapySDR.dll (the first call edits
    // the process's environment and DLL search order), so a test must never reach them.
    struct ScanDiagnostics {
        std::vector<std::string> modules;
        std::vector<std::string> searchPaths;
        std::vector<cascade::source::VendorRoot> vendors;
        std::vector<std::string> faultedDrivers;
    };
    struct TestHooks {
        // Replaces core::readPluginDirSignature (the listing rescanPluginsIfChanged and the scan's own signature take): a test that has to
        // change the folder between two listings, or make one fail.
        bool (*pluginDirSignature)(const std::string& dir, cascade::core::PluginDirSignature& out);
        // Replaces makeDeviceSource's construction when set: the "radio" a
        // worker or the restore opens is the test's own recording fake.
        std::unique_ptr<cascade::source::DeviceSource> (*makeDevice)(const std::string& kind);
        // Replaces scanNative's USB walk when set: the list it returns IS the
        // native device list, so no test ever enumerates the desk's radios.
        std::vector<cascade::source::NativeDeviceInfo> (*nativeScan)();
        // The same stand-in with the whole of a walk's result (API 0.3 8.10); wins over nativeScan when both are
        // set. Called with `out` empty; whatever it leaves there is the walk's answer (the Pluto row is added to
        // it, as a real walk adds it, unless the hook listed one).
        void (*nativeScanDetail)(NativeScanResult& out);
        // The slow-open banner's limit in milliseconds, for a test that cannot wait ten seconds; 0 is the product's (RadioOpLane::kOpenLimit).
        int openSlowLimitMs;
        // A SECOND source kind that settingsMayRunOffControlThread answers yes for: the tests of the lane and the banner with a fake of another driver. Never set in the
        // product, where SDRplay is the only one.
        const char* alsoOffControlThread;
        // Called on a radio's lane, before the driver call of a setting sent there: a test holds the worker back to act in the instants before it. Never set in the
        // product.
        void (*radioWorkStarting)();
        // Stands in for the SDRplay half of a native listing (source::enumerateSdrPlay); with nativeScan set, its rows are added to that list.
        std::vector<cascade::source::NativeDeviceInfo> (*sdrPlayList)();
        // Stands in for the four diagnostics a scan that found nothing reads (API 0.3 8.10). Set together with
        // soapyScan or alone; with soapyScan set and this null the engine reads NONE of them (a hermetic engine
        // never calls into the runtime).
        ScanDiagnostics (*scanDiagnostics)();
        // Replaces PortAudio for the Source section's SOUND CARD when set:
        // the list scanSoundCards asks for and every backend an open makes
        // (tests/test_soundcard_app_paths.cpp), so no test lists or opens
        // the desk's audio inputs.
        std::shared_ptr<cascade::source::SoundCardBackend> (*soundCardBackend)();
        // Replaces PluginHost::defaultPluginDir() in rescanPlugins when set:
        // tests/test_apply_command.cpp loads its fixture plugin from its own
        // scratch directory, never from beside the test binaries, where every
        // other test that builds an AppWindow would load it too.
        std::string (*pluginDir)();
        // Replaces SoapySource::enumerate on scanSoapy's worker when set: the
        // device-scan commands are applied in tests without a vendor probe
        // ever touching the desk's radios (it opens and resets what it finds).
        std::vector<cascade::source::SoapyDeviceInfo> (*soapyScan)();
        // Called at the top of patchPublishSets when set, with the graph the
        // sets are about to be built from: tests/test_patch_graph_draft_input
        // checks that a node dragged THIS frame is already there.
        void (*patchPublishing)(const cascade::core::patch::Graph& graph);
        // Replaces the serial-port walk FOXAPI_OP_SCAN_SERIAL_PORTS makes when set (the registry on Windows, /dev on
        // Linux): a window test asks for the machine's ports and must get the ones it names, not the desk's.
        std::vector<std::string> (*serialPorts)();
        // Called on the unloading thread at the last moment before the modules are unmapped (detachAndUnloadPlugins), when
        // the interface has acknowledged its release: the instrumented fixture module counts the instances still alive there
        // (tests/test_plugin_unload_handshake.cpp). Never set in the product.
        void (*pluginsAboutToUnmap)();
        // Called in the pass between the state's publish and the status lines' (pumpPublish): a test that holds the pass there proves a
        // reader that takes the status lines and THEN the state never sees lines from a later pass than the state (the pump move's
        // step P4, the survey's 1.6 C). Never set in the product.
        void (*betweenPublishes)();
        // Called by the free-running control loop at the instant a pass starts, on the control thread (tests/test_pass_control.cpp: the
        // floor between two passes' starts, and the lag from a submit to the pass it wakes, are read from it). Never set in the product.
        void (*passStarting)();
        // Replaces core::defaultPluginFileRemover() for every delete the store makes of a plugin file - the clean-up of old copies
        // (an update's own and the CLEAN UP key's), the queue the next start works through, and REMOVE FILE on an orphan: a test plays
        // Windows refusing a module another process has mapped (tests/test_plugin_cleanup_app.cpp). Stub campaign B3. Never set in the
        // product.
        bool (*pluginRemove)(const std::string& dir, const std::string& file, std::string& error);
        // Stands in for the USB bus read the radio scan makes to look for a device VMware holds (lane VM1, scanVmwareHold): the present devnodes this returns ARE the
        // bus. Left null, the scans that a test hooks (nativeScan, nativeScanDetail) read no bus at all - no test ever reads the desk's - and a real scan reads it.
        std::vector<cascade::core::radiosetup::UsbBusDevice> (*usbBus)();
        // Replaces the load the "computer is short" offer reads (lane TB1): fills the whole reading, returns true; false leaves the engine's own. How a test
        // makes the computer short without making it so. Never set in the product.
        bool (*pressureLoad)(cascade::core::PressureLoad& out);
    };
    // Set by the test before any AppWindow exists and never changed while one
    // does, so the worker threads that read makeDevice race with nothing.
    inline static TestHooks testHooks_{};
    // Once-a-second check that the output stream is still alive, reopening it
    // if it is not. See AudioOut::streamAlive() for what kills one; the short
    // version is that a dead sink is invisible from inside the app, so the
    // only fix is to keep asking.
    void pollAudioHealth();
    // Collects a finished asynchronous audio-device open. Called once per
    // frame, BEFORE pollAudioHealth: the watchdog must not judge a sink that
    // an open has just handed back.
    void pollAudioOpen();
    // The same collect for the microphone's gate (micOpen_). Once per frame,
    // whether or not the TX page is drawn, so an open that finishes while the
    // page is closed is still collected and its worker released.
    void pollMicOpen();
    // Asks for an output device through audioOpen_, and applies the result
    // immediately when the device answered inside the bound. `recovery` marks
    // a request the audio watchdog made rather than the user, so only those
    // are counted as recoveries. Returns true when the open completed here.
    bool requestAudioOpen(int deviceIndex, bool recovery, bool wait = true);   // wait=false: start the worker and return at once (the watchdog's re-open)
    // The GUI-thread half of an open, wherever it completed: republishes the
    // channel layout for the DSP thread, re-enumerates, and puts the Sinks
    // combo back on the device that is actually playing.
    void applyAudioOpenResult();
    // AN ADDED RADIO'S OWN OUTPUT (radioAddOp), on the selected radio: asked for on its worker and never waited for, and what its answer means.
    void openAddedRadioAudio(int deviceIndex, int tag);
    void applyAddedRadioOpen(const cascade::gui::AudioOpen::Result& r);
    // Takes every live plugin handle off the pipeline and the UI, in the one
    // order that is safe, then unmaps the modules. The ONLY way any code here
    // may call PluginHost::unloadAll() — see the note in its body.
    //
    // RETURNS WHETHER THE MODULES WERE UNMAPPED. False means the interface (which holds the plugin UI) did not acknowledge the
    // release within kPluginUiHandshake - it is not framing - and nothing was unmapped; the caller does not go on to touch the
    // files or scan, and the operation is retried (pluginUnloadOp_) when the interface frames again.
    // `phases`: the caller's clock (rescanPlugins), whose steps - decoders, patch, panels and map, unload - are lapped here; every caller's
    // steps are PUBLISHED (0.99.84: the watchdog's `reload-phase:`), the ones that ask for no clock get a publish-only one.
    bool detachAndUnloadPlugins(cascade::core::PhaseClock* phases = nullptr);
    // THE ONE WAY A DIRECTIVE IS DELIVERED (see setPluginUiApplier): posted, and applied inline where the calling thread is the
    // interface's (or there is none), otherwise waited for - bounded - with the control thread's watchdog paused. Returns whether
    // it was applied before this returned.
    bool deliverPluginDirective(cascade::core::PluginDirective d);
    std::atomic<std::uint64_t> pluginUiSilentPolls_{~std::uint64_t{0}};
    // WHAT THE PASS HAS SPENT WAITING FOR THE INTERFACE'S ACKNOWLEDGEMENT (the pump move's step P5: the handshake and the attach-ordering
    // soft wait now carry live traffic, and are measured): how many waits were made, their total and longest in microseconds, how many ran
    // out, and how many were skipped by the silence rule. Written by the pass, read by anyone.
    struct PluginUiWaitCounters {
        std::atomic<std::uint64_t> waits{0};
        std::atomic<std::uint64_t> totalUs{0};
        std::atomic<std::uint64_t> maxUs{0};
        std::atomic<std::uint64_t> timeouts{0};
        std::atomic<std::uint64_t> silenceSkips{0};
    };
    PluginUiWaitCounters pluginUiWait_;
    // An unload that was refused because the interface was not framing, retried at the next pass in which it has been
    // (pumpPlugins): what was being done, the file it named, and the interface's poll count when it failed.
    // (Also: THE SILENCE RULE of deliverPluginDirective - a wait that ran out records the interface's poll count, and no wait is made
    // again until that count has moved, so a window that hangs costs the pass ONE bound, not one per refresh.)
    enum class PluginUnloadOp { None, Rescan, Remove, RemoveBlocked };
    // (An atomic so a test on another thread may watch for the deferral; the pass is the only writer.)
    std::atomic<PluginUnloadOp> pluginUnloadOp_{PluginUnloadOp::None};
    std::string pluginUnloadFile_;
    std::uint64_t pluginUnloadPolls_ = 0;
    void deferPluginUnload(PluginUnloadOp op, const std::string& file);
    void retryPluginUnload();
    // The last refusal's module (PLUGINS' lastDenied), copied from the core only when it moved - a settled pass allocates nothing.
    std::string apiLastDenied_;
    std::uint64_t apiLastDeniedSeq_ = ~std::uint64_t{0};
    const std::string& lastDeniedNow();
    // The applier the front end installed (null: none), and the thread that installed it.
    mutable std::mutex pluginApplierMutex_;
    std::shared_ptr<const PluginUiApplier> pluginApplier_;
    std::atomic<std::thread::id> pluginGuiThread_{};
    // WHAT THE PLUGIN UI IS NOW TO HOLD (shell retirement R4; under pluginApplierMutex_, the lock the applier is read under, so a directive and an
    // attach are ordered one way or the other): the last rebuild directive with every life-only directive since folded in, empty after a release
    // and before the first scan. It is what a front end that attaches LATE (attachPluginUi) is replayed, so it misses no instrument. The records
    // in it point into module images; a release is always delivered before the modules are unmapped (detachAndUnloadPlugins), and delivering it
    // clears this, so a replay never carries a pointer into an unmapped module.
    std::optional<cascade::core::PluginDirective> pluginUiState_;
    void recordPluginUiStateLocked(const cascade::core::PluginDirective& d);
    // Runs one SoapySDR enumeration into soapyDevices_ and re-points the
    // combo selection at the active device by args (labels can repeat; a
    // device that vanished from the scan leaves sourceSel_ = -1 and the
    // preview falls back to the live source name). Called from the combo's
    // first open, from Refresh and from the web interface's scanDevices —
    // deliberately never from the constructor (see soapyDevices_ below for
    // why).
    //
    // NEVER WHILE A RADIO IS OPEN (0.90.1). The scan's child-process probe
    // opens and resets every dongle it finds - the streaming one included -
    // and the 0.90.0 field report (NESDR SMArt v5, 2026-09-09) is our next
    // control call dying twelve seconds after exactly that. While a device is
    // open the scan is deferred instead: the list stays as it is, the open
    // device is given a row if it has none, one diag line says why, and
    // soapyScanned_ is left false so the next draw after the radio closes
    // scans as before. The decision itself is gui::deviceScanAllowed.
    // userRefresh: the explicit Refresh (FOXAPI_OP_SCAN_DEVICES) - the only caller that lets a driver whose scan child crashed earlier be asked again.
    void scanSoapy(bool userRefresh = false);
    // True while scanSoapy() is refusing to run (see deviceScanAllowed): the
    // Refresh key is disabled with the reason as its caption. Read every
    // frame the Source section draws, so it is never stale.
    bool soapyScanGated() const;
    // The name a deferral names the open radio by - the sanitised model of
    // deviceArgs_, the label of an open in flight, or a radio this session
    // could not release.
    std::string soapyScanGateDevice() const;
    // What scanSoapy() would do right now (2026-09-23): a whole scan, one that
    // leaves the open radios' drivers out, or nothing - built from the
    // receiver's radio and every patch radio. See core/device_scan_plan.hpp.
    cascade::gui::SoapyScanPlan soapyScanPlan() const;
    // Combo-row click handler: 0 = generator, 1 = IQ file (panel only — the
    // pipeline switches on a successful Open), 2+i = soapyDevices_[i]
    // (opens immediately; on failure the combo selection is left unchanged).
    // A device row carries the receiver's air centre across to the radio it
    // opens (carriedAirCentre); `carryAirHz`, when given, is carried instead -
    // the patch page's hand-back, whose frequency belongs to the radio it
    // took, not to the generator standing in for it.
    void selectSource(int idx, std::optional<double> carryAirHz = std::nullopt);
    // The Pluto row's Open key: closes the radio in use and opens the board at
    // the address typed in plutoUri_, carrying the air frequency read BEFORE
    // the close. Its own member so the converter test can press it.
    void openPlutoFromBox();
    // ONCE A FRAME, and once more after the last frame: takes the fix the
    // reader accepted, if there is one, and hands it to applyReceiverPosition
    // - the only door a position enters by. The single-shot takeFix() is
    // what keeps a 60 Hz poll from re-applying it (and resetting the
    // coverage map) sixty times a second.
    void pollGpsReader();
    // WHAT "SET RX HERE" ACTUALLY DOES, as a function, because there are now
    // THREE ways to say where the antenna is: the toolbar's fields, the
    // satellites window's coordinate cells, and a click on that window's map
    // while SET FROM MAP CLICK is armed. Every one of them has to move every
    // page's home, tell the scope, discard the coverage accumulated from the
    // old origin and put the toolbar's fields back in step - and a second
    // hand-written copy would sooner or later do only some of that.
    //
    // The pair is REFUSED, not clamped, outside -90..90 / -180..180: a typo
    // must not be able to install a receiver at the pole and quietly make
    // every distance on the window wrong. Answers whether it applied.
    bool applyReceiverPosition(double latDeg, double lonDeg);
    // Tunes to a preset, sets the mode/bandwidth/device rate it asks for,
    // rebuilds the decoders against the new receiver state, and opens what
    // that plugin contributes. The ONLY callers are a button and the deferred
    // preset-bar/web-remote apply paths, each of which has already re-read
    // and re-validated `ps` from the plugin itself: a preset is a plugin
    // publishing where it listens, never a plugin retuning the radio — that
    // still needs the separate per-plugin permission.
    // `pin`: a preset PRESS pins the plugin to ALWAYS (the deliberate "run this", 0.99.73); the tune that merely OPENING a window does for
    // you (maybeAutoPresetOnShow) leaves the run state alone - the window wants the plugin while it is open, and that is all.
    void applyPluginPreset(const cascade::core::LoadedPlugin& p, const CascadePreset& ps, bool pin = true);
    // THE ONE ENUMERATION, used by drawPluginPresets, maybeAutoPreset,
    // rebuildMuteStates and the web status snapshot: walks `p`'s preset table
    // (capped at kMaxPresetsPerPlugin, exactly as every consumer has always
    // capped it) and keeps only what cascade::gui::presetIsValid accepts,
    // paired with the RAW index get() was called with — the index a deferred
    // apply must record, because it is not the same number as this preset's
    // position in the returned (filtered) vector. Empty when p.preset is
    // null. This is a real call into third-party code and must only be
    // called on a plugin-set change, never once per frame per window — see
    // muteStates_ and the long comment on rebuildMuteStates for why.
    std::vector<cascade::gui::IndexedPreset> validatedPresets(
        const cascade::core::LoadedPlugin& p) const;
    // validatedPresets for every fitted module, by its index in the host's records, ASKED OF THE MODULES ONCE for a set of them and kept (lane E28). The web
    // status is filled on every control pass and asked every module each time - 560 calls into third-party code a pass with 112 modules fitted, against the
    // rule above. Asked again when the set changes, after a rescan, and when the guard switches a module off or a person switches it on again. The control
    // thread's, like the pass.
    const std::vector<std::vector<cascade::gui::IndexedPreset>>& fittedPresets();
    std::vector<std::vector<cascade::gui::IndexedPreset>> fittedPresets_;
    std::uint64_t fittedPresetsKey_[3] = {0, 0, 0};   // the paths' hash, the rescans, the guard's switches
    bool fittedPresetsKnown_ = false;
    // Grants or revokes one plugin, updating both the live grant (the API core's, since the pump move's step P3) and the
    // persisted list. One function so the two can never disagree: a grant that
    // took effect but was not saved would come back revoked next launch.
    // `pluginKey` is a PluginUi::tuneKey() — the module file name, never the
    // display name, which the plugin itself chooses.
    void setPluginTuneAllowed(const std::string& pluginKey, bool allowed);
    // Pushes pluginTuneAllowed_ into the API core. Called before every plugin directive, because a release
    // (detachAndUnloadPlugins) drops the grants along with the live set — without this a rescan silently revoked
    // every permission the user had given.
    void applyPluginTuneGrants();

    // --- HOST API LEVEL 1 (0.99.31) - see core/plugin_api.hpp ---------------
    //
    // The SETTINGS grant, the level-1 twin of the tune grant: same keying,
    // same persistence, same re-application after every rebuild.
    void setPluginSettingsAllowed(const std::string& pluginKey, bool allowed);
    void applyPluginSettingsGrants();
    // ONCE A PASS, straight after pumpRemoteControls: applies what plugins
    // asked of the receiver (through pluginControlToCommand and applyCommand,
    // the code a click goes through), turns their log lines into decoder-output lines
    // and plate notices, folds their settings into the config, and collects
    // their marks. GUI thread - the only thread that may touch the receiver,
    // which is the whole reason plugin requests are queued. What plugins READ
    // is the one receiver snapshot publishReceiverState publishes later in the
    // same frame, before anything is drawn.
    void applyPluginApi();

public:
    // --- ONE CONTROL PATH (engine extraction, stage 1) ----------------------
    //
    // THE ONE PLACE THE RECEIVER'S STATE CHANGES. Every desktop widget, key
    // binding and gesture that changes the receiver, the web remote, CAT and
    // plugins all end here as a FoxCommand (the engine API's vocabulary,
    // third_party/foxsdr_api; app-internal extensions in
    // core/app_commands.hpp). docs/engine-stage1.md has the op table, the
    // rule for when a widget's command is queued and when it is applied at
    // once, and the line between receiver state and view state; tests/
    // the interface target cannot name this class (the fence denies every header of engine/), so a widget that
    // changes the receiver any other way does not compile. THE PUMPING THREAD ONLY - the engine's pass, which is the
    // control thread since the pump move's step P5 (the same rule every setter
    // it calls has always had: the window never calls it - it submits). `longText`
    // is the command's text when it did not fit
    // FoxCommand::text (a long path); empty otherwise.
    FoxCommandResult applyCommand(const FoxCommand& c, const std::string& longText = {});
private:
public:
    // Queue a command for the next pass's drain (any thread): the front end's
    // own seams use it (the window's widgets go through its engine API session).
    // It WAKES the control thread, so the command lands within a pass's time of
    // the submit and not a period's (the pump move's step P4).
    void submitCommand(const FoxCommand& c);
private:
public:
    void submitCommand(cascade::core::cmd::QueuedCommand q);
private:
public:
    void drainLocalCommands();
private:
    // Each queued command carries the sourceGen_ it was asked under. A
    // command addressed to THE RADIO (rate, gain, AGC, antenna, bias tee,
    // device switch) whose radio has since been closed or replaced is
    // dropped at the drain rather than landing on whatever is open now:
    // every assignment of device_ bumps sourceGen_, so an unchanged
    // generation means the very device the widget was drawn for
    // (docs/engine-stage1.md, "queued device commands").
    struct LocalCommand {
        cascade::core::cmd::QueuedCommand q;
        std::uint64_t sourceGen = 0;
    };
    // THE THREAD BOUNDARY (stage 3b, docs/engine-stage3.md section 10): a
    // front end submits from its own thread while the control side drains,
    // so the queue is behind its own lock - held for a push or a swap, never
    // while a command is applied.
    std::mutex localCommandsMutex_;
    std::vector<LocalCommand> localCommands_;
    // Every command a drain has taken, ever (tests; a diagnostic).
    std::atomic<std::uint64_t> localCommandsTaken_{0};
    std::size_t localCommandsQueuedForTest() {
        std::lock_guard<std::mutex> lk(localCommandsMutex_);
        return localCommands_.size();
    }

    // Helpers the commands call, each one the body a widget or a branch of
    // the old control-request path used to hold inline (so both paths now share it).
    // GUI thread, like applyCommand.
    bool startIqRecording();
    // THE I/Q FILE'S OPEN IS A WORKER'S (stub campaign B19; engine_disk_work.cpp): openIqFile asks, pollIqOpen (once a pass, pollDiskJobs) installs
    // what the worker opened - installOpenedIqFile is the body the synchronous open ran after its header was read.
    void openIqFile(const std::string& path, const std::string& rawArgs = std::string());   // rawArgs: the "file-raw:" id of a header-less file (core/raw_file_id.hpp; screen lane S3)
    void pollIqOpen();
    // For a radio added on a worker-opened source: when the open has ended without a device, the reason becomes the radio's refusal (engine_radios.cpp).
    void noteAsyncOpenEnded();
    void installOpenedIqFile(std::unique_ptr<cascade::source::IqFileSource> file, const std::string& path);
    void openPlutoAt(const std::string& args);
    // The rtl_tcp row's Open key (SELECT_SOURCE "open-rtltcp:rtltcp=<addr>"): the Pluto's recipe, step for step.
    void openRtlTcpAt(const std::string& args);
    void openRtlTcpFromBox();
    // A KiwiSDR receiver (audio only) as this radio's source: SELECT_SOURCE "open-kiwisdr:<host>[:<port>]" (kiwisdr_source.hpp).
    void openKiwiAt(const std::string& args);
    // A raw I/Q stream on a network socket (engine serial lane A, R5; engine_rawiq.cpp): SELECT_SOURCE "open-rawiq:[tcp://|udp://]host:port[?fmt=..&rate=..&freq=..&hdr=1]". The kiwisdr recipe.
    void openRawIqAt(const std::string& args);
    bool radioIsKiwi() const;
    void adoptKiwiRadio();
    // The pipeline's channel bandwidth for this radio: the user's, or wide open on a KiwiSDR radio.
    void applyChannelBandwidth();
    void tuneToBookmark(const cascade::core::Bookmark& b);
    std::uint64_t addBookmarkHere(const std::string& name, const std::string& group = std::string());  // the new bookmark's id
    cascade::core::Scanner::Params scannerParams() const;   // (the list mode's list too: scanTicked_)
    bool selectSourceById(const std::string& id);
    // HOW MANY LOADED MODULES ARE DECODERS AT ALL - the denominator under the
    // word DECODERS, and under the rail's fed-of-fitted chip.
    //
    // It is the RUNNER'S OWN TEST, not a new opinion: PluginRunner creates an
    // instance for a module that supplies a decoder, an I/Q decoder or an
    // image decoder table, and for nothing else (see its rebuild). Counting
    // every loaded module instead put a basemap and a track-info provider -
    // neither of which can ever be fed a signal - permanently in the
    // denominator of "of N installed, M not fed", so a perfectly healthy
    // receiver read as two decoders broken.
    std::size_t loadedDecoderCount() const;
    // HOW MANY OF THOSE ARE BEING FED - the numerator over the same
    // population, counted the same way: per MODULE, from
    // PluginRunner::isFeeding, which answers from the very status list the
    // fitted window's rows are drawn from.
    //
    // NOT PluginRunner::activeCount, which counts INSTANCES. A module may
    // declare both an audio decoder and an I/Q one and get an instance for
    // each, so an instance count over a module count is two populations in one
    // chip - and can read 3/2. It also does NOT test the receiver's run state:
    // "matched to the rate the pipeline is configured for" is a different
    // question from "the DSP threads are turning", and the callers that need
    // both check pipeline_.running() beside this, exactly as they always did.
    std::size_t fedDecoderCount() const;
    // Whether the user has stopped this plugin. `pluginKey` is a module file
    // name (cascade::core::pluginKey), the same identity the tune grant uses.
    bool pluginIsStopped(const std::string& pluginKey) const;

  public:
    void forgetQuietPage() { quietPageKey_.clear(); }   // the window that asked for it is gone

  private:
    // Whether the guard switched this plugin off this session, by run id (the pass's cache: no string is built, no lock is taken).
    bool pluginIsQuarantinedId(const std::string& runId) const;
    // The sentence for the Fitted modules row of a plugin that is switched off (empty when it is not).
    std::string pluginFaultSentence(const std::string& pluginKey) const;
    // ===== HOW EACH PLUGIN RUNS (stub campaign B2, 0.99.73; engine/engine_plugin_run.cpp, core/plugin_run.hpp) =====
    // AUTO (the default: runs while something uses it), ALWAYS (pinned) or STOPPED, kept by plugin id so an update of the module keeps it.
    // The `ById` forms take an id already reduced (the pass's hot path: no string is built).
    cascade::core::PluginRun pluginRunMode(const std::string& pluginKey) const;
    cascade::core::PluginRun pluginRunModeById(const std::string& id) const;
    // Whether the plugin has instances now (or, for a module with nothing to start, always): STOPPED never, ALWAYS always, AUTO while its
    // life says it is running - and always on a window-less host, which treats AUTO as pinned (see engine_plugin_run.cpp).
    bool pluginShouldRun(const cascade::core::LoadedPlugin& p) const;
    bool pluginShouldRunById(const cascade::core::LoadedPlugin& p, const std::string& id) const;
    // AUTO and asleep: nothing is using it, so it has no instance. Not stopped, not failing - the table's PLUGINS value[3] bit 2.
    bool pluginIsIdle(const std::string& pluginKey) const;
    std::size_t idleDecoderCount() const;
    std::vector<std::string> stoppedPluginIds() const;
    // Down into the runner (its stop and dormant sets) and the API core (the stop set); the plugin UI's copy rides the next directive.
    void pushPluginHoldSets();
    // The config's half: pluginRun in, and the old file-name stop list migrated into it (fillConfig writes them back).
    void restorePluginRun(const cascade::core::AppConfig& cfg);
    // ONE PLUGIN'S RUN STATE, applied: its instances (runner and plugin UI) started or stopped alone, nothing else rebuilt.
    void setPluginRun(const std::string& pluginKey, cascade::core::PluginRun mode);
    void postPluginLife();
    void startPluginInstances(const cascade::core::LoadedPlugin& p);
    void stopPluginInstances(const std::string& pluginKey);
    // FOXAPP_OP_PLUGIN_USE: the window's table of what it shows (replaces the last).
    void applyPluginUse(const std::string& text);
    // The signals that make `p` wanted, from the window's table and the engine's own state; and the pass's one step over every plugin.
    cascade::core::PluginUse pluginUseOf(const cascade::core::LoadedPlugin& p, const std::string& playingKey,
                                         std::size_t browserSessions) const;
    cascade::core::PluginUse pluginUseOfKeyed(const cascade::core::LoadedPlugin& p, const std::string& key, const std::string& id,
                                              const std::string& playingKey, std::size_t browserSessions) const;
    void updatePluginLifecycle();
    // Whether a front end (a window) has installed its plugin UI applier - or is KNOWN TO BE COMING (expectFrontEnd). False: nothing could ever
    // report a window, so the lifecycle treats AUTO as pinned.
    bool frontEndPresent() const { return frontEnd_.load(std::memory_order_acquire) || frontEndExpected_.load(std::memory_order_acquire); }
    // The basemap and track-info plugins chosen (first loaded, not stopped), or null.
    void chooseBasemapAndTrackInfo(const CascadeBasemapApi*& basemap, const CascadeTrackInfoApi*& trackInfo, std::string* basemapPlugin = nullptr,
                                   std::string* trackInfoPlugin = nullptr, const CascadeTrackPhotoApi** trackPhoto = nullptr) const;
    // Records a stop or a start WITHOUT rebuilding: updates the durable state
    // and pushes it into the runner and the UI half, so the next rebuild sees
    // it. Split from the button's action below because applyPluginPreset has
    // to start a plugin and then rebuild ONCE, having also moved the receiver.
    // A START is ALWAYS (pinned), a stop is STOPPED.
    void recordPluginStopped(const std::string& pluginKey, bool stopped);
    // The Stop/Start button's action: ONE plugin's instances are stopped or
    // started (setPluginRun), not a wholesale rebuild.
    void setPluginStopped(const std::string& pluginKey, bool stopped);
    // "WE WANT THE USER TO HAVE TO DO NOTHING" (the owner's words). Called
    // from setPluginStopped's own START branch only: looks the plugin back up
    // by key, and if it carries presets and the receiver is not already
    // sitting inside one of them (core/tune_control.hpp's
    // autoPresetIndexOnStart), applies the first exactly as if its own button
    // had been pressed. A no-op for a plugin with no preset table, and never
    // called on a stop or from config load — see the call site in
    // setPluginStopped and core::startupState for why neither reaches here.
    void maybeAutoPresetOnStart(const std::string& pluginKey);
    // THE SAME RULE, for the gesture the DECODE rail actually offers: opening
    // a plugin's own window. Since 0.79.1 a window is shown ONLY by a row's
    // click (never restored at start-up, never self-opened - PluginWindows
    // starts empty every launch and MapPage::open is cleared by
    // core::startupState), so that click is exactly as deliberate an "I want
    // this plugin now" as pressing START. Call ONLY when
    // cascade::gui::autoPresetTriggersOnWindowClick says this frame's click
    // just turned a window from hidden to shown - never on a click that hides
    // one. Shares its decision and apply path with maybeAutoPresetOnStart
    // through the private maybeAutoPreset() below; only the log line's verb
    // differs ("window opened" here, "started" there).
    void maybeAutoPresetOnShow(const std::string& pluginKey);
    // The body both of the above call: find the plugin by key, decide via
    // autoPresetIndexOnStart, apply through applyPluginPreset, and log with
    // `verb` standing in for what just happened ("started" / "window
    // opened"). `verb` is a string literal from the two call sites, never
    // plugin-supplied text.
    void maybeAutoPreset(const std::string& pluginKey, const char* verb, bool pin);
    // THE REVERSE OF cascade::core::pluginKey(): HostImage/HostPanel/
    // HostInstrument/MapPage all carry a plugin's DISPLAY name (LoadedPlugin::
    // name), the same identity drawPluginWindowRows and drawMapPageSections
    // build their window ids from - never the module FILE NAME
    // maybeAutoPresetOnShow needs to look the plugin back up by, the same
    // key setPluginStopped/recordPluginStopped use. Empty when no loaded
    // plugin answers to `displayName` (an unloaded or since-removed module),
    // which the two callers below treat as "nothing to auto-preset".
    std::string pluginKeyForDisplayName(const std::string& displayName) const;
    // The rows a STOP ALL key or DECODER_STOP_ALL judges: every loaded
    // decoder, with whether the user stopped it and whether it is fed.
    std::vector<cascade::gui::RunnableDecoder> runnableDecoders() const;
    // The user's own presets for one loaded plugin, in saved order (see
    // core/user_presets.hpp). Keyed by the version-stripped module id, so a
    // plugin update keeps them.
    std::vector<cascade::core::UserPreset> userPresetsForPlugin(
        const cascade::core::LoadedPlugin& p) const;

    // --- Audio mute while a data decoder is running (see plugin_ui.hpp) -------
    // The EFFECTIVE "mute audio while running" setting for one plugin: the
    // default its capabilities imply, flipped if the user has overridden it.
    bool pluginMutes(const cascade::core::LoadedPlugin& p) const;
    // The same with the plugin's key already in hand (the engine's cached one): the lists' fingerprint asks
    // for every plugin every pass and builds no string to do it.
    bool pluginMutesFor(const cascade::core::LoadedPlugin& p, const std::string& key) const;
    // Records the user's choice as an override of the capability default, so
    // ticking the box back to the default REMOVES the entry rather than
    // recording a second kind of "yes". Rebuilds the mute snapshot.
    void setPluginMutes(const cascade::core::LoadedPlugin& p, bool mutes);
    // Rebuilds muteStates_ from the loaded plugins: identity, running state,
    // effective setting, and the plugin's presets.
    //
    // A SNAPSHOT REBUILT ON CHANGE, not read per frame, because reading the
    // presets means CALLING the plugin - count() and get() are its own code -
    // and doing that once per plugin per frame to decide whether to be quiet
    // would put third-party code on the frame path for no gain. Presets are a
    // property of the plugin and not of a running instance (the ABI says so),
    // so they cannot change without a rescan.
    void rebuildMuteStates();
    // Once per frame: evaluate the policy against where the receiver actually
    // is, push the result into the pipeline, and arm the popup on the edge.
    void updateAudioMute();
    // Stops exactly the plugins named by `keys`, through the ordinary stop
    // path, in one rebuild. The caller passes the keys its own message named -
    // the banner passes mutedByKeys_, the popup passes what it captured - so a
    // button can never stop something other than what the words above it said.
    void stopMutingPlugins(const std::vector<std::string>& keys);
    // "ADS-B decoder", or "ADS-B decoder and AIS decoder", or a comma list.
    // One place, because the popup, the banner and the Sinks panel all have to
    // name the same plugins the same way.
    static std::string muteNameList(const std::vector<std::string>& names);
    std::string muteSubjectText() const;
    // Lane MU2: the holders named in mutedBy_ that have (ownSound) or have no sound of their own (a data decoder), as (module file, name) and as fact text.
    std::vector<std::pair<std::string, std::string>> muteHoldersOfKind(bool ownSound) const;
    std::string muteHolderLines(bool ownSound) const;
    bool muteHolderHasOwnSound(std::size_t i) const;   // the i-th holder of mutedBy_; allocates nothing (the lists' fingerprint asks it)
    // Opens or closes the transmit radio. THE CONNECT IS NOT ON THE CONTROL THREAD (freeze diagnosis P2): opening a Pluto is a TCP connect bounded
    // by iiod::kConnectWait per address plus the daemon's version and description replies, and repeated Open presses used to run back to back on the
    // pass past its watchdog. openTransmitRadio() starts the existing PlutoTx::open on a worker and returns; pollTransmitOpen() (the pass) publishes
    // the answer exactly as the synchronous code did (finishTransmitOpen). One open at a time: TX_OPEN while one is pending is refused as busy.
    void openTransmitRadio();
    void closeTransmitRadio();
    struct TransmitOpenResult {
        std::unique_ptr<cascade::source::IqSink> sink;   // opened and quiet, or null
        std::string error;                               // the sink's own lastError() when it is null
    };
    void pollTransmitOpen();
    void finishTransmitOpen(TransmitOpenResult r, const std::string& args);
    // Drops a pending open: its answer will not be applied and its worker is handed to a detached reaper (never waited for). Close, exit.
    void abandonTransmitOpen();
    std::future<TransmitOpenResult> txOpenFuture_;
    bool txOpenPending_ = false;
    // VEHICLE MODE'S RECEIVE-ONLY HOLD (FOXAPP_OP_RECEIVE_ONLY, CV1c). Engaging it ends every key; while true every way of keying is refused - the table's key and
    // arming branches (fox_engine_api.cpp) and TX_OPEN - so the rules the key drive writes from can grant none. Never saved. The control pass's thread only.
    bool receiveOnly_ = false;
    // THE TRY NUMBER OF AN UNATTENDED SELECT BEING APPLIED (FOXAPP_OP_UNATTENDED_SELECT), 0 otherwise; the open it launches carries it (DeviceOpenResult).
    int unattendedAttempt_ = 0;
    // THE SOURCES CHOSEN SINCE THE ENGINE STARTED (fact.source.picks, 0.99.119): every SELECT_SOURCE a person or their remote sends (an unattended re-select is not one),
    // a radio added by its id, a recording opened. First sound (core/first_sound.hpp) ends when anyone else chooses. The control pass's thread only.
    std::uint64_t sourcePicks_ = 0;
    std::string txOpenArgs_;                              // the address the pending open was asked for
    std::shared_ptr<std::atomic<bool>> txOpenAbandon_;    // raised when the answer is no longer wanted
    // Abandoned opens whose worker has not ended yet (shared with their reapers). TX_OPEN is refused while any is outstanding. PUBLISHED: fact.transmit.opening says
    // txOpenPending_ (both windows read it and do not offer Open again). Key requests and ARM are refused while txOpenPending_ (A KEY NEVER SURVIVES A TRANSMITTER CHANGE).
    std::shared_ptr<std::atomic<int>> txOpenEnding_ = std::make_shared<std::atomic<int>>(0);
    // Pushes the receiver's centre into the transmitter when SPLIT is off,
    // and nothing when it is on. Called once a frame.
    void followTransmitFrequency();
    // OUTSIDE PROGRAMS AND THE TRANSMITTER (lanes E20 and E20B; core/tx_program_guard.hpp). What of transmit is open or armed now, and the sentence the AI
    // assistant, or any other outside program, is refused with; "" when a change of theirs may be made. Control pass only.
    cascade::core::TxProgramState txProgramState();
    const char* assistantChangeRefusal();   // (a fixed sentence: asked every pass, nothing allocates)
    const char* outsideChangeRefusal();     // (the same)
    void noteAssistantTune(int radio, double hz);
    // A tune the engine made for an outside program: `who` is "WebSocket", "rtl_tcp", "CAT", "TCI", "web", "remote" or "plugin:<name>"; empty = the AI assistant.
    void noteOutsideTune(std::uint32_t radio, double hz, const std::string& who);
    // A command from outside that was applied: noted with where the dial is going when it is one that moves a frequency.
    void noteOutsideCommand(const FoxCommand& c, std::uint32_t radio, const std::string& who);
    // WHERE A SCAN AN OUTSIDE PROGRAM STARTED STOPPED (lane E44): its own steps are never noted, so the frequency it leaves is noted when it ends - by the engine at arm time or
    // by itself - with the starter's name, and the TRANSMIT page can say who set it.
    void noteOutsideScanEnd(const std::string& who);
    // WHERE THE TRANSMIT FREQUENCY CAME FROM. The last tune of an outside program's that the engine made, until any other tuning command replaces it. When
    // transmit goes from closed to open ("arm time") within kAssistantTuneFreshMs of it, and the transmit frequency is still that one, it is named: the
    // assistant's in assistantTxHz_ (fact.tx.assistant.hz), anyone else's in outsideTxHz_ and outsideTxBy_ (fact.tx.outside.hz, fact.tx.outside.by); the
    // TRANSMIT page says which. Polled once a pass, after followTransmitFrequency.
    static constexpr std::int64_t kAssistantTuneFreshMs = 60000;
    struct AssistantTune {
        bool valid = false;
        double hz = 0.0;
        std::uint32_t radio = 0;   // 1-based
        std::int64_t atMs = 0;     // steady clock
        std::string who;           // empty = the AI assistant
    };
    AssistantTune assistantTune_;
    std::uint64_t scanStartCount_ = 0;   // every command that starts a scan, whoever sent it (applyCommand): engine/fox_engine_api.cpp's outside-scan record
    std::int64_t txOpenedAtMs_ = 0;   // when transmit last went from closed to open (steady clock); 0 = it is closed
    double assistantTxHz_ = 0.0;      // the frequency it will transmit on, when the assistant set it; else 0
    double outsideTxHz_ = 0.0;        // the same when another outside program set it; else 0
    std::string outsideTxBy_;         // which, while outsideTxHz_ is not 0
    void pollAssistantTxNote();
    // THE TRANSMITTER FOLLOWS ONLY A DIAL THAT WAS ASKED FOR (lane E20B). The receive dial also moves with no command at all - the receiver's own server or
    // driver moves it (a SpyServer's synchronisation message), or another radio takes the receiver's place by itself. While transmit is open (armed, keyed or a
    // page, radio or consent open: core::txProgramOpen) the transmitter then STAYS on the last dial that was asked for. It follows again when the dial comes
    // back to it, when the radio comes back to what had been asked of it, or when the person at the window (or the transmit operator) tunes: a tune that sets
    // the centre, or one that names the frequency. A nudge relative to where the radio went does not count. Closed, wherever the radio is counts, and the
    // page is told if transmit opens soon after (who = "radio-server"). Watched every pass and before such a command; kept for the followed radio.
    struct TxDial {
        bool seen = false;
        std::size_t slot = 0;
        std::uint64_t binds = 0;
        bool sinkOpen = false;     // a transmit board was installed at the last look (lane E44): the followed radio changes with it (transmitRadioSlot), and that is not a radio arriving
        double goodHz = 0.0;       // the receive dial the transmitter follows: the last one that was asked for
        double movedHz = 0.0;      // while held: where the receiver is instead
        bool held = false;
        bool askedKnown = false;
        double askedRadioHz = 0.0;   // while held: what the radio had been asked for when it went
        bool commandPending = false;   // a tune of the person's or the operator's since the hold began, not yet judged
        std::uint64_t setsAtCommand = 0;
        double commandHz = -1.0;       // the frequency it named; < 0 = it named none
        std::int64_t pickedAtMs = 0;   // they chose a receive radio: the one that appears when its open is over is theirs
        bool pickLanded = false;       // ...and it is in place, but has not yet shown a frequency that was asked of it (lane E42): the pick waits for that, the transmitter stays put
        std::uint64_t pickBinds = 0;   // the radio that landed (view.binds()): a different one after it is nobody's choice
        bool choosing = false;         // that command is running now: nothing is judged half way through it
    };
    TxDial txDial_;
    static constexpr std::int64_t kTxDialPickFreshMs = 120000;   // (an open may take this long)
    void watchTransmitDial();
    void releaseTransmitDial(double dialHz, const cascade::source::ConverterView::CentreLook& look);   // follow it; under the followed radio's scope
    double transmitDialHz();                   // the receive dial the transmitter goes by; under the followed radio's scope
    bool sourceOpenPending();                  // a receive source is still opening for the radio in scope
    struct TxDialCommand {
        bool pick = false;
        std::int64_t pickedWas = 0;
        std::uint64_t sets = 0;
    };
    // Round every command of the person at the window or the transmit operator, on the thread that applies it.
    TxDialCommand transmitDialBeforeCommand(const FoxCommand& c);
    void transmitDialAfterCommand(const FoxCommand& c, std::uint32_t radio, const TxDialCommand& before, bool applied);
    // Moves decoded lines out of the runner into decoderLog_. Called from
    // drawUi unconditionally, because the runner's buffer is bounded and
    // draining only when the panel is visible would drop output silently.
    void pumpDecoderOutput();
    // PRIVATE PLUGINS (engine wiring W2; docs/PLUGIN-API.md "Private data"): the plugins whose descriptor carries CASCADE_FLAG_PRIVATE_DATA.
    // The set is rebuilt from the loaded list on the control pass (refreshPrivatePlugins) and READ FROM ANY THREAD (the image feed's worker
    // asks while it encodes): a shared immutable vector under a short lock, so a reload never changes what a reader holds.
    void refreshPrivatePlugins();
    bool pluginIsPrivate(const std::string& name) const;
    // Rebuilds every decoder instance against the CURRENT source rate and
    // centre frequency. Called after any source change, because both are
    // passed to a decoder's create() and cannot be changed afterwards.
    // allRadios false: a SOURCE CHANGE (the funnel of installSource/followInputRate): the decoders of the scoped radio alone are rebuilt against its new rate and centre; on an
    // added radio that is all (no plugin UI directive, no other radio's decoders touched), on the first radio the directive goes as it always did.
    void refreshPluginRunner(bool allRadios = true);
    // Band plan (optional program data) and plugins (optional user
    // installs) — both silently absent when their directory does not exist.
    void loadBandPlan();
    void rescanPlugins();
    // DURING AN ADD ALL / UPDATE ALL RUN each new module is loaded in the pass its install is taken up, one a pass, and listed by the run's
    // one rescan (PluginHost::stage), so that rescan is not one call the length of every load together.
    void loadArrivedPlugin(const std::string& path);
    // THE RESCAN A CATALOGUE FETCH MAKES ONLY WHEN THE FOLDER IS NOT WHAT THE LAST SCAN LEFT (0.99.63): the full rescan - every decoder
    // destroyed, every module unmapped and mapped again - for a fetch that changed no floor and no file would be a freeze for nothing.
    // pluginScanSig_ is the folder as the last scan saw it, trusted (pluginScanSigValid_) only when that scan ran to its end with nothing
    // refused for a reason outside the folder.
    void rescanPluginsIfChanged();
    cascade::core::PluginDirSignature pluginScanSig_;
    bool pluginScanSigValid_ = false;
    // The old copies the last scan found superseded (a file the scan turned off as an older build of another): what the store's clean-up key
    // offers, judged against that scan and no older one (core/plugin_cleanup.hpp).
    std::vector<cascade::core::SupersededPlugin> pluginOldCopies_;
    // Every tune that moves the SOURCE centre has to tell the pipeline, which
    // cannot see it: the RDS/stereo decoders must forget the old station.
    //
    // For a hardware (Soapy) source this is a REQUEST, paced through
    // retuneCoalescer_: bursts (one wheel notch per frame is 60-144 tunes a
    // second) collapse to at most one device call per ~50 ms, latest value
    // winning — the gesture that produced the most frequent 0.62.0 field
    // crash. A single tune still applies immediately. The generator and IQ
    // file sources apply immediately always (no USB to pace).
    //
    // isPluginPreset: true only from applyPluginPreset, and only so a
    // mismatch this retune produces (see noteTuneMismatch) can say the
    // PRESET needs a receiver that covers that band, rather than leaving an
    // unexplained tune. Every other caller takes the default.
    void retuneSourceHz(double centerHz, bool isPluginPreset = false);
    // The unpaced apply: setCenterFrequencyHz + decoder resets + readback.
    // Call directly only where the readback must be valid on return (the
    // carry-across on a fresh device open); everything else goes through
    // retuneSourceHz.
    void applyRetuneNow(double centerHz, bool isPluginPreset = false);
    void finishRetune(double centerHz, bool isPluginPreset, bool applied, double rateBeforeHz, const std::string& errBefore);
    // THE CENTRE THE USER HAS ASKED FOR (AIR): the source's readback, except while a retune is on the radio's lane (SDRplay), when it is the frequency that retune
    // is going to. At 0.99.117 a tune was over before anything else happened, so the two were one figure: what is saved, what a step starts from and what the next
    // radio is given all read this.
    double askedCentreHz();
    // CF3: what a command's answer says when the radio refuses; the gain control back on the radio's own figure; what follows an accepted gain write.
    static void refuseResult(FoxCommandResult& r, std::int32_t status, const char* why);
    void showDeviceGain(const std::string& stage);
    // MAY THIS SOURCE'S SETTINGS RUN OFF THE CONTROL THREAD? THE ONE CHOICE PER SOURCE (0.99.118; engine/engine_radio_ops.cpp). SDRplay yes; every other source no:
    // its setting calls run on the control thread as they did at 0.99.117, and it has no slow banner. A driver is added only once its setters have been checked
    // against the readbacks, the stop and the close this thread makes while one is out.
    static bool settingsMayRunOffControlThread(const std::string& sourceKind);
    // The scoped radio's answer: false with no radio open.
    bool radioLeavesControlThread() { return rx().device_ != nullptr && settingsMayRunOffControlThread(rx().sourceKind_); }
    // The open radio's rate, on its lane; `then` runs when it answers (before this returns when it does at once, which is what the answer says).
    // `needHz` (0.99.122): the rate the pressed plug-in's decoder requires, so that a radio with a fixed list is not left below it (core/preset_rate.hpp).
    bool radioSetRate(double hz, bool explicitRequest, std::function<void(bool ok, const std::string& note)> then, double needHz = 0.0);
    void showDeviceRate();
    void finishGainWrite(const std::string& stage, double asked, FoxCommandResult& out);
    // Frame-loop poll releasing a held retune once its interval has passed.
    void pollPendingRetune();
    // A SETTING SENT TO THE RADIO (CF3, engine/engine_radio_ops.cpp). For a source that may leave this thread (settingsMayRunOffControlThread) `call` is the only part
    // that runs off it: it may touch the radio and nothing of the engine's, and `done` runs here when the driver has answered - before radioCall returns for a healthy
    // radio, on a later pass (under the same radio's scope) for a slow one. For every other source `call` and `done` both run here, one after the other, before
    // radioCall returns, and nothing else of this struct is used.
    struct RadioCall {
        std::string key;                      // calls with one key replace each other while they wait
        const char* what = "setting change";  // for the banner and the report
        int control = -1;                     // a radioreport::Control, for the refusal the driver did not say; -1 says none
        std::function<bool(cascade::source::DeviceSource&)> call;
        // Further driver calls of the same change, made in order once `call` has succeeded and before `done` (RadioOpLane::Op::then: on the lane each one waits
        // for the service's answer to the one before). A step the radio turns down is dropped; `done` hears `call`'s answer.
        std::vector<std::function<bool(cascade::source::DeviceSource&)>> then;
        std::function<void(bool ok, const std::string& err, bool driverSaid)> done;
        // A refusal the driver did not say, for a call whose `done` will never run (the radio was left, or the change cancelled): only for a setting whose
        // report `done` makes. It may run on the radio's worker and must touch nothing of the engine's.
        std::function<void()> orphanedRefusal;
        // worker, ahead of `call`: reads what `undo` is to put back. Only for a call that is on the lane; a radio whose calls stay on this thread has no Cancel and is not asked.
        std::function<void(cascade::source::DeviceSource&)> remember;
        std::function<void(cascade::source::DeviceSource&)> undo;  // worker: put the last good setting back (Cancel)
        std::function<void()> undone;                             // here: show what the radio now has
    };
    bool radioCall(RadioCall c);  // true when `done` has already run
    void pollRadioOps();          // the scoped radio's lane and its slow open, once a pass
    // What follows a crystal correction sent to the radio on its lane (engine_ppm.cpp).
    void ppmApplyAnswered(bool ok, double ppm, const std::string& err, bool atInstall);
    // THE BANNER (CF3): what slot `slot`'s radio is slow at, if anything; the user's answer, for the scoped radio.
    struct SlowRadio {
        bool open = false;
        bool sdrplay = false;
        std::uint64_t serial = 0;
        std::string name;
        std::string what;
    };
    bool slowRadioOf(std::size_t slot, SlowRadio& out) const;
    std::uint64_t slowSerialOf(std::size_t slot) const;  // 0 = no banner; allocates nothing (the lists' fingerprint)
    std::int32_t radioSlowChoice(int choice, std::uint64_t serial);
    static std::chrono::milliseconds slowOpenLimit();
    void beginSlowOpenClock(const std::string& kind);
    void fileSlowReport(const std::string& driverKey, const std::string& what, long long waitedMs, cascade::core::RadioOpLane::Choice choice);
    // `keepCenterHz`: the air frequency to come back on, read BEFORE the radio was closed (after it the generator is what answers).
    void reopenRemembered(const cascade::gui::RememberedSource& m, const std::string& label, std::optional<double> keepCenterHz);
    // Compares what applyRetuneNow asked for against what the source actually
    // landed on (SoapySDR devices coerce; the generator and IQ file never
    // do) and, past kTuneMismatchToleranceHz, sets tuneMismatchNote_ (shown
    // in the Source section) and logs once per distinct request. Pulled out
    // of applyRetuneNow only so its one non-trivial decision — the wording,
    // in core/tune_control.hpp's tuneMismatchMessage — stays testable without
    // a device.
    void noteTuneMismatch(double requestHz, double answeredHz, bool isPluginPreset);
    // The refusal's counterpart: a tune the source would not make at all,
    // reported only when the request lies outside the range the radio itself
    // publishes (core/tune_control.hpp, tuneRefusedMessage). Same note line,
    // logged once per distinct request.
    void noteTuneRefused(double requestHz, bool isPluginPreset);
    double lastRefusedRequestHz_ = -1.0;

    // Uninstalls the matching pipeline tap, THEN stops the recorder — the
    // order the Recorder contract requires (see Pipeline::set*Recorder).
    // Both are harmless no-ops when nothing is recording, so the toolbar
    // Stop path calls them unconditionally.
    void stopIqRecording();
    void stopAudioRecording();
    // A TAKE BELONGS TO ONE UNBROKEN RUN OF ONE SOURCE. Four things end it
    // besides the Stop buttons in the Recorder section, and each is one
    // routine below so no path can forget:
    //
    // stopReceiver - THE ONE WAY A USER STOPS THE RECEIVER. The STOP dome,
    // the Start/Stop key, the radar scope's POWER button and a RUN 0 from any
    // session (the web page's, a plugin's through the host API;
    // CAT can read the run state but has no command that sets it) all call
    // it. Through 0.99.35 only the dome and the key ended the takes: a stop
    // from the remote or the POWER button left both recorders open with
    // zero-length headers on disk, and the next start appended to the same
    // files across the gap. The takes end when the receiver is running or
    // FAULTED (a latched fault is proof it was running): a take armed on a
    // cleanly stopped receiver ("press Play to feed the recorders") is not
    // ended by a stop that stops nothing, exactly as the dome, which reads
    // START there, cannot end it either.
    //
    // endTakesOnFault - once per frame. The frame that first sees the
    // pipeline's fault latch ends both takes and says why on screen and in
    // the log: the fault drops the run flag, so nothing else would, and a
    // START or the automatic reopen of a SoapySDR radio would otherwise
    // restart the receiver with the recorders still hooked in and splice
    // the same take across the gap.
    //
    // startReceiver - THE ONE WAY THE RECEIVER IS STARTED (dome, key, POWER,
    // web remote and plugins, the SoapySDR recovery restart, and the startup
    // start). A start clears the fault latch, so it asks endTakesOnFault
    // first, while the latch is still up (a fault that landed after this
    // frame's check would otherwise vanish unseen), and then forgets the old
    // edge, so a second fault within a frame of the START is a new one.
    //
    // installSource - every pipeline_.setSource() goes through it, and it
    // ends the I/Q take BEFORE the swap: an I/Q recording is one source's
    // baseband, and a switch at the same rate (the generator standing in for
    // a radio the patch page borrowed, say) kept writing the new source's
    // samples into it. The AUDIO take carries on: it records what the
    // speaker plays, whose 48 kHz format no source change touches, and a
    // retune - which changes what it hears just as much - never ended it.
    //
    // endTakes - the shared end: taps out, headers patched, the reason in
    // the diagnostic log and on screen and the web page - as an ERROR
    // (recordError_, which lights the web FAIL lamp) for a fault, kept beside
    // any error already showing, or as a NOTICE (recordNotice_, which does
    // not) for a source the user chose to change. Returns whether anything
    // was recording.
    //
    // tests/test_stop_ends_recordings.cpp holds every pipeline_.stop() in
    // src/gui to stopReceiver and run()'s teardown, every
    // pipeline_.start() to startReceiver, every pipeline_.setSource() to
    // installSource, and drives the stop, the faults and the same-rate
    // switch through the real application.
    // `who` is said in the log (0.99.68): the stop's cost with nothing to end was one report's whole story and its cause was nowhere in it.
    void stopReceiver(const char* who);
    // THE TEST SEAM OF FOXSDR_HOLD_AUDIO_LOCK (0.99.68, bounded runs only; FOXAPP_OP_TEST_HOLD_AUDIO_LOCK sets the milliseconds): the
    // first stop of a running receiver that a CONTROL REQUEST (the web remote or a plugin - not the window) makes first has holdAudioLockThread_
    // take the pipeline's audio mutex for that long (Pipeline::holdLockForTest), standing in for a plugin that stretched a DSP block that the
    // stop arrives in the middle of; the log says so once it is held. tests/test_stop_ends_recordings.cpp reads how long a stop with nothing
    // recording then spent on the recorders, from the line stopReceiver writes. Zero: no seam. Joined in teardown.
    void holdAudioLockForTest();
    int holdAudioLockMs_ = 0;
    bool holdAudioLockDone_ = false;
    std::atomic<bool> holdAudioLockAcquired_{false};
    std::thread holdAudioLockThread_;
    // Where the command being applied came from: the WINDOW's queue (drainLocalCommands) or a control request (the engine API's sessions,
    // the web remote, a plugin - the default). The one place the difference is visible is the stop's log line.
    bool commandFromWindow_ = false;
    // Set while a command of a REMOTE session is applied (the web page's own session is one - ApiHostImpl::apply, around its one call of
    // applyCommand; the pass is the only thread that sets or reads it). The store's install reads it: a plugin from a site the user added
    // is fitted from the desktop store only (stub campaign B3, engine_store.cpp).
    bool commandFromRemote_ = false;
    void startReceiver();
    void endTakesOnFault();
    void installSource(std::unique_ptr<cascade::source::IqSource> src);
    bool endTakes(bool iq, bool audio, const char* why, bool asError);
    bool& faultSeen_ = receivers_[0]->faultSeen_;
    // The Recorder section's own "Record audio" path, lifted out of the button
    // so the keyboard presses the SAME button rather than a second copy of it
    // that could drift from the one on screen. Returns whether a take started;
    // the error, when it did not, is in recordError_ exactly as before.
    bool startAudioRecording();
    cascade::gui::RecordStart& iqStart_ = receivers_[0]->iqStart_;
    cascade::gui::RecordStart& audioStart_ = receivers_[0]->audioStart_;
    bool& iqStartQueued_ = receivers_[0]->iqStartQueued_;
    bool& audioStartQueued_ = receivers_[0]->audioStartQueued_;
    std::shared_ptr<cascade::core::RecordFinisher::Ticket>& iqFinish_ = receivers_[0]->iqFinish_;
    std::shared_ptr<cascade::core::RecordFinisher::Ticket>& audioFinish_ = receivers_[0]->audioFinish_;
    void pollRecordStarts(double nowS);
    void finishRecordStart(bool iq, cascade::gui::RecordStart::Result& r, double nowS);
    void finishTake(bool iq);
    bool takeFinishing(bool iq) const;
    void pollRecordFinishes();
    // At quit: a Record queued behind a finish is not started; the finishes still out are waited for until `deadline` (the shutdown budget's
    // one kSaveBound, shared with the settings and the lists - Engine::shutdownRelease's argument).
    bool drainRecordFinishes(std::chrono::steady_clock::time_point deadline);
    // The Radio section's own mode-button path, lifted out for the same
    // reason: a mode key must set the demodulator, its default bandwidth and
    // the log line identically to a click on the button beside it.
    void setModeIndex(int index);
    // The one assignment of modeIndex_ (the demodulator follows it, and the diagnostics context is rendered); see its definition.
    void commitModeIndex(int index);
    // THE BANDWIDTH LIST'S pick and its log line (0.99.61): "bandwidth: N Hz in MODE (how)", one per CHANGE, none for a pick of the step
    // already in force. vfoBandwidthDragged_: a drag on the spectrum moved it (the line is written when the drag settles).
    void setBandwidthIndex(int index);
    void logBandwidthChange(const char* how);
    // THE PASSBAND PER MODE (lane E18; AppConfig::modePassbandHz): the width a hand last set in each mode, 0 = never; one table for every radio.
    std::array<double, 8> modePassbandHz_{};
    void takeModePassband(int index);   // the entered mode's width into rx() (the caller applies it)
    void rememberHandPassband();
    bool& vfoBandwidthDragged_ = receivers_[0]->vfoBandwidthDragged_;
    bool& userMuted_ = receivers_[0]->userMuted_;

    // ONE absolute-tune path shared by bookmark click-to-tune and scanner
    // retunes: commands the SOURCE center to (absHz - VFO offset) through
    // activeSource().setCenterFrequencyHz — the same setter + readback path
    // the toolbar digit wheel uses — so the VFO band (whose offset is
    // preserved) lands on absHz and the display follows the readback.
    void tuneAbsoluteHz(double absHz, bool isPluginPreset = false);
    // The tuned station: source center readback + VFO offset (what the VFO
    // band marks on the spectrum). This is what a bookmark captures and what
    // the scanner's user-tune detection compares.
    double currentAbsoluteHz();

    // Once-per-GUI-frame scanner driver (called at the end of drawUi):
    // detects manual tunes (user wins -> stop), feeds tick() with ImGui's
    // clock and the squelch-open state, applies returned retunes.
    void scannerFrame();

    // Persists the bookmark list after a mutation; failures land in
    // bookmarkError_ (red text). No-op in hermetic mode (empty path).
    // DEBOUNCED since 0.99.19: it marks the list dirty and the write happens
    // about a second after the last change (flushBookmarkSave, every frame and
    // at exit) - a 33 000-entry list takes ~40 ms to write, and a hitch on
    // every star clicked is exactly the slowdown an imported list must not add.
    void saveBookmarks();
    void flushBookmarkSave(bool force);
    // Imports an SDR# frequencies.xml or a CSV into the bookmarks (FOXAPP_OP_BOOKMARK_IMPORT_FILE). THE FILE IS READ ON A WORKER (stub campaign B19;
    // it was read on the pass, and answered FAILED when it read nothing - stub campaign B8): importBookmarkFile asks, and finishBookmarkImport - the
    // body the synchronous import ran after its read - puts the rows in the list on the pass that collects them. True when it read something (rows,
    // even rows already here); false when it read nothing - the note then says why, in the user's language. The outcome is importLast_
    // (fact.bookmarks.import.*), which the window opens its "Import a frequency list" window on.
    void importBookmarkFile(const std::string& path);
    bool finishBookmarkImport(cascade::core::ImportResult r, const std::string& path, double readMs);
    bool bookmarkImportPending() const;
    struct ImportLast {
        std::uint64_t seq = 0;
        bool ok = false;
        std::string path;
        std::string note;
    };
    ImportLast importLast_;
    // Writes the bookmarks whose ids the text names, whole and in the store's order, as SDR#'s
    // frequencies.xml under the record folder (FOXAPP_OP_BOOKMARK_EXPORT), or - `preset` - the rows of the group the text names as a CSV; THE FILE
    // IS A WORKER'S (stub campaign B19, engine_disk_work.cpp), so the answer is only that the write is under way: FOXAPI_OK, BAD_ARGUMENT (nothing
    // named), NOT_FOUND (none of those bookmarks exists, or the preset has no rows) or NO_CHANGE (one export is ever out). The note ("Saving...",
    // then where it went or that it could not) is the Bookmarks section's for SDR#; a preset's result is exportLast_ (fact.bookmarks.export.*).
    std::int32_t exportBookmarks(const std::string& text, bool preset = false);

    // --- THE ENGINE'S DISK WORKERS (stub campaign B19; engine_disk_state.hpp, engine_disk_work.cpp) -----------------------------------------------
    // The I/Q file's open, the frequency list's export and the patch Radio's recordings list run on workers (core/disk_job.hpp: one in flight, the
    // worker owns what it touches, a throw is contained, a worker still inside the file system at quit is abandoned and not joined). The state
    // is behind an opaque pointer for the window's reason (an object file's section limit; every instantiation in one file), made on first use.
    EngineDiskWork& disk();
    // Once a pass, from pumpWorkers: collects what the workers have finished. Never blocks.
    void pollDiskJobs();
    bool iqOpenPending() const;
    bool bookmarkExportPending() const;
    bool recordingScanPending() const;
    std::unique_ptr<EngineDiskWork, EngineDiskWorkDeleter> diskWork_;
    // THE SLOW-DISK SEAM: called by each worker immediately before it touches the disk. A test binds one that sleeps. Read when a worker is
    // started (on the pass) and set by a test, so the two are under a lock.
    void setDiskHookForTest(std::function<void()> hook);
    std::function<void()> diskHook() const;
    mutable std::mutex diskHookMutex_;
    std::function<void()> diskHook_;
    // The I/Q file Open's factory (a test's IqFileSource whose header read is slow). Empty = the real source. Read when an open starts.
    std::function<std::unique_ptr<cascade::source::IqFileSource>()> iqFileFactory_;
    // THE LAST EXPORT'S ANSWER, which the AIRBAND section words in its own language (fact.bookmarks.export.*): `seq` moves on every finished
    // export, so a window that polls sees each once.
    struct ExportLast {
        std::uint64_t seq = 0;
        bool ok = false;
        bool preset = false;
        std::size_t count = 0;
        std::string shown;
    };
    ExportLast exportLast_;

    // Opens a radio of `kind` ("soapy" or one of the eight native driver keys)
    // by its args on
    // THIS thread, pushes the requested rate and the default gains, and fills
    // the panel mirrors. Null (with sourceError_ set) when the open fails.
    // Used by the config restore, which happens before there is a frame to
    // draw and therefore has nothing to keep responsive; the dropdown's own
    // path goes through launchDeviceOpen onto a worker.
    std::unique_ptr<cascade::source::DeviceSource> openDeviceSync(const std::string& kind,
                                                                  const std::string& args,
                                                                  double requestRateHz,
                                                                  bool hasFallbackRoute = false);
    // THE START-UP RESTORE'S SHARED WAIT FOR NETWORK RADIOS: applyConfig runs on the thread that shows the window, and every saved rtl_tcp server it
    // opens (radio 1 and radios 2 to 8, every resolved address of each) spends from ONE budget, kRestoreNetworkBudget. When it is gone a server is not
    // waited for: its open fails at once with a sentence that arms the background series (patient, cancellable), which tries it again.
    static constexpr std::chrono::milliseconds kRestoreNetworkBudget{4000};
    bool restoreNetBudgetOn_ = false;
    std::chrono::steady_clock::time_point restoreNetBudgetEnd_{};

    // Constructs an unopened driver of `kind`; null for a kind this build
    // does not know. One place decides what a kind name means, so the
    // worker, the synchronous restore and any future caller cannot disagree.
    static std::unique_ptr<cascade::source::DeviceSource> makeDeviceSource(
        const std::string& kind);

    // Re-reads nativeDevices_ and nativeUnbound_ from the transport. Cheap,
    // ungated and safe at any time - see nativeDevices_ for why a native
    // enumeration is nothing like a Soapy scan.
    // `waitForSdrPlay`: a start-up restore of an SDRplay radio, which needs its row before it goes on, waits for the SDRplay half to answer.
    void scanNative(bool waitForSdrPlay = false);
    // LANE F2 (0.99.118): the search for openHPSDR protocol 1 radios on the local network (engine_net_radios.cpp). One discovery datagram per local
    // network on a worker thread; the rows that answer are added to nativeDevices_ when the answer lands. OFF when the switch "net.hpsdr_search" is off
    // (nothing is sent), and never run by a host that has not allowed it (setNetworkRadioSearchAllowed) or a test with no hook.
    // `userAsked`: the person asked for a look (the key, the Refresh key, the Source list opening). Without it the search runs only when a radio of this
    // kind is saved or open (savedRadioNeedsNetworkSearch): a fresh profile sends nothing at start (lane KM1, row 120).
    void startNetworkRadioSearch(bool userAsked = false);
    bool savedRadioNeedsNetworkSearch() const;
    void pollNetworkRadioSearch();
    void appendNetworkRadioRows();
    bool networkRadioSearchAllowed() const;
    std::future<cascade::source::hpsdr::SearchOutcome> netRadioFuture_;
    bool netRadioPending_ = false;
    bool netRadioStartDone_ = false;
    bool networkSearchHost_ = false;
    std::string networkSearchTarget_;
    std::shared_ptr<std::atomic<bool>> netRadioCancel_ = std::make_shared<std::atomic<bool>>(false);
    std::vector<cascade::source::hpsdr::NetworkRadio> netRadios_;   // the last answer
    std::uint64_t netRadiosVersion_ = 0;
    // THE SDRPLAY HALF OF A NATIVE LISTING IS ON ITS OWN THREAD (CF3, engine_radio_ops.cpp). It asks the SDRplay service, which the driver gives three seconds;
    // the control thread waits at most this long for it, then lists with what the last answer showed, and composes the list again when the answer lands.
    static constexpr std::chrono::milliseconds kSdrPlayListingWait{500};
    std::vector<cascade::source::NativeDeviceInfo> sdrPlayRowsForScan(bool waitForAnswer);
    void pumpSdrPlayListing();
    // THE USB WALKS OF A NATIVE LISTING ARE LOOKED AT THROUGH A BOUND (0.99.121, usb/bounded_enumeration.hpp; 0.99.120 field reports: the control thread 5.0 s and 5.2 s inside the
    // SetupAPI walk of enumerateWinUsb, one from a Hackrf listing at the first minute, one from an Airspy's): the seven walks of scanNative share this much time, then the list is
    // built from what the last look of each found, and pumpLateUsbWalk lists again when a walk that was given up on has answered. TESTS shorten scanUsbWait_.
    static constexpr std::chrono::milliseconds kScanUsbWait{1000};
    std::chrono::milliseconds scanUsbWait_{kScanUsbWait};
    std::uint64_t lateUsbLandedSeen_ = cascade::usb::lateEnumerationsLanded();
    void pumpLateUsbWalk();
    struct SdrPlayListing {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        std::vector<cascade::source::NativeDeviceInfo> rows;
    };
    std::shared_ptr<SdrPlayListing> sdrPlayListing_;  // the one that has not been taken yet
    std::vector<cascade::source::NativeDeviceInfo> sdrPlayLastListed_;

    // WHERE EACH FAMILY'S ROWS START IN THE SOURCE COMBO. Row 0 is the
    // generator, row 1 the IQ file and row 2 the sound card; the native radios
    // come next, and the SoapySDR devices after them. Named rather than written
    // as "3" at the dozen sites that index this list, because one of those
    // sites forgetting that the native block exists is an off-by-N that opens
    // the wrong radio.
    static constexpr int kSoundCardRow = cascade::engine::kSoundCardRow;
    static constexpr int kNativeRowBase = cascade::engine::kNativeRowBase;
    int soapyRowBase() const {
        return kNativeRowBase + static_cast<int>(nativeDevices_.size());
    }
    // THE ID A COMBO ROW SENDS (FOXAPI_OP_SELECT_SOURCE's text), WHOLE: "siggen"; "row:iqfile"; "row:soundcard";
    // "<driver>:<args>" for a native row; "soapy:<args>" for a SoapySDR row; "" for a row there is not. One
    // spelling for the combo, the bounded-run seam and the table's DEVICES list and fact.source.id.<n>
    // (API 0.3 8.10) - the list item's detail cuts it at 159 bytes, this does not.
    std::string sourceIdForRow(int row) const;

    // The label of the native row whose args are `args`, or the args
    // themselves when no row matches (a device that has since been
    // unplugged). Used for the model string a log line names the radio by.
    //
    // THE DRIVER IS PART OF THE MATCH (0.99.36): an RSP's native Mirics row
    // and its SDRplay API row carry the SAME args ("serial=..."), and matching
    // args alone named an API-opened RSP1 "Mirics MSi2500" in the 0.99.27 log.
    std::string nativeLabelFor(const std::string& kind, const std::string& args) const;

    // The Source combo, one key per row, index-aligned with it - see
    // gui::refindSourceRow, which keeps the selection on the same radio when
    // a re-scan moves the rows (0.99.36).
    std::vector<cascade::gui::SourceRowKey> sourceRowKeys() const;
    // The end of every native scan: the selection found again by what it
    // names (rowsBefore = sourceRowKeys() before the list changed).
    void followSourceRowAfterRescan(const std::vector<cascade::gui::SourceRowKey>& rowsBefore);
    // Drops the Soapy rows another route to the same chip owns, or that a lost SDRplay API session refuses (0.99.43+, master).
    void dropRefusedMiricsSoapyRows();

    // Fills every panel mirror (rates, gains and their ranges, AGC, antenna)
    // from an open DeviceSource. `written` is what the open's worker did to the
    // gains (writeOpenGains, receiver.hpp); null, for the synchronous open,
    // writes them here. Shared by finishDeviceOpen and
    // openDeviceSync so the async and synchronous opens cannot drift apart -
    // they had two copies of this before, and they had already drifted.
    // `args` is what the device was opened with; the RTL-SDR's bias tee rule
    // needs it to know WHICH dongle this is.
    // `restoreRemembered` false (a recovery reopen after a driver fault) leaves the remembered manual gain and Auto gain alone: the
    // caller applies the state the user had a moment ago.
    // A HackRF says which board it is once open (a Pro has the One's USB id): the found list's row takes that name, and the deck, the log and
    // the reports, which all read the row, say it too. Nothing for any other radio.
    void adoptHackRfBoardName(const cascade::source::IqSource& dev, const std::string& args);
    void adoptDeviceMirrors(cascade::source::DeviceSource& dev, const std::string& kind,
                            const std::string& args, double requestRateHz, bool restoreRemembered = true, const OpenGains* written = nullptr);
    [[nodiscard]] OpenGainRequest openGainRequest(bool restoreRemembered) const;  // copies of the two gain memories, for writeOpenGains

    // Makes the DSP chain follow activeSource().sampleRateHz() (rate-follow).
    // A pipeline refusal — fractional channel rate — keeps the old chain and
    // surfaces the reason in sourceError_.
    void followInputRate();
    // A newly installed source whose span is narrower than the VFO's reach (a 48 kS/s recording after the generator's 2 MS/s with the VFO 300 kHz out)
    // would leave the VFO outside what it delivers. Puts it back inside (the centre of the span when it cannot stay), after the rate is followed.
    void keepVfoInsideSpan();

    cascade::core::Pipeline& pipeline_ = receivers_[0]->pipeline_;

    float& dbMin_ = receivers_[0]->dbMin_;
    float& dbMax_ = receivers_[0]->dbMax_;

    float& volume_ = receivers_[0]->volume_;
    int& modeIndex_ = receivers_[0]->modeIndex_;
    float& vfoOffsetKhz_ = receivers_[0]->vfoOffsetKhz_;
    int& bandwidthIndex_ = receivers_[0]->bandwidthIndex_;
    float& squelchDb_ = receivers_[0]->squelchDb_;
    // Output devices, enumerated once at construction (a hot-plug refresh can
    // come with the settings work in P5); index into devices_, -1 when empty.
    std::vector<cascade::sink::AudioDevice> devices_;
    int deviceIndex_ = -1;
    double& lastAudioProbeSec_ = receivers_[0]->lastAudioProbeSec_;
    int& audioRecoveries_ = receivers_[0]->audioRecoveries_;
    std::string& audioHealthNote_ = receivers_[0]->audioHealthNote_;
    // THE AUDIO BUFFER (0.99.73 / 0.99.83, master): 0 = AUTOMATIC (starts at 120 ms, deepens itself when this computer falls behind
    // and eases back after a quiet quarter hour - closeAudioMinute), else a fixed lead that never steps. audioBufferAutoMs_ is the
    // depth AUTOMATIC reached, remembered for the next launch (AppConfig::audioBufferAutoMs). The note says what automatic last did.
    int audioBufferMs_ = 0;
    // The output the person chose (AppConfig::audioOutputName / audioOutputInterface), kept while the device is away. Empty: no choice.
    std::string audioOutputName_;
    std::string audioOutputInterface_;
    int& audioBufferAutoMs_ = receivers_[0]->audioBufferAutoMs_;
    using AudioLeadNote = cascade::engine::AudioLeadNote;  // moved to receiver.hpp: the note is the receiver's sink state
    AudioLeadNote& audioLeadNote_ = receivers_[0]->audioLeadNote_;
    int& audioLeadNoteMs_ = receivers_[0]->audioLeadNoteMs_;
    int& audioLeadNoteCount_ = receivers_[0]->audioLeadNoteCount_;
    int& audioLeadQuietMinutes_ = receivers_[0]->audioLeadQuietMinutes_;
    std::map<cascade::core::patch::NodeId, std::uint64_t> patchStarvedAtMinute_;  // each patch speaker's mark at its last minute
    std::map<cascade::core::patch::NodeId, int> patchQuietMinutes_;
    // Closes the minute (starved callbacks, the log line, the step up or down), for the receiver's sink and each patch speaker.
    // `sourceShare`: the radio's delivered samples over the samples its rate promised, for the minute (audioMinuteSourceShare), or a negative
    // number when the minute cannot be judged. Below sink::kSourceShareShortBelow (…Usb for a USB radio whose unit is shown) the starved
    // callbacks are the radio's, the buffer is not raised, and the Sinks panel says what arrived.
    void closeAudioMinute(std::size_t ringFramesNow, double sourceShare = -1.0);
    double audioMinuteSourceShare(double elapsedS);
    // THE PIPELINE'S RING, ONCE A MINUTE (0.99.86, GitHub issue 6; master's AppWindow::pollDspMinute / closeDspMinute, re-expressed
    // here in the 0.99.90 merge because the pipeline is the engine's): the pass's poll, beside pollAudioHealth and on a clock of its
    // own - the audio watchdog returns early on a machine where no sound output has opened, and a ring overflows there just the same.
    void pollDspMinute();
    // THE BASELINE LINE (once per session 15 s after the first drain, and again after an input-rate change): see Engine::pollDspBaseline.
    void pollDspBaseline(double now);
    // A MINUTE OF THE PIPELINE'S RING HAS CLOSED: one log line if the source thread read samples the ring had no room for in the
    // minute just ended - `dsp: 412000 samples dropped between the source and the DSP in the last minute (0.17%)`, the share being of
    // the minute's input - and nothing for a minute that lost none. Takes no clock, so a test closes minutes at will. Since master's 0.99.101 /
    // 0.99.102 (the 0.99.104 merge) it also writes the second line (`dsp: ring high water 100% of 1048576 samples, 14 writes cut, longest DSP
    // block 3 ms`), takes the minute's two marks whether or not anything was lost, and files the `ringdrop` issue report for a minute that
    // lost at least kRingDropReportShare of what it read (core/diag_report.hpp) - the poll counts the word, the minute files the row.
    void closeDspMinute();
    // THE ON-SCREEN "SAMPLES ARE BEING DROPPED" WARNING (0.99.114, core/drop_warning.hpp): pollDropWarnChange ends the scoped receiver's episode the moment a rate change, a source
    // switch or a receiver stop happens (called every pass, cheap); judgeDropWarning judges one closed minute (called from closeDspMinute BEFORE its quiet-unless-lost return, so a
    // clean minute counts towards clearing) and logs a raise and a clear. The result is the receiver's fact.radio.<n>.dropNote (cascade::core::dropwarn::factValue).
    void pollDropWarnChange();
    void armDropWarn();   // the minute clock armed: the changes that built the stream are not the person's (pollDspMinute)
    void judgeDropWarning(std::uint64_t dropped, std::uint64_t read, std::uint64_t busyNs, std::uint64_t lenMs, bool linkShort = false);
    void dropShortfallNote();
    // The audio buffer setting (FOXAPP_OP_SET_AUDIO_BUFFER and the restore): an invalid value is AUTOMATIC.
    void setAudioBufferMs(int ms);
    // The lead the sink demands now, in milliseconds (what a patch speaker made afterwards is seeded with).
    int audioLeadNowMs();
    // The sentence the Sinks rail shows about what automatic last did ("kind ms count"; empty when nothing), as a fact.
    std::string audioLeadNoteFact() const;
    cascade::gui::AudioOpen& audioOpen_ = receivers_[0]->audioOpen_;
    // The AudioOpen::Result tag that says which of the two asked: the audio
    // watchdog reopening a dead stream (counted as a recovery, and the only
    // one that writes the health note) or the user picking a device. Carried
    // by the request rather than kept in a member here, because a click queued
    // behind a reopen would otherwise relabel the open already in flight.
    static constexpr int kAudioOpenByUser = 0;
    static constexpr int kAudioOpenByWatchdog = 1;
    static constexpr int kAudioOpenByAdd = 2;           // an added radio's first output
    static constexpr int kAudioOpenByAddFallback = 3;   // ...and the system default, when the chosen one refused it
    double& lastAudioLogSec_ = receivers_[0]->lastAudioLogSec_;
    std::size_t& audioRingLowWaterFrames_ = receivers_[0]->audioRingLowWaterFrames_;
    std::uint64_t& audioUnderrunsAtLogStart_ = receivers_[0]->audioUnderrunsAtLogStart_;
    std::uint64_t& audioPrimingAtLogStart_ = receivers_[0]->audioPrimingAtLogStart_;
    std::uint64_t& audioRescansAtLogStart_ = receivers_[0]->audioRescansAtLogStart_;
    std::uint64_t& receiverStops_ = receivers_[0]->receiverStops_;
    std::uint64_t& audioStopsAtLogStart_ = receivers_[0]->audioStopsAtLogStart_;
    std::uint64_t& audioOpensAtLogStart_ = receivers_[0]->audioOpensAtLogStart_;
    double& lastDspLogSec_ = receivers_[0]->lastDspLogSec_;
    std::uint64_t& dspDroppedAtMinute_ = receivers_[0]->dspDroppedAtMinute_;
    std::uint64_t& dspReadAtMinute_ = receivers_[0]->dspReadAtMinute_;
    std::uint64_t& dspCutAtMinute_ = receivers_[0]->dspCutAtMinute_;
    std::size_t& dspRingHighWaterSession_ = receivers_[0]->dspRingHighWaterSession_;
    std::uint64_t& dspBlockLongestNsSession_ = receivers_[0]->dspBlockLongestNsSession_;
    void publishRingFigures();

    // Moves the VFO so the tuned frequency lands on wantAbsHz, snapping to the
    // mode's raster unless the caller says otherwise, and clamping the band
    // inside the baseband span. Shared by click-to-tune and the drag path.
    void setVfoToAbsoluteHz(double wantAbsHz, bool snap);

    int& deemphIndex_ = receivers_[0]->deemphIndex_;

    std::vector<cascade::source::SoapyDeviceInfo> soapyDevices_;
    // ONE ROW PER RADIO (lane RF2, source/one_radio_rows.hpp). soapyDevices_ above is what is on offer; the rows of radios FoxSDR drives itself wait in soapyHidden_ while the
    // native row is there. applyOneRadioRows() shares the rows out between the two, after either list of radios changes.
    std::vector<cascade::source::SoapyDeviceInfo> soapyHidden_;
    std::vector<std::string> soapyTwinned_;     // the arguments of rows that had a native radio beside them: if that radio goes, the row goes with it
    std::set<std::string> nativeOpenFailed_;    // "driver|args" of native radios that did not open this session: their SoapySDR row is offered after all
    std::set<std::string> soapyAskedFor_;       // SoapySDR rows asked for by name (a command with "soapy:..."): offered
    void applyOneRadioRows();
    void applyOneRadioRowsAndFollow();          // the same, with the Source box's selection found again
    void noteNativeOpen(const std::string& kind, const std::string& args, bool opened);
    bool soapyScanned_ = false;  // one lazy scan done (scanSoapy())
    // AppConfig::lookForNetworkUsrps, and the Soapy args the config named at
    // start-up - both read by scanSoapy() for the UHD rule
    // (gui::soapyDriversWithNoHardware).
    bool lookForNetworkUsrps_ = false;
    std::string startupSoapyArgs_;
    // The drivers the scan in flight left out for having nothing to find,
    // written by the scan's own thread before its future is ready (so read
    // safely once it is) - and the last completed scan's, which is what
    // gui::networkUsrpHint draws from under the Source list.
    std::shared_ptr<std::vector<std::string>> soapyScanAbsent_;
    std::vector<std::string> soapyAbsentDrivers_;
    // WHAT THE SCAN SAID ABOUT UHD'S FIRMWARE IMAGES (2026-10-21, master 0.99.85), carried the same way as soapyScanAbsent_ above: the
    // scan's own thread writes the shared values before its future is ready, pollSourceAsync copies them into the plain members once it
    // is. uhdNoImages is EnumResult::uhdImagesMissing; usrpOnUsb is whether that scan's USB listing held a USRP (gui::anyUsrpUsbId).
    // Together they drive gui::uhdImagesMissingHint under the Source list (the window reads them as fact.source.uhdNoImages and
    // fact.source.usrpOnUsb) and the radio-setup page's images finding.
    std::shared_ptr<bool> soapyScanUhdNoImages_;
    std::shared_ptr<bool> soapyScanUsrpOnUsb_;
    // AN INCOMPLETE INSTALL (hw-findings item 6): the scan's helper program is not beside the executable. The scan's thread writes the sentence (source::helperMissingSentence) before its future is ready; pollSourceAsync
    // copies it into soapySearchProblem_ (fact `source.searchProblem`) and, when nothing else is on the error line, onto it. "" = the helper was there.
    std::shared_ptr<std::string> soapyScanHelperMissing_;
    std::string soapySearchProblem_;
    bool soapyUhdNoImages_ = false;
    bool soapyUsrpOnUsb_ = false;
    // API 0.3 8.10, what the Source section says when a SoapySDR scan has landed (the section used to ask the
    // runtime for these every frame it showed the "No radio hardware found" block; each was a call into
    // SoapySDR.dll). faultedDrivers_ is the drivers whose scan child died this session, taken at every landing;
    // scanEvidence_ is the runtime's own account of where it looked, taken only when a whole scan landed with
    // nothing found, and cleared when one finds something. scanEvidenceSeq_ moves with every write of either, and
    // is what the list fingerprint hashes (the texts are not hashed one by one).
    std::vector<std::string> faultedDrivers_;
    std::vector<std::string> faultedNoRetry_;   // the ones of those a Refresh will no longer ask (soapy_enum_proc.hpp: kRefreshRetriesPerSession)
    bool lastSoapyScanUserRefreshForTest_ = false;   // TESTS ONLY (through the friend): whether the scan last started was the user's own Refresh
    std::vector<std::string> timedOutDrivers_;  // the ones of those whose last Refresh retry ran out its time instead of crashing (the note says "did not finish in time")
    ScanDiagnostics scanEvidence_;
    std::uint64_t scanEvidenceSeq_ = 0;
    // Takes the diagnostics a landed scan reads (the hook's, the runtime's, or - with soapyScan hooked and no
    // scanDiagnostics - none), `empty` being whether the scan found nothing in a whole bus.
    void takeScanDiagnostics(bool wholeAndEmpty);
    // The source's own housekeeping, once a pass at the head of pumpWorkers (API 0.3 8.10): what the window used to
    // send as commands from its frame, every frame, because the draw was where it knew the section was showing.
    void pumpSourceHousekeeping();
    std::string& apiFaultText_ = receivers_[0]->apiFaultText_;
    // A deferral has been logged for the radio currently open. The combo's
    // lazy scan asks on every frame the dropdown is open, so without this the
    // one diag line would be written sixty times a second; cleared the moment
    // the gate opens again (Engine::pumpSourceHousekeeping, at the head of the
    // pass: the Source section used to ask for it by a command every frame),
    // so the next radio gets its own line.
    bool soapyScanDeferredLogged_ = false;
    // THE SCAN BESIDE AN OPEN RADIO (2026-09-23; core/device_scan_plan.hpp).
    // soapyScanSkip_ is the drivers the scan in flight left out - the open
    // radios' own families - and pollSourceAsync keeps the rows of those
    // drivers from the old list, since that scan could not have seen them.
    // soapyScanPartial_ says the last scan was one of those, so the next
    // chance with no radio open does a whole one.
    std::vector<std::string> soapyScanSkip_;
    bool soapyScanPartial_ = false;
    // The patch page asked for a SoapySDR scan when it opened and has not had
    // one yet (the plan was deferring - a radio still opening). See patchReconcile.
    // Only ever set once patchListsWanted_ allows it (0.99.40).
    bool patchScanWanted_ = false;
    // THE DEVICE LISTS A PATCH RADIO IS CHOSEN FROM MAY BE ASKED FOR: the
    // SoapySDR scan (whose vendor probe opens and resets USB radios, and loads
    // modules that have faulted in-process - see the constructor) and the sound
    // card listing. Asked for when the user opens a Radio's device list or
    // presses "Look for radios" - never by showing the patch view, which the
    // application opens on and which is switched to and fro all day: that
    // would run the probe at every launch and every switch. Once asked, for
    // the session. The native list needs no permission: it opens nothing.
    // Written in place by the window (kWindowMayWrite) when the user opens a
    // Radio's device list or presses "Look for radios".
    bool patchListsWanted_ = false;

    double& soapyReopenAttemptSec_ = receivers_[0]->soapyReopenAttemptSec_;

    int& savedRadioRetryAttempts_ = receivers_[0]->savedRadioRetryAttempts_;
    double& savedRadioRetryLastFailSec_ = receivers_[0]->savedRadioRetryLastFailSec_;
    bool& savedRadioRetryBusy_ = receivers_[0]->savedRadioRetryBusy_;
    double& savedRadioRetryClockS_ = receivers_[0]->savedRadioRetryClockS_;
    double retryClockS() const { return rx().savedRadioRetryClockS_ >= 0.0 ? rx().savedRadioRetryClockS_ : clockS(); }

    // --- Off-thread SoapySDR discovery and open --------------------------
    // SoapySDR::Device::enumerate()/make() do USB bus discovery and, for a
    // B200, an FPGA/firmware load: seconds of blocking work. Run inline they
    // froze the GUI for ~3 s on every source click. Both now run on a worker
    // thread; the GUI polls each frame and applies the result. The device
    // itself is only ever touched by the GUI thread once the future resolves,
    // so no locking is needed beyond the future's own synchronization.
    using DeviceOpenResult = cascade::engine::DeviceOpenResult;  // moved to receiver.hpp: the open future is the receiver's
    std::future<std::vector<cascade::source::SoapyDeviceInfo>> soapyScanFuture_;
    std::future<DeviceOpenResult>& deviceOpenFuture_ = receivers_[0]->deviceOpenFuture_;
    bool soapyScanPending_ = false;
    bool& deviceOpenPending_ = receivers_[0]->deviceOpenPending_;
    std::string& deviceBusyLabel_ = receivers_[0]->deviceBusyLabel_;

    cascade::core::RetuneCoalescer& retuneCoalescer_ = receivers_[0]->retuneCoalescer_;
    bool& pendingRetuneIsPreset_ = receivers_[0]->pendingRetuneIsPreset_;

    std::string& tuneMismatchNote_ = receivers_[0]->tuneMismatchNote_;
    double& lastMismatchRequestHz_ = receivers_[0]->lastMismatchRequestHz_;
    double& lastMismatchAnswerHz_ = receivers_[0]->lastMismatchAnswerHz_;

    std::atomic<std::uint64_t>& sourceGen_ = receivers_[0]->sourceGen_;
    std::uint64_t& deviceOpenReqGen_ = receivers_[0]->deviceOpenReqGen_;

    // Drains a pending device open OFF the GUI thread at shutdown. See the
    // definition for the semantics chosen and what they cost.
    void reapPendingDeviceOpen();
    // The same for a pending device SCAN. Separate because the futures are
    // separate and either may be in flight alone; the definition explains why
    // this reaper has nothing to release where the open reaper has a handle.
    void reapPendingSoapyScan();

    // --- THE SOUND CARD SOURCE (app_window_soundcard.cpp) ---------------------
    // Row kSoundCardRow of the Source combo. Like the IQ file and the Pluto,
    // choosing the row shows its controls and opens nothing; Open does, on a
    // worker, because enumerating and opening an audio device are calls into
    // the host API that can take as long as it likes. See
    // source/soundcard_source.hpp for the source itself.
    struct SoundCardOpenResult {
        std::unique_ptr<cascade::source::SoundCardSource> src;  // null on failure
        std::string error;    // why it failed, or a coerced rate on success
        std::vector<cascade::source::SoundCardDevice> devices;  // the list it opened from
        std::uint64_t gen = 0;  // sourceGen_ when it was asked for
        bool restore = false;   // the startup restore asked, not the user
        cascade::source::SoundCardSettings wanted;  // what was asked for
        // THE SAME CARD WAS RELEASED FIRST (gui::soundCardReopenReleasesFirst):
        // the running card was closed before this open, with `previous` - its
        // settings - to fall back on.
        bool released = false;
        cascade::source::SoundCardSettings previous;
        // `wanted` IS `previous` (gui::soundCardSameSettings): released and
        // tried once, with nothing different to fall back to.
        bool sameAsPrevious = false;
        bool restoredPrevious = false;  // src runs `previous`: `wanted` was refused
        std::string previousRefused;    // ...and why `previous` did not come back either
    };
    // What the controls show, whether or not the card is the source in use -
    // the same rule as the I/Q file's path. The config saves it only when no
    // card is running, lent to the patch page or remembered
    // (gui::soundCardToSave): these are edits until Open is pressed.
    cascade::source::SoundCardSettings soundCard_;
    // The card restoreKeep_ names when its kind is "soundcard" - the saved
    // card a startup restore could not open, the card released for a re-Open,
    // the card handed back by the patch page - as it last RAN (or as the
    // config had it). Meaningful only while restoreKeep_ names a card.
    cascade::source::SoundCardSettings soundCardRemembered_;
    // The settings of the card as it is RUNNING (set when one is installed;
    // meaningful only while sourceKind_ is "soundcard"). The centre box reads
    // its format: a real-mode card has no centre to move. The patch page's
    // loan of the card takes these, never soundCard_ (which may have been
    // edited and not Opened), and so does a re-Open's fallback.
    cascade::source::SoundCardSettings soundCardLive_;
    std::vector<cascade::source::SoundCardDevice> soundCardDevices_;
    bool soundCardListed_ = false;  // soundCardDevices_ holds a finished enumeration
    std::future<std::vector<cascade::source::SoundCardDevice>> soundCardScanFuture_;
    bool soundCardScanPending_ = false;
    std::future<SoundCardOpenResult> soundCardOpenFuture_;
    bool soundCardOpenPending_ = false;
    // The saved card was not in the list at startup: say so under the
    // controls until the user opens something (never replaced by another).
    std::string soundCardMissing_;
    // Enumerate on a worker; the list arrives through pollSoundCard().
    void scanSoundCards();
    // Where a sound card backend comes from: PortAudio, or the test's fake
    // (testHooks_.soundCardBackend). An empty factory means PortAudio.
    static cascade::source::SoundCardSource::BackendFactory soundCardBackendFactory();
    // Open `settings` on a worker; installed by pollSoundCard() on success.
    // When they name the card that is RUNNING, it is released first (see
    // gui::soundCardReopenReleasesFirst) and reopened as it was if the new
    // settings are refused.
    void launchSoundCardOpen(bool restore, const cascade::source::SoundCardSettings& settings);
    // Once per frame: collect a finished enumeration or open.
    void pollSoundCard();
    // At quit, the same grace-then-abandon as reapPendingDeviceOpen.
    void reapSoundCardWorkers();
    // The installed source is a sound card that has stopped (unplugged,
    // taken away, silent past its stall timer) - its own latch or the
    // pipeline's. False for any other source.
    bool installedSoundCardDead();
    // A tune asked of a source whose centre cannot move (a sound card): the
    // VFO moves inside the span instead. True when it handled the request.
    bool retuneFixedCentre(double centerHz);
    // The open args for a patch radio on a sound card, from its key's
    // "device=...,api=...": the Source section's settings when it is the same
    // card, real mono on the left channel otherwise.
    std::string soundCardPatchArgs(const std::string& keyArgs) const;

    // Consumes finished scan/open futures; called once per frame.
    void pollSourceAsync();
    // ONE AUTOMATIC REOPEN AFTER AN ABSORBED DRIVER FAULT (0.90.1); called
    // once per frame after pollSourceAsync. The 0.90.0 field report (NESDR
    // SMArt v5, 2026-09-09): a rate change faulted inside rtlsdr.dll, the
    // guard absorbed it, the device was condemned, and the radio stayed dead
    // - deck reading FAIL - until FoxSDR was restarted, though the fault was
    // on our own call frame and every thread of ours was out of the module.
    // When the open device is dead by such a fault (SoapySource::deadReason
    // == VendorFault - never Abandoned, whose driver still has a thread of
    // ours parked inside it), nothing is in flight, and no attempt was made
    // in the last kSoapyReopenHoldoffSec (gui::autoReopenDue), this closes
    // the dead source exactly as selectSource does and reopens the same args
    // at the same rate through launchDeviceOpen, with the state to restore in
    // the result. A reopen that fails leaves the ordinary failed-open state
    // and message, and nothing tries again.
    void pollSoapyRecovery();
    // THE SAVED RADIO THAT WAS ONLY BUSY, TRIED AGAIN (0.99.92); called once per pass beside pollSoapyRecovery. A start-up restore that fails
    // because the radio is held by another program (typically the previous FoxSDR, still letting go of the dongle after the in-app updater) arms
    // savedRadioRetryBusy_; when savedRadioRetryDue says so (2, 4, 8 and 16 s after the last failure) the saved radio is opened again through the
    // ordinary asynchronous path, flagged savedRadioRetry. Every pass with nothing armed takes the first return.
    void pollSavedRadioRetry();
    // Stops the retries, and the wait for a saved radio that is not plugged in: the user chose something else, so the saved radio is no longer what the
    // session is waiting for. restoreKeep_ itself is left for the exit save to read.
    void cancelSavedRadioRetry() {
        rx().savedRadioRetryBusy_ = false;
        rx().savedRadioAwaited_ = false;
        rx().usbDrop_.clear();   // (a dropped radio is not waited for either, and its count of reopens starts again)
    }
    // A USB RADIO THAT DROPPED DURING THE SESSION, OPENED AGAIN WHEN IT IS BACK (core/usb_drop_reopen.hpp has what and how often). Called from
    // pollSavedRadioRetry, so every radio's pass runs it. pumpHotplug marks the arrival; the open is the ordinary asynchronous one.
    void pollUsbDropReopen();
    void noteUsbDrop();                // the installed radio's transport has just been seen dead
    void snapshotUsbDrop();            // what it was set to, from the radio still installed
    void launchUsbDropReopen();
    // A SAVED RADIO THAT WAS NOT PLUGGED IN AT START-UP. The restores call armSavedRadioArrival with the reason class of their failure; a USB arrival
    // (pumpHotplug) marks it; pollSavedRadioRetry opens it, once, when the lists show THAT radio and nothing else has the radios.
    void armSavedRadioArrival(cascade::core::health::RadioReason why);
    // acceptWaiting (the arrival only): a saved RX888 also counts as listed when exactly one RX888 row is waiting for its firmware.
    bool savedRadioListed(bool acceptWaiting = false) const;    // restoreKeep_'s radio is among the usable rows of the lists as they stand
    bool savedRadioHeldOff() const;   // a Patch holds the radios, or the Airband monitor has the receiver: no saved radio is opened under either
    void launchSavedRadioOpen(bool arrival, bool startHeld);   // the open both of the above and the busy retry make, from restoreKeep_
    // The pending open is an rtl_tcp server's (the only open that listens for a cancel): raise its flag, wait up to ~400 ms for the worker to
    // return, apply the answer (a cancelled open files nothing). False when nothing cancellable is pending; the caller then still refuses to pick.
    bool cancelPendingNetworkOpen();
    // A SECOND OPEN WHILE ONE IS PENDING never waits for the first: its cancel flag is raised and its future is parked in retiredOpens_ (a std::async
    // future's destructor, or an assignment over it, waits for the worker - and the caller is the control thread). Returns at once. The answer of a
    // retired open is never applied; a device it opened is closed when it is reaped (reapRetiredOpens, from pollDeviceOpen).
    void retirePendingOpen();
    void reapRetiredOpens();
    // The reopen itself, once pollSoapyRecovery has judged it due: reads the
    // rate, gains, running state and AIR centre off the dead radio (device_),
    // closes it and launches the open. Split from the gate so the carry-across
    // it starts is testable without a real SoapySDR fault.
    void reopenAfterDriverFault();
    // The worker-thread open shared by selectSource and pollSoapyRecovery:
    // closes nothing (the caller has), stamps the request with sourceGen_,
    // and sets deviceOpenPending_/deviceBusyLabel_. `r` carries the args, the
    // row, the rate, the centre to carry across and any recovery payload.
    void launchDeviceOpen(DeviceOpenResult r, const std::string& busyLabel);
    // Applies a resolved open on the GUI thread (panel mirrors, gain priming,
    // pipeline install). Takes ownership of r.dev.
    void finishDeviceOpen(DeviceOpenResult r);
    // Combo selection. -1 means "active device no longer in the list" (a
    // Refresh dropped it); the preview then falls back to the active source
    // name. Distinct from the ACTIVE source: selecting "IQ file" only shows
    // the path controls — the pipeline keeps its source until Open succeeds.
    int sourceSel_ = 0;
    std::string& sourceError_ = receivers_[0]->sourceError_;
    cascade::source::DeviceSource*& device_ = receivers_[0]->device_;

    cascade::source::SoapySource*& soapyView_ = receivers_[0]->soapyView_;

    std::string& deviceArgs_ = receivers_[0]->deviceArgs_;
    int& deviceRateIndex_ = receivers_[0]->deviceRateIndex_;
    std::vector<double>& deviceRatesHz_ = receivers_[0]->deviceRatesHz_;
    std::vector<std::string>& deviceRateLabels_ = receivers_[0]->deviceRateLabels_;
    std::vector<std::string>& deviceGainNames_ = receivers_[0]->deviceGainNames_;
    std::vector<cascade::source::GainInfo>& deviceGainRanges_ = receivers_[0]->deviceGainRanges_;
    std::vector<float>& deviceGainsDb_ = receivers_[0]->deviceGainsDb_;

    // WHETHER GAIN i IS DECIBELS OR THE HARDWARE'S OWN STEPS, for the four
    // places that letter a gain (the sliders, the RECEIVER card, the scope
    // deck's knob, the browser status). Decibels for anything the driver did
    // not describe - an out-of-range index, or a mirror that outlived the
    // ranges it was filled beside - because that is what every gain in
    // FoxSDR was before the native Airspy and what every other driver still
    // reports.
    cascade::source::GainUnit gainUnitAt(std::size_t i) const {
        return i < rx().deviceGainRanges_.size() ? rx().deviceGainRanges_[i].unit
                                            : cascade::source::GainUnit::Decibels;
    }
    cascade::source::GainUnit firstGainUnit() const { return gainUnitAt(0); }
    bool& deviceAgcSupported_ = receivers_[0]->deviceAgcSupported_;
    bool& deviceAgc_ = receivers_[0]->deviceAgc_;

    // THE AIRSPY R2 / MINI's OWN CONTROLS (0.99.41, engine/engine_airspy.cpp):
    // one gain mode at a time - Sensitive, Linear or Free, the reference
    // Airspy application's three - with only that mode's sliders, Free mode's
    // two AGC switches, and the software decimation. The window's
    // drawAirspyControls draws them and answers true when the open radio is
    // an Airspy, in which case the generic Auto gain switch and gain sliders
    // are not drawn; false and draws nothing for every other radio.
    //
    // The open radio AS an Airspy, or null for any other radio (or none
    // open) - a query, like currentAbsoluteHz/carriedAirCentre.
    cascade::source::AirspySource* asAirspyDevice() const;
    // Re-reads the gain list, values and AGC state from device_: an Airspy's
    // list changes with its mode, and a gain set by name from the browser can
    // change the mode.
    void refreshDeviceGainMirrors();
    // The open radio's Airspy state into airspyMemory_ (a no-op for any other
    // radio), after every change the user makes to it.
    void airspyRememberOpen();
    // What the panel's controls DO, called by the window's drawAirspyControls
    // (kControlMayCall - the same reviewed pattern as scanSoundCards) so
    // tests/test_airspy_app.cpp drives the same code the buttons do: the
    // decimation (the radio, then the Rate combo's delivered rates, then the
    // whole chain follows the new rate), the gain mode, and Free mode's two
    // AGCs - each re-reading the radio and remembering it. False, with
    // sourceError_ set, on a refusal.
    bool chooseAirspyDecimation(unsigned factor);
    // The Rate list built from what the open Airspy delivers NOW (its own rates over its decimation), the index on the rate it runs at. Called whenever the decimation can have moved:
    // the Decimation box, and a decoder preset's rate (a deliberate request, for which the driver may choose another divider).
    void adoptAirspyRateList(const cascade::source::AirspySource& a);
    bool chooseAirspyGainMode(cascade::source::AirspySource::GainMode mode);
    bool chooseAirspyAgc(bool lna, bool on);
    bool sendAirspySwitch(const char* key, const char* what, std::function<bool(cascade::source::AirspySource&)> send,
                          std::function<void(cascade::source::AirspySource&)> back);
    // Each Airspy's gain mode, gains and decimation - AppConfig::airspy, per
    // radio (core/airspy_settings.hpp); put back by adoptDeviceMirrors.
    std::map<std::string, cascade::core::AirspySetting> airspyMemory_;

    // EACH RADIO'S AUTO GAIN SWITCH AND MANUAL GAIN (0.99.73 / 0.99.75, master): kept per radio under the bias tee's key (driver and
    // serial; the whole args for a radio with no serial), put back by adoptDeviceMirrors on that radio's own open, written by
    // changeAutoGain and rememberManualGain, persisted as AppConfig::autoGainByRadio / manualGainByRadio. Not an Airspy's: its gains
    // are part of its gain mode (airspyMemory_), and a second record would be a second witness that could disagree.
    // THE CRYSTAL CORRECTION (0.99.56, core/ppm_correction.hpp; engine_ppm.cpp): ONE switch for the application and a value per radio
    // (under core::ppmRadioKey), applied to the open radio - in the radio when it corrects its own crystal, otherwise by retuning.
    bool ppmCorrectionOn_ = false;
    std::map<std::string, double> ppmValues_;
    // What the open radio last ACCEPTED as its own correction (InRadio only), 0 after every install - a radio opens with none.
    double ppmRadioApplied_ = 0.0;
    // Why the open radio refused its own correction; "" when it did not.
    std::string ppmError_;
    // THE TWO TUNES MADE BEFORE A RADIO IS INSTALLED - the startup restore's and an RSP's pre-Init tune (launchDeviceOpen) - are told the
    // corrected frequency here, and the memo of that tune is left for applyPpmForSource to hand to the view, so the install moves nothing.
    struct PpmPending {
        std::string key;
        cascade::core::PpmMemo memo;
    };
    std::optional<PpmPending> ppmPending_;
    std::string ppmRadioKeyNow() const;
    // The correction in force for a radio key / a patch device key: its value while the switch is on, 0 otherwise.
    double ppmForKey(const std::string& key) const;
    double ppmForPatchDevice(const std::string& deviceKey) const;
    cascade::core::PpmMethod ppmMethodNow();
    // Puts the correction in force on the radio just installed (applyConverterForSource: every install, swap and close ends there).
    void applyPpmForSource();
    void retuneForCorrection(double airHz);
    // Radio frequency in, the frequency to tell the radio out (see ppmPending_); the radio itself unchanged when it corrects its own
    // crystal or has no correction.
    double ppmPreTellHz(const std::string& kind, const std::string& args, bool radioCorrects, double radioHz);
    // FOXAPP_OP_SET_PPM: the switch and this radio's value; retunes so the station stays and the radio follows.
    void changePpm(bool on, double ppm);
    // The RECEIVER card's "PPM +1.5" value (number only) while the switch is on and the radio takes a correction; "" otherwise.
    std::string ppmCardValueText();
    // The diagnostics block's "ppm:" value ("off", "not applicable", "+1.5 in the radio", "+1.5 by retuning").
    std::string ppmDiagText();
    // What the Source section's controls draw from (fact.ppm.*).
    struct PpmFacts {
        bool on = false;
        std::string method;       // "na" | "radio" | "retune"
        double stored = 0.0;      // this radio's value (0 = none)
        bool wholeRadio = false;  // the radio takes whole ppm only
        int wholeValue = 0;
        std::string error;
        std::string cardValue;
        std::string model;
        std::string serial;
        std::string key;
    };
    PpmFacts ppmFacts();

    std::map<std::string, bool> autoGainMemory_;
    std::map<std::string, std::vector<std::pair<std::string, double>>> manualGainMemory_;
    // The manual numbers a radio had when Auto gain went ON, kept so that going OFF gives the stages their manual values back.
    std::vector<std::pair<std::string, float>> manualGainsBeforeAgc_;
    // The Auto gain box's own call (the SET_DEVICE_AGC op and the web control): asks the radio, mirrors an accepted change into
    // deviceAgc_, remembers it for this radio, and makes the gains follow the switch. False on a refusal (sourceError_ says why).
    bool changeAutoGain(bool want);
    // The radio's stage `stage`, as the radio holds it now, into manualGainMemory_ (not an Airspy's, not while the radio gains itself).
    void rememberManualGain(std::size_t stage);
    void rememberAutoGain(cascade::source::DeviceSource& dev, const std::string& args, bool on);

    // THE BIAS TEE. Present only when the OPEN device is one of the native
    // drivers that has one and can say so (see withBiasTee in
    // core/bias_tee.hpp for which, and for why this is not a DeviceSource
    // method). `shown` is the checkbox and is always the driver's READBACK;
    // `remembered` is AppConfig::biasTee, the memory PER RADIO (driver and
    // serial) for every family. It is seeded at restore, applied by
    // adoptDeviceMirrors after every open through biasTeeAfterOpen - to that
    // radio only - and changed only when the user switches a radio, with the
    // checkbox or the deck's key (biasTeeTicked).
    cascade::gui::BiasTeePanel biasTeePanel_;
    // THE SWITCH BOTH CONTROLS USE: biasTeeTicked on the open radio, and its
    // refusal (the driver's own lastError) into sourceError_, where every
    // other Source-panel refusal is shown.
    void switchBiasTee(bool want);
    // A radio is open NOW and has a bias tee this application reaches -
    // biasTeePanel_.present on its own outlives a close.
    bool biasTeeReachable() const;
    // "kind|args" of the radio the key speaks for (gui::biasKeyRadio), and
    // whether an "on" switched now will be kept and restored at its next open
    // (gui::biasTeeWillRestoreOn) - what the dialog may promise, and when a
    // confirmation may be kept for the session.
    std::string biasKeyRadioNow() const;
    bool biasKeyMayRememberNow() const;
    // The radio's name as the confirmation dialog says it (API 0.3 8.3,
    // fact.biasTee.radioName): the stand-in's own words while it is active,
    // else the open radio's name; "" with none.
    std::string biasKeyRadioName() const;
    // THE CENSUS AND CAPTURE SEAM, like FOXSDR_FORCE_MUTE_BANNER: with
    // FOXSDR_FORCE_BIAS_KEY=accept (or =refuse) and no radio with a bias tee
    // open, the key is drawn over a STAND-IN bias tee that takes (or refuses)
    // every change, so tests/test_theme_census.cpp can place the key in every
    // theme and a capture can show it off, on and refused off the generator.
    // It never touches a radio: the moment a real one with a bias tee is open,
    // that radio's readback is what the key shows. READ ONLY BY run() FOR A
    // BOUNDED (--frames) RUN (gui::biasStandInFor), like FOXSDR_INPUT_SCRIPT:
    // an interactive launch never has a stand-in.
    cascade::gui::BiasStandIn biasStandIn_ = cascade::gui::BiasStandIn::None;
    bool biasStandInActive() const {
        return biasStandIn_ != cascade::gui::BiasStandIn::None && !biasTeeReachable();
    }
    bool biasStandInOn_ = false;
    // The installed source's converter key before any alias (a sound card
    // by its card - gui::soundCardConverterKey).
    std::string converterRawKeyNow() const;
    std::string converterRadioKeyNow() const;
    cascade::core::ConverterSetting converterForKey(const std::string& radioKey) const;
    void applyConverterForSource();
    double radioHzForSource(const std::string& kind, const std::string& args, double airHz) const;
    // The user changed the converter for the radio in use: remember it, apply
    // it, and keep the AIR frequency - the radio is retuned to what the new
    // setting makes of it. Only when the radio cannot go there (0 Hz or below,
    // or outside its published range) does it stay put, the counter relabel
    // and the note say what the radio reaches. An I/Q file always relabels.
    void changeConverter(const cascade::core::ConverterSetting& s);
    // "125 MHz up-converter" and its three siblings, translated.
    std::string converterName(const cascade::core::ConverterSetting& s) const;
    // WHAT THE CONVERTER ROWS READ OF THE ENGINE (API 0.3 8.3, window port
    // group 4): the facts fact.converter.alias / .modes / .upIgnored, and the
    // radio's own centre. The window's own rules, moved here.
    //   converterAliasState: "" (nothing to say), "notCarried" (a SoapySDR
    //     fallback opened without the native radio's converter, and none is set
    //     here yet) or "carried" (the fallback keeps it, and one is on). Not
    //     const: Pipeline::converter() takes the pipeline's lock.
    //   converterModesText: the FOXAPP_OP_SET_CONVERTER modes the source takes,
    //     comma-separated ("0,1,2"; "0,2" for a real-mode sound card; "" for an
    //     I/Q card, which takes no converter, so the rows are not drawn).
    //   converterUpIgnored: a stored Up for the open sound card is not used.
    //   converterRadioCentreHz: the radio's OWN centre readback, not the air
    //     figure (Pipeline::rawSource() is reached from the converter's file
    //     only - tests/test_converter_call_sites.cpp). Read once a pass into
    //     converterRadioCentre_, which the CONVERTERS list reads live.
    std::string converterAliasState();
    std::string converterModesText() const;
    bool converterUpIgnored() const;
    double converterRadioCentreHz();
    std::atomic<double> converterRadioCentre_{0.0};
    // A tune the converter could not deliver, or the radio refused or moved,
    // stated in AIR terms. "" when no converter is on (the plain sentences in
    // core/tune_control.hpp speak then).
    // `userShiftHz` (lane KM2): the tuning offset, added to every AIR figure printed (the request, the answer, the range's ends) so they are the dial's; "at the radio" stays the radio's.
    std::string converterTuneNote(double requestAirHz, bool refused, double answeredAirHz,
                                  bool isPluginPreset, double userShiftHz = 0.0);
    // The AIR centre a source switch carries to the next radio, or no value
    // when the installed source has none to give. Judged at the RADIO: a
    // readback at or below 0 Hz is a device that was never tuned, while the
    // air figure itself may legitimately be negative (see
    // DeviceOpenResult::keepCenterHz).
    std::optional<double> carriedAirCentre();
    // THE SAME RADIO UNDER ANOTHER KEY FOR THIS SESSION. When a native open
    // falls back to SoapySDR the dongle is the one the user chose, but its key
    // is the Soapy one; the alias maps that key to the native one so the
    // converter set for the radio still applies - and changes made while it is
    // open are kept under the native key, where the next native open looks.
    // Not saved: the next session makes the same decision again. Installed
    // only when the Soapy key has no ACTIVE converter of its own (an Off
    // record is none) and both keys name the dongle by the same serial
    // (gui::fallbackNamesTheSameDongle).
    std::map<std::string, std::string> converterKeyAlias_;
    // Soapy keys a fallback opened WITHOUT carrying the native radio's
    // converter, because nothing showed it was the same dongle; the Source
    // section says so (converterAliasNote). This session only.
    std::set<std::string> converterNotCarried_;
    // The air centre a converter change could NOT keep (the radio could not
    // follow it, so the counter relabelled), with the radio it was held for and
    // where that radio sat. The next change uses it instead of the relabelled
    // figure while the radio is still there, so off-then-on and a typo-then-
    // fix come back to the same station. Cleared by every source install.
    // (No default member initialisers: GCC refuses them on a nested struct
    // an std::optional member instantiates inside the class - see TestHooks.)
    struct ConverterHeldAir {
        std::string key;
        double airHz;
        double radioHz;
    };
    std::optional<ConverterHeldAir> converterHeldAir_;
    std::string resolveConverterKey(const std::string& radioKey) const;
    void noteConverterFallback(const std::string& nativeKey, const std::string& fallbackKey);
    std::map<std::string, cascade::core::ConverterSetting> converters_;

    bool& deviceRfNotchPresent_ = receivers_[0]->deviceRfNotchPresent_;
    bool& deviceRfNotch_ = receivers_[0]->deviceRfNotch_;
    bool& deviceDabNotchPresent_ = receivers_[0]->deviceDabNotchPresent_;
    bool& deviceDabNotch_ = receivers_[0]->deviceDabNotch_;
    bool& deviceHdrPresent_ = receivers_[0]->deviceHdrPresent_;
    bool& deviceHdr_ = receivers_[0]->deviceHdr_;
    bool& deviceAdcSwitchesPresent_ = receivers_[0]->deviceAdcSwitchesPresent_;
    bool& deviceDither_ = receivers_[0]->deviceDither_;
    bool& deviceRandomiser_ = receivers_[0]->deviceRandomiser_;

    // --- Native radios ----------------------------------------------------
    // Every radio one of our own drivers can open, from the eight enumerate*
    // functions. UNGATED and refreshed freely, unlike soapyDevices_: a native
    // enumeration reads SetupAPI properties and NEVER OPENS A DEVICE
    // (src/usb/usb_device.hpp rule 1), which is the exact rule the vendor
    // probe breaks and the whole reason scanSoapy() has a gate. It is cheap
    // enough to run on the GUI thread.
    //
    // TWO OF THE EIGHT ARE NOT USB AND ARE STILL IN HERE. enumerateSdrPlay()
    // asks the SDRplay service for its list, which is safe at any time for
    // the same reason rule 1 exists - it does not touch the bus. The Pluto's
    // row is not a discovery at all: a network cannot be walked, so
    // scanNative appends ONE row for it unconditionally, at the end, and that
    // row opens nothing until the user presses Open on an address. See
    // plutoUri_ and kPlutoDriverKey.
    std::vector<cascade::source::NativeDeviceInfo> nativeDevices_;
    // Their combo captions, composed once by scanNative(): the row label with
    // " (native)" appended. Stored rather than built per frame because the
    // combo hands ImGui a const char* that has to outlive the call.
    std::vector<std::string> nativeRowLabels_;
    // Dongles that are PRESENT but not bound to WinUSB - the DVB-T driver, or
    // no driver at all (problem code 28). They cannot be opened by anything,
    // so they are not offered as rows; the Source section says so in one
    // sentence instead, because "my dongle is not in the list" with no
    // explanation was the single worst thing this panel used to do.
    std::vector<cascade::usb::UsbDeviceInfo> nativeUnbound_;
    // A USB DEVICE VMWARE HOLDS (lane VM1, 0.99.120): what the last scan's bus read found. Replaced by every scan, so a scan after the device is gone clears it. The
    // sentence the Source section shows is made from it when the lists are built (fact.source.vmwareHold), with the saved radio's label when that radio is missing.
    cascade::core::radiosetup::VmwareHold vmwareHold_;
    // Reads the bus for it (testHooks_.usbBus, or the real bus when `real`), replaces vmwareHold_ and says it in the log ONCE per scan when it is held.
    void scanVmwareHold(bool real);

    // WHERE THE PLUTO IS. An InputText buffer rather than a std::string
    // because that is what ImGui edits, seeded from AppConfig::plutoUri at
    // restore and written back by currentConfig().
    //
    // It is an ADDRESS AND NOT A ROW, which is the whole difference between
    // this radio and the other seven: nothing is contacted until the user
    // presses Open, so choosing the Pluto row costs no network traffic, no
    // timeout and no wait - a user who has never owned one can select it,
    // read what it wants, and select something else.
    char plutoUri_[192] = "ip:192.168.2.1";
    // WHERE THE RTL_TCP SERVER IS (0.99.70): the Pluto's box in every respect (an address, not a row; nothing contacted until Open; seeded
    // from AppConfig::rtlTcpAddr and written back by fillConfig; committed as typed by FOXAPP_OP_SET_RTLTCP_ADDR). Its row's args are "rtltcp=" + this.
    char rtlTcpAddr_[192] = "127.0.0.1:1234";

    // WHAT THE SOURCE SECTION SAYS ABOUT THE SDRPLAY API WHEN THERE IS NO RSP
    // ROW TO SHOW. Composed by scanNative() from the driver's own pure
    // sdrPlayPanelAdvice(), so the sentence the user is given is the one a
    // test pins; empty when the API is installed and new enough, which is when
    // there is nothing to say. It covers BOTH ways an RSP goes missing - no
    // API and an API too old - which took the enumeration's recorded reason,
    // because the table's own version field is written only by a session that
    // got past the version gate. sdrPlayApiDetail_ is the loader's own account
    // of where it looked, shown dimmed underneath for whoever is helping.
    std::string sdrPlayAdvice_;
    std::string sdrPlayApiDetail_;
    bool sdrPlayRowsFound_ = false;
    // The label each SDRplay API row last showed, by its args (0.99.36). A
    // radio this process has selected is not in the API's list, so its row is
    // put back from here (source::withClaimedSdrPlayRows) under the name the
    // user picked it by.
    std::map<std::string, std::string> sdrPlaySeenLabels_;
    double& vfoBandwidthHz_ = receivers_[0]->vfoBandwidthHz_;
    std::string& sourceKind_ = receivers_[0]->sourceKind_;

    // WHAT THE CONFIG REMEMBERS, ONE SLOT PER FAMILY, and they are separate
    // on purpose. deviceArgs_ above is the LIVE device's args; these two are
    // the last Soapy device's kwargs and the last native device's args, kept
    // apart because the prefer-native rule needs both at once: it reads the
    // SAVED SOAPY args to learn "driver=rtlsdr, serial=00000001" and decide
    // whether a native row is the same dongle, and it must still have those
    // Soapy args to fall back to when the native open refuses the tuner. One
    // shared field would be overwritten by whichever family opened last, and
    // the fallback would then have nothing to fall back to.
    std::string cfgSoapyArgs_;
    std::string cfgNativeArgs_;

    cascade::gui::RememberedSource& restoreKeep_ = receivers_[0]->restoreKeep_;
    std::string& restoreKeepLabel_ = receivers_[0]->restoreKeepLabel_;

    std::string& deviceModel_ = receivers_[0]->deviceModel_;
    std::vector<std::string>& deviceAntennas_ = receivers_[0]->deviceAntennas_;
    std::string& deviceAntenna_ = receivers_[0]->deviceAntenna_;
    std::string iqOpenPath_;  // last successfully opened IQ file (persisted;

    cascade::core::Recorder& iqRecorder_ = receivers_[0]->iqRecorder_;
    cascade::core::Recorder& audioRecorder_ = receivers_[0]->audioRecorder_;
    std::string recordDir_;    // %USERPROFILE%/Documents/SDR-recordings
    std::string& recordError_ = receivers_[0]->recordError_;
    std::string& recordNotice_ = receivers_[0]->recordNotice_;
    double& iqRecordStartS_ = receivers_[0]->iqRecordStartS_;
    double& audioRecordStartS_ = receivers_[0]->audioRecordStartS_;
    double& iqRecordRateHz_ = receivers_[0]->iqRecordRateHz_;

    // --- Bookmarks state (P6) --------------------------------------------------
    // Loaded at startup from FreqManager::defaultPath() and saved after every
    // mutation — but ONLY when config persistence is enabled: hermetic runs
    // (empty configPath_, i.e. every --frames/--selftest CI run) leave
    // bookmarkPath_ empty and never read or write the user's bookmark file.
    cascade::core::FreqManager freqMgr_;
    std::string bookmarkPath_;   // empty = bookmark persistence disabled
    std::string bookmarkError_;  // red text in the Bookmarks section
    std::string bookmarkImportNote_;     // what the last import did
    // THE BOOKMARK LIST'S SAVE IS A WORKER'S (0.99.64, core/config_writer.hpp): the snapshot is taken on the pass, so the worker never reads the
    // list being edited; the write itself - the folder, the temp file, the flush, the rename - is the worker's. NEVER WAITS FOR THE DISK.
    // Its answer is collected on the pass it has come back (flushBookmarkSave), a failure in the words the synchronous save gave.
    cascade::gui::BackgroundSaver bookmarkSaver_{"bookmarks", &cascade::core::FreqManager::writeFile};
    // THE WATERFALL'S MARKERS (0.99.57; core/freq_markers.hpp), kept beside the bookmarks and saved the same way: markers.json, a save half a
    // second after a change is first seen (a note is typed a character at a time), the text taken on the pass and the write a worker's. The
    // list belongs to the engine so that the file's persistence is one thing with the bookmarks'; the markers' interface (the waterfall's
    // lines and the menu that drops one) is the window's, and it works the list through FOXAPP_OP_MARKER_* and reads it as FREQ_MARKERS (stub campaign
    // B10, engine_markers.cpp).
    cascade::core::FreqMarkers freqMarkers_;
    cascade::gui::BackgroundSaver markerSaver_{"markers", &cascade::core::FreqMarkers::writeFile};
    std::string markerPath_;
    std::string markerError_;
    unsigned markerSavedVersion_ = 0;
    double markerSaveDueS_ = -1.0;
    void flushMarkerSave(bool force);
    // At quit: the last saves waited for until `deadline` (the shutdown budget's one kSaveBound, shared - Engine::shutdownRelease's argument).
    bool drainListSaves(std::chrono::steady_clock::time_point deadline);
    bool bookmarkSaveDirty_ = false;
    double bookmarkSaveDueS_ = 0.0;

    bool& stereoEnabled_ = receivers_[0]->stereoEnabled_;
    // FOLLOW THE BAND PLAN'S MODE WHEN RETUNING (AppConfig::bandPlanFollowMode; FOXAPI_OP_SET_BAND_FOLLOW; fact.bandPlan.followMode).
    // Applied by followBandModeOnTune on the gestures that mean "take me there" - SET_FREQUENCY (the counter, a marker's Tune, the
    // palette, the web remote), a click on the spectrum (VFO_TO_ABSOLUTE) and a bookmark's tune (whose own mode then wins) - and
    // never on a wheel step, a drag, the scanner or a plugin's preset, which stay in the hand (core/band_mode.hpp says why).
    bool bandModeFollow_ = true;
    // The band's name when the mode moved, "" when it did not.
    std::string followBandModeOnTune(double toAbsHz);
    // "RETUNED FOR X, GO BACK" (lane E18; engine_retune_offer.cpp; FOXAPP_OP_RETUNE_UNDO, fact.retune.what / .radio). ONE step: where the radio was before the last
    // AUTOMATIC retune that moved it, kept until a hand on the tune (isHandTuneCommand) or until the radio is no longer where that retune left it.
    struct TunedState {
        double centreHz = 0.0;
        double offsetHz = 0.0;
        int mode = 0;
        double bandwidthHz = 0.0;
        double rateHz = 0.0;       // the source's sample rate: put back where the retune itself changed it (not part of sameTune)
    };
    struct RetuneOffer {
        bool have = false;
        bool settled = false;      // `after` has been read (a held retune is waited for)
        std::size_t slot = 0;      // the radio
        TunedState before, after;
        std::string what;          // what it was retuned for: the plugin, the mode or the band
        bool returning = false;    // GO BACK was pressed and the radio has not answered the old rate: the tune follows it; a hand on the tune drops it
    };
    RetuneOffer retuneOffer_;
    std::uint64_t retuneOfferVersion_ = 1;   // (the facts' fingerprint)
    TunedState tunedStateNow();                                           // the scoped radio's
    void noteAutoRetune(const TunedState& before, const std::string& what);   // call AFTER the retune; one that moved nothing is not noted
    void forgetRetuneOffer();
    void pollRetuneOffer();                                               // once a pass
    static bool isHandTuneCommand(const FoxCommand& c);
    static bool sameTune(const TunedState& a, const TunedState& b);
    FoxCommandResult retuneUndoOp(FoxCommandResult res);
    void putTuneBack(const TunedState& to);                              // the scoped radio's mode, passband and tune, at whatever rate it now has
    bool& nrEnabled_ = receivers_[0]->nrEnabled_;
    float& nrStrength_ = receivers_[0]->nrStrength_;
    bool& notchEnabled_ = receivers_[0]->notchEnabled_;
    float& notchFreqHz_ = receivers_[0]->notchFreqHz_;
    float& notchQ_ = receivers_[0]->notchQ_;
    bool& autoNotch_ = receivers_[0]->autoNotch_;

    // Band plan: OPTIONAL display data merged from
    // BandPlan::defaultDir() at construction. A missing directory is the
    // normal case for a run-from-build-tree session and is silent — there is
    // simply no overlay. A directory that EXISTS but fails to parse keeps its
    // reason here and shows it in the Display section, because that one is a
    // user-visible mistake worth reporting.
    cascade::core::BandPlan bandPlan_;
    std::string bandPlanError_;
    // The active plan's id and the menu of installed plans. The list is built
    // ONCE in loadBandPlan() rather than per frame: available() opens and
    // parses every file in the directory, which is fine at startup and at a
    // deliberate re-scan, and is not something to do sixty times a second
    // inside a combo box.
    std::string bandPlanSelection_ = "world";
    std::vector<cascade::core::PlanInfo> bandPlanChoices_;

    // Plugin host: scanned once at construction and on Rescan. Owns the
    // loaded modules, so it must outlive nothing in particular here — but it
    // is declared before the pipeline-dependent members so it unloads last.
    cascade::core::PluginHost pluginHost_;
    // GUI-side plugin capabilities: map targets, plugin windows, and THE HOST
    // SERVICES a plugin calls back through.
    //
    // DECLARED BEFORE pluginRunner_, so it is destroyed AFTER it, and the
    // three are torn down host-services-last: runner, then UI, then host. That
    // is the order detachAndUnloadPlugins() has always performed and the order
    // ~AppWindow now performs explicitly; this declaration is the net under
    // that, because reverse declaration order is what the destructor falls
    // back on and it used to have these two the wrong way round. A decoder's
    // destroy() may ask the host for the time (Survey Engine 0.1.0 does, to
    // timestamp the dwell it is finishing), and with the plugin UI destroyed first
    // that call reached a dead host: an access violation on Windows and an
    // abort inside libc++ on Android, both reported from the field on
    // 2026-09-16 from the same plugin at shutdown. (Since the pump move's step P3 the
    // WINDOW'S PluginUi is destroyed before the engine, after ~AppWindow has taken the plugin system down in
    // that order; the bridges it leaves behind answer "detached" - plugin_ui.cpp.)
    //
    std::shared_ptr<cascade::core::ReceiverSnapshot>& receiverSnapshot_ = receivers_[0]->receiverSnapshot_;
    // THE PLUGIN SYSTEM'S ENGINE HALF (the pump move's step P3). The API core - the grants, the stop set, the plugins' request
    // queues, settings, command keys and the request_tune records, all thread-safe by their own lock - is the ENGINE'S, created
    // here; the plugin UI (the track sources, panels and instruments the window polls, the basemap and the track-info client)
    // is the WINDOW'S, built over this core, and the engine never touches it: it posts a directive through pluginLink_ and the
    // window applies it on its own thread (core/plugin_directive.hpp; docs/engine-stage4.md, step P3).
    std::shared_ptr<cascade::core::PluginApiCore> pluginApi_ =
        std::make_shared<cascade::core::PluginApiCore>(rx().receiverSnapshot_);
    cascade::core::PluginDirectiveLink pluginLink_;
    // THE PLUGIN UI OF AN ENGINE WITH NO WINDOW (the table's headless engine, the tests that build an Engine alone): driven by
    // the engine itself, on the thread that posts, through the same apply() the window uses. Dormant - never rebuilt, never
    // polled - once a window has installed its applier (setPluginUiApplier), which is before its first scan.
    cascade::core::PluginUi headlessUi_{pluginApi_};
    // Drives the loaded decoders with real audio. Declared AFTER pluginHost_
    // and the API core / headlessUi_ so it is destroyed BEFORE them: the runner's destructor
    // calls each plugin's destroy(), which is code inside a module the host
    // unmaps and which may call a host service on its way out.
    cascade::core::PluginRunner pluginRunner_;
    // THE RUNNERS OF RADIOS 2 TO 8 (multi-radio engine, stage 6): slot n's decoder instances are fed the I/Q, the audio and the decoder taps of radio n+1 alone. Slot 0 is
    // pluginRunner_ above (radio 1, as it has always been); a slot is made when its radio is added and destroyed when it is removed. DECLARED HERE, after pluginHost_ and the
    // API core, so that they are destroyed before them - a decoder's destroy() is code in a module that is unmapped after, and may call a host service on its way out.
    std::array<std::unique_ptr<cascade::core::PluginRunner>, kMaxReceivers> radioRunners_;
    // --- Anonymous usage reporting (opt-in; see PRIVACY.md) ----------------
    // Counters for the session in progress, journalled to the config at exit
    // and sent at the NEXT start-up. Nothing here is transmitted unless the
    // user has turned reporting on.
    cascade::core::TelemetryReporter telemetryReporter_;
    // "Running now" beats: a minimal ping every five minutes while the app is
    // open, only while reporting is on. See HeartbeatSender in telemetry.hpp.
    cascade::core::HeartbeatSender telemetryHeartbeat_;
    bool telemetryEnabled_ = false;
    std::string telemetryInstallId_;
    // The stored Usage choice could not be read (core/config.hpp telemetryChoiceUnread): the switch is off, nothing is sent, and the save says so
    // rather than recording an "off" the person did not choose. A click on the switch clears it.
    bool telemetryChoiceUnread_ = false;
    std::string telemetryFirstRun_;      // see AppConfig::telemetryFirstRun
    std::string telemetryFirstVersion_;
    std::uint64_t telemetryLaunches_ = 0;
    std::uint64_t telemetryCrashes_ = 0;
    // HOW THE UNCLEAN EXITS ENDED (0.99.69, core/exit_cause.hpp). Moves with telemetryCrashes_ at every instant: an unclean exit found at
    // start-up is `unknown` at once and is refined to its class when the evidence has been read (exitCausePoll).
    cascade::core::ExitCounts telemetryExits_;
    // When THIS session began (epoch seconds), journalled for the next start-up to use as the lower edge of "the previous session's
    // reports"; and, while an unclean exit found at this start-up is still waiting for its evidence, when the session that ended began.
    std::uint64_t telemetrySessionStartedEpoch_ = 0;
    std::uint64_t exitCausePrevStart_ = 0;
    bool exitCausePending_ = false;
    // The previous session's reports and log, read on a worker (never a disk read on the pass's thread); the evidence an exit is
    // classified from. The window keeps a cache of its own for the diagnostics bundle.
    cascade::core::DiagHistoryCache exitHistory_;
    // Looks, once per pass while an exit is waiting, for the evidence.
    void exitCausePoll();
    // Writes the verdict's one log line, refines the counters and stops waiting.
    void exitCauseFinish(const cascade::core::ExitVerdict& v);
    // DISPLAY STALLS the window's hang watchdog classified, and THE FAILURES THAT ARE NOT CRASHES (0.99.64): the process's two ledgers,
    // armed and disarmed here by the usage switch, files beside config.json (core/telemetry.hpp StallLedger; core/health_events.hpp).
    std::shared_ptr<cascade::core::StallLedger> stallLedger_ = cascade::core::globalStallLedger();
    std::string telemetryLedgerPath_;   // beside config.json; empty = memory only
    std::shared_ptr<cascade::core::health::HealthLedger> healthLedger_ = cascade::core::health::globalLedger();
    std::string healthLedgerPath_;
    // WHERE THE PREVIOUS SESSION HAD GOT TO when it ended without finishing (0.99.119, core/telemetry.hpp exitPhaseWord): read once at start-up, sent in
    // this session's usage record, emptied at every edge of either data switch.
    std::string telemetryExitPhase_;
    // Radio 1's samples watch (receiver.hpp healthWatching_; each radio has its own), by the name the tests read.
    bool& healthWatching_ = receivers_[0]->healthWatching_;
    // The Patch page's radios opened and not yet seen to deliver: node -> driver kind.
    std::map<cascade::core::patch::NodeId, std::string> patchRadioWatch_;
    bool healthSoundNoted_ = false;     // the output has played this session
    // What moved in the counters healthPoll() reads for the recoveries a signal thread or a vendor call's worker meets.
    cascade::core::health::RecoveryWatch recoveryWatch_;
    // HOW FAR THIS SESSION GOT (core/health_events.hpp, Milestone): the once-a-second look at whether the radio's samples are flowing, and the rule
    // that makes the session "working" (field-early-warning, re-expressed here: master kept these in the window).
    cascade::core::health::WorkingClock workingClock_;
    cascade::core::SpectrumFrame workingProbe_;
    double workingLastSec_ = -1.0;
    // The counters recoveryWatch_ is fed from, as they stand now (the constructor takes the watch's baseline from them; healthPoll() feeds it).
    cascade::core::health::RecoveryReadings recoveryReadings();
    // Once per pass: the output's first play, each watched radio's first samples, and the recoveries nothing else may count.
    void healthPoll();
    // Starts the samples watch for the radio just installed in the scoped slot (rx(); kind: its driver key).
    void healthWatchSamples(const std::string& kind);
    // Counts a watched radio whose samples have arrived. The `settle` forms are for a radio about to be taken out: counted if they arrived, and the watch ends either
    // way, so every open is counted on one side or the other and never by the next source's samples.
    void countRadioSamples(Receiver& r);
    void settleRadioSamples(Receiver& r);
    // Says on the Source error line that an open, running radio has sent nothing for ten seconds, and takes the sentence off when that stops being true.
    void noteSilentRadio(Receiver& r);
    static void unsaySilentRadio(Receiver& r);
    void countPatchRadioSamples(cascade::core::patch::NodeId node);
    void settlePatchRadioSamples(cascade::core::patch::NodeId node);
    // --- THE RADIO REPORTS (wave 8; core/radio_reporter.hpp, docs/multi-radio-records/radio-reports-app.md) ---------------------------------------
    // Every radio that does not open is its own report; everything that happens to every radio is a journal event; the machine around them is
    // `session_env`; a first session is seen from inside it. All of it goes through core::radioreport::global(), which queues to disk and sends only
    // when radioreport::kRadioReportsLiveSend says so. The engine's part is naming WHICH radio (the requested device, never the receiver's current
    // one), WHEN (the points below) and never handing over a frequency, a path or a name: the reporter's scrub and its guard are the last line.
    std::string telemetryWindow_;                 // "new", "legacy" or "" (noteWindowKind)
    struct RadioJournalSlot {
        bool open = false;                        // a physical radio is open in this slot, and its key is `key`
        bool okSent = false;                      // its radio_open ok was said by the call site that opened it
        bool faulted = false;                     // the pipeline latched a fault while it was open
        bool faultDead = false;                   // and the driver said the device is dead (not merely faulted): the close's cause is `unplugged` or `fault`
        bool noSamplesDone = false;               // the "opened, no samples" look has been made
        bool streamNoteSent = false;
        bool adopted = false;                     // found open by the pass (a radio that was open when Usage reporting was switched ON), not opened by a call site: its first minute began before it was known
        cascade::core::radioreport::RadioIdentity rid;   // which physical radio (model, serial, key)
        std::string kind, args, faultReason;
        double openedAtS = 0.0;
        std::uint64_t readAtOpen = 0;
        // the minute's figures, summed until the stream event's window has passed
        std::uint64_t accRead = 0, accDropped = 0, accAbsent = 0;
        double accSec = 0.0, lastMinuteS = 0.0;
        std::size_t accHigh = 0;
    };
    std::array<RadioJournalSlot, kMaxReceivers> radioJournal_;
    // Seconds the pipeline was RUNNING in this minute (sampled by the pass), so a silent stream the user stopped inside the minute still counts.
    // On the heap: the Engine sits on a test's stack, and growing it by this much overflowed test_radio_reports_engine (0xC00000FD).
    struct RadioRun {
        double runningSec = 0.0, lastPassS = 0.0;
        // THE RATE THE STREAM WINDOW NOW BEING SUMMED RAN AT, looked at by every pass and at each minute's close. A window the rate changed in
        // holds samples of both rates and can be judged against neither, so it is not said (field data 2026-12-07: windows reported "under 90% of
        // the rate asked for" that had lost nothing, because they were compared with the rate chosen after them).
        double windowRateHz = 0.0;
        bool rateChanged = false;
        void noteRate(double hz) {
            if (!(hz > 0.0)) { return; }
            if (!(windowRateHz > 0.0)) {
                windowRateHz = hz;
            } else if (hz - windowRateHz > 0.5 || windowRateHz - hz > 0.5) {
                rateChanged = true;
            }
        }
        void newWindow(double hz) {
            windowRateHz = hz > 0.0 ? hz : 0.0;
            rateChanged = false;
        }
    };
    std::unique_ptr<std::array<RadioRun, kMaxReceivers>> radioRun_ = std::make_unique<std::array<RadioRun, kMaxReceivers>>();
    bool radioEnvSent_ = false;
    std::future<cascade::core::SessionEnv> radioEnvFuture_;   // the machine is read on a worker, once
    bool radioEnvPending_ = false;
    bool radioQuitting_ = false;
    bool radioFirstSessionSent_ = false;
    bool radioOpenedThisSession_ = false;
    // THE MODEL OF THE LAST REAL RADIO THAT OPENED THIS SESSION (0.99.120, owner's decision of 9 Dec 2026), for the usage record's `sdr` field: radio 1's, and the last one opened on any
    // other radio or on the Patch page for when radio 1 never opened one. The string is the sanitised model the open itself stored (serial and address already cut off), copied at the
    // moment of the successful open and never built again. Memory only; emptied by usageFamilyClear. A source that names no radio is remembered as the word "other", exactly as the usage record sent it while that source was open before 0.99.120.
    std::string usageModelRadio1_;
    std::string usageModelOther_;
    void noteUsageRadio(std::size_t slot, const std::string& model);
    bool radioSessionEndSent_ = false;
    std::uint64_t radioScans_ = 0;                // scans that landed this session
    std::uint64_t radioOpenFailures_ = 0;         // opens that failed this session
    std::vector<std::string> radioScanModels_;    // what the last scan listed: models only (never a serial, an address or a label that names a person)
    cascade::core::radioreport::Identity radioReportIdentity() const;
    void radioReportsStart(const cascade::core::AppConfig& cfg, const std::string& configDir);
    void radioReportsRefreshIdentity();
    void radioReportsPass();                      // once a pass, first radio's housekeeping: session_env, the first session, the beat's radios, every slot's state
    void radioReportsQuit();                      // the first step of the teardown: closes, the session's end, the last bounded send
    void radioReportsScanLanded(bool native, bool soapy);   // a scan landed: radio_found for each radio the scan listed, and what it listed
    void reportFailedOpen(const std::string& kind, const std::string& args, const std::string& reason, cascade::core::radioreport::Trigger trigger,
                          bool superseded, double requestRateHz, long long openMs, bool seriesRetry = false);
    void journalOpenStart(const std::string& kind, const std::string& args, cascade::core::radioreport::Trigger trigger, double requestRateHz);
    void journalOpenCounted(const std::string& kind, const std::string& args);   // a start that is not sent: only its ordinal (Event::countOnly)
    void journalOpenOk(const std::string& kind, const std::string& args, cascade::core::radioreport::Trigger trigger, double requestRateHz, long long openMs);
    // A Patch radio node's open that worked: the same "ok" event, for a radio that no receiver slot holds. `dev` is the radio, `airCentreHz` where it is tuned.
    void journalPatchOpenOk(const std::string& kind, const std::string& args, double requestRateHz, long long openMs, double airCentreHz,
                            const cascade::source::IqSource* dev);
    void journalSettingsAtOpen(const std::string& kind, const std::string& args);
    void journalOpenSuperseded(const std::string& kind, const std::string& args, cascade::core::radioreport::Trigger trigger, double requestRateHz, long long openMs);
    void journalCloseEvent(const RadioJournalSlot& j, const char* cause, double now);   // one radio_close for the radio a slot held
    // The window is the minute's own: `beganS` is where the figures' marks began and `readNow` the source's read count at the close, so the
    // window's length and its figures share one origin (a radio opened inside the minute counts from its open).
    void journalStreamMinute(std::uint64_t samplesRead, std::uint64_t samplesDropped, std::uint64_t samplesAbsent, std::size_t ringHighWaterSamples,
                             double beganS, std::uint64_t readNow);
    void journalRecovery(const std::string& kind, const std::string& args, const char* phase, const std::string& what, const std::string& reason, long long ms);
    // `firstSession`: the first-session record keeps its own rule (the radio open at the moment it is made); only the usage record names the last radio opened.
    cascade::core::TelemetryReport telemetrySnapshot(bool firstSession = false);
    // RULE R, USAGE FAMILY (0.99.115, brief 79): nothing that happened while Usage reporting was OFF is ever sent, even after it is turned ON again; while OFF nothing is collected, counted or
    // written for later sending; turning it ON starts from empty. ONE clearing function, run at every edge: StartOff (a start with the switch already off), Off (the switch turned off) and On
    // (the switch turned on, after the id is minted). It empties every accumulator that a later usage report, journal or ledger would read; the callers arm what is armed afterwards.
    enum class UsageEdge { StartOff, Off, On };
    void usageFamilyClear(UsageEdge edge);
    // RULE R, DIAGNOSTICS FAMILY: both edges of that switch (also at a start with it OFF: atStart), from applyInterfaceConfig. See the definition for what it empties.
    void diagnosticsFamilyEdge(bool on, bool atStart);
    // TWO COPIES (brief 83): see setConsentGuard. The Usage switch's edge as a click or an adoption of the disk runs it; the click writes the consent fields into the file (a merge) on a worker.
    void usageSwitchEdge(bool on, const std::string& idFromDisk, bool fromDisk);
    FoxCommandResult secondCopyUsageClick(bool on, FoxCommandResult res);
    void consentMergeAsync(const cascade::core::AppConfig& source, const std::vector<std::string>& keys, bool verifyAfter);
    void consentFillUsageFamily(cascade::core::AppConfig& c) const;
    bool consentAllowsSend(const std::string& url);
    void consentAdoptSwitches(const cascade::core::consent::Fields& f);
    // LANE E27, NO FILE ON THE CONTROL THREAD: the pass ASKS the watch's reader for a look and takes the answer on a later pass.
    void consentAsk(bool force);
    bool consentLookStillGood() const;                  // no click of this copy was being written, or made, since the look outstanding was asked for
    void consentVerifyAgainst(const cascade::core::consent::Fields& f);   // a second copy's re-check of its own click
    void consentAdopt(const cascade::core::consent::Fields& f);           // the holder follows the disk
    void consentStartMerges();                          // the clicks' writes that wait, on one worker, in the order clicked
    bool consentGuarded_ = false;
    bool consentHolder_ = true;
    std::string consentPath_;
    std::unique_ptr<cascade::core::consent::Watch> consentWatch_;
    std::atomic<bool> consentDirty_{false};            // a send was refused because the disk said OFF: the next pass looks at once
    std::atomic<std::uint64_t> consentGen_{0};          // moves when the holder adopted a change of the Diagnostics or update-check switch (the windows follow it)
    double consentLastPollS_ = -1.0;
    std::shared_ptr<std::atomic<int>> consentWrites_ = std::make_shared<std::atomic<int>>(0);
    // a copy without the lock re-checks a click of its own a few times (it lost to nobody unless two writes met in the same few milliseconds)
    struct ConsentVerify { int left = 0; double nextS = 0.0; std::string document; std::vector<std::string> keys; };
    ConsentVerify consentVerify_;
    bool consentMintPending_ = false;   // an identifier minted at the start has not been written into the file yet (consentStartWrites)
    bool consentLookAgain_ = false;     // a look was skipped because a click of this copy was still being written
    std::uint64_t consentTicket_ = 0;                   // the look asked for and not yet taken (0: none)
    std::uint64_t consentAskedAtWrite_ = 0;             // consentWriteSeq_ when it was asked for
    bool consentAskedWhileWriting_ = false;             // a click was being written when it was asked for
    bool consentAskedForced_ = false;
    bool consentLookNow_ = false;                       // a refused send asked for a look at once
    std::uint64_t consentSeenChange_ = 0;               // the watch's change count the pass last acted on
    std::atomic<std::uint64_t> consentWriteSeq_{0};     // rises with every click's write
    std::atomic<bool> consentSlowSaid_{false};          // the line about a file that does not answer is written once an episode
    // THE CLICKS' WRITES, IN THE ORDER CLICKED: one worker at a time takes them from the front, so an older click can never land after a newer one. The worker owns this (it may outlive the
    // engine, inside a file call). A worker that could not be made leaves its writes here, counted as being written; the pass and the quit's flush try again (never this thread's own file call).
    struct ConsentMerge { std::string document; std::vector<std::string> keys; };
    struct ConsentMerges {
        std::mutex m;                       // the list only, never across a file call
        std::vector<ConsentMerge> waiting;
        bool working = false;
    };
    std::shared_ptr<ConsentMerges> consentMerges_ = std::make_shared<ConsentMerges>();
    // What the window's own half said last (under interfaceHalfMutex_): a half that carries the same switch value as the one before it is the window carrying its state along, not a click.
    bool windowDiagLast_ = true;
    bool windowUpdateLast_ = true;
    double radioSessionBaseS_ = 0.0;              // the engine clock when this ON period began: session_end's `sessionSec` counts from here
    bool telemetryCleanExit_ = false;   // true only on the normal shutdown path
    double telemetrySessionStart_ = 0.0;                  // glfwGetTime at start
    // Time in the current mode. A plain "since" mark cannot be used here: the
    // accrual runs once per frame, and a per-frame delta truncated to whole
    // seconds is always zero, which is what kept modeSeconds empty.
    cascade::core::SecondAccrual telemetryModeAccrual_;
    std::map<std::string, std::uint64_t> telemetryModeSeconds_;
    std::vector<std::string> telemetryPanels_;
    // Called once per frame, so the seconds land against the mode that was
    // actually running rather than the last one selected.
    void telemetryAccrueMode();
    void telemetryNotePanel(const char* name);
    // (telemetryStartup, the usage journal's start-up, is public since stage 7c: it is declared with the engine's life, below.)
    // Builds this session's report into `cfg` for the next start-up to send.
    void telemetryJournal(cascade::core::AppConfig& cfg);
    // Rebuilds the report context out of state the application already has -
    // mode, source, rate, radio model, loaded plugins with versions. Nothing
    // here is re-derived.
    void refreshDiagContext();
    // Renders the context on every way out of a function that changes what it says (a source installed, a rate followed, the patch
    // page's radios started or stopped): a fault in the first moment after such a change is reported with the NEW state, not the
    // old one the 1 Hz pass had last seen (0.99.62 - three reports said `source: siggen`, `device-open: no` beside a log line
    // saying a radio had opened).
    struct DiagContextOnExit {
        Engine& e;
        ~DiagContextOnExit() { e.refreshDiagContext(); }
    };
    // The other software's DLLs in this process (0.99.69): what the watch has seen at start and since. Started by the first pass,
    // polled by every one (it writes a line for each module that arrives after the start scan).
    cascade::core::ForeignModuleWatch foreignModules_;
    // THE PASS RENDERS IT (window port group 14, part c): once at the end of applyConfig and then, from pumpAudio, at most
    // once a second - and only when what the context is made of (mode, source, rate, radio model, loaded plugins with
    // versions) has changed, so a settled pass allocates nothing. The window no longer calls refreshDiagContext: the
    // diagnostics bundle takes the block the pass rendered, and the crash handler prints the same bytes.
    void pumpDiagContext();
    std::uint64_t diagContextInputs();
    std::chrono::steady_clock::time_point diagContextAt_{};
    std::uint64_t diagContextHash_ = 0;
    bool diagContextHave_ = false;
    std::uint64_t diagContextRenders_ = 0;  // times the context was rendered (a test reads it: the gate and the hash)
    std::size_t diagPluginCount_ = static_cast<std::size_t>(-1);

    bool rxSet_ = false;
    double rxLat_ = 0.0;
    double rxLon_ = 0.0;
    // --- the GPS the position can be read from (0.86.0) ---------------------
    // The reader owns its thread and joins in its destructor; run() also
    // stops it at the top of the shutdown path so the join precedes the GL
    // teardown. gpsPort_ and gpsBaud_ are the persisted choice
    // (AppConfig::gpsPort / gpsBaud); gpsPortInput_ is the text field's own
    // buffer, one byte over the port layer's limit for the terminator, so
    // the field cannot hold a name the sanitiser would cut. gpsPorts_ is the
    // last enumeration, taken when the drop-down opened. gpsRefusal_ is the
    // one sentence shown when a fix the reader accepted was refused by
    // applyReceiverPosition - which cannot happen while both apply the same
    // predicate, and is shown rather than swallowed precisely so a day it
    // does happen is visible.
    cascade::core::GpsReader gpsReader_;
    std::string gpsRefusal_;
    // THE PATCH GRAPH the patch runtime runs. Replaced whole by
    // FOXAPP_OP_PATCH_SET_GRAPH (the Patch page's draft, a loaded document)
    // and edited in place only by the Engine's own patch runtime (a device
    // and centre named at the take-over, a centre or rate learnt from a
    // radio, START's and ALL OFF's switches). The window never writes it
    // (docs/engine-stage3.md OPEN 6).
    cascade::core::patch::Graph patchGraph_;
    cascade::core::patch::Graph patchEffective_;   // wire-a second pass: patchGraph_ with its bypassed parts spliced out; what compilePatchPlan() planned and the sets were built from
    // How many times patchGraph_ has been replaced by a NEW DOCUMENT
    // (FOXAPP_PATCH_GRAPH_DOCUMENT) - read by the window, whose draft edit of
    // the old document must not be put on top of the new one.
    std::uint64_t patchGraphEpoch_ = 0;
    // THE GRAPH'S VERSION (API 0.3 8.12): a counter that moves on every change
    // to patchGraph_ - a session's accepted edit, a document, and the patch
    // runtime's own (START's and ALL OFF's switches, a learnt centre, a device
    // named at the take-over). Starts at 1 for the empty graph, so 0 can mean
    // "no version" to a sender. It is published (fact.patch.version) in the
    // same block as the graph and the epoch, and a SET_GRAPH names the version
    // its draft was edited from (ival[1]), which is how the engine merges a
    // stale edit instead of overwriting what happened since.
    std::uint64_t patchGraphVersion_ = 1;
    // The last kPatchGraphHistory graphs, one per version they were noticed
    // at, newest last: what a stale base is merged against. Cleared by a
    // document (a new epoch's edits are never merged into the old one's).
    struct PatchGraphRecord {
        std::uint64_t version = 0;
        cascade::core::patch::Graph graph;
    };
    static constexpr std::size_t kPatchGraphHistory = 8;
    std::deque<PatchGraphRecord> patchGraphHistory_;
    // Notices a change to patchGraph_ made since the last notice (a graph
    // compare against the newest record, no allocation when nothing moved) and
    // gives it the next version. Called at every point a stale sender could be
    // merged against, and before every publish.
    void syncPatchGraphVersion();
    // THE PATCH RUNTIME'S STEP OF THE PASS (API 0.3 8.12): while the standard
    // window's patch view is showing (patchPageOpen_), the catalogue, the
    // transport, the radios, the compile and the sets; when the flag drops, the
    // close rule (the patch stops, the receiver gets its radio back). Between
    // pumpPlugins and pumpPublish, so the block published in the pass shows it.
    void pumpPatch();
    // The compile of the graph against the radios as they are, with the two
    // marks only an attempt can find (a radio that would not open, a plugin
    // that refused): Engine::patchPlan_.
    void compilePatchPlan();
    // THE PATCH VIEW IS SHOWING (FOXAPP_OP_SET_PATCH_PAGE_OPEN). True until a
    // window says otherwise: the view is the window's default face, so an
    // engine nobody has told must behave as the first frame of one that is
    // showing it.
    bool patchPageOpen_ = true;
    // THE WINDOW SHOWS A RUNNING PATCH WHEREVER THE PERSON IS (lane E38; FOXAPP_OP_SET_PATCH_PAGE_OPEN ival[1] = 1): a status-bar chip that opens the patch page and a Stop. For such a window a
    // running patch is NOT stopped when the view is left; it stops at STOP, at the receiver's choice of a radio the patch holds (the person is asked), or at quit. False for a window that says
    // nothing (the classic window, a remote client): leaving the view stops the patch, as ever.
    bool patchKeepRunning_ = false;
    // THE PATCH'S OWN TRANSPORT (0.99.18). Opening the page no longer starts
    // anything: START on the page opens the radios that are switched on and
    // takes the receiver's radio; STOP or ALL OFF closes them and gives it
    // back. Session-only - a patch never starts itself at launch.
    bool patchRunning_ = false;
    bool patchWasRunning_ = false;
    // This frame's compile() of the patch: what would be built, and every
    // reason it could not be. Recomputed while the page is open.
    cascade::core::patch::Plan patchPlan_;
    // WHAT THE RUNNING SET WAS BUILT FROM, as core::patch::dspSignature()
    // spells it. A new set is published only when this changes. It used to
    // be the rate and centre plus "anything was edited", which rebuilt the
    // set on every frame of a node drag; now that a set holds plugin
    // instances, that would restart every decoder sixty times a second.
    std::string patchDspSig_;
    bool patchWasOpen_ = false;
    // The installed decoder plugins as the patch sees them, parallel lists.
    // Rebuilt from the plugin host each frame the page is open (a dozen
    // records), and EMPTIED in detachAndUnloadPlugins() before any module is
    // unmapped - the API pointers point into those modules.
    std::vector<cascade::core::patch::DecoderInfo> patchCatalogue_;
    std::vector<cascade::core::patch::PluginApis> patchApis_;
    // Decoder nodes whose plugin returned no instance from create() in the
    // last build, so the node can say so rather than look ready.
    std::vector<cascade::core::patch::NodeId> patchRefused_;
    // Decoder nodes whose FIRST line since the last build has been logged.
    // One line per decoder per build goes to the application log - enough to
    // prove from a user's log that a patch decoder was fed and produced
    // output, without copying a busy decoder's whole stream into it.
    std::set<cascade::core::patch::NodeId> patchFirstLineLogged_;
    // Each decoder node's latest line and running count since the last
    // build, for its face on the canvas. Kept whether or not the node is
    // wired to a Text out, because a decoder working with nowhere to send its
    // text is still working, and the face is where that is visible.
    struct PatchDecoderFace {
        std::string last;
        std::uint64_t lines = 0;
        bool privateData = false;   // `last` is a private plugin's: a REMOTE session reads this face with no text
    };
    std::map<cascade::core::patch::NodeId, PatchDecoderFace> patchDecoderFaces_;
    // THE PATCH DECODERS' PICTURES (API 0.3 8.12, part 3): the newest picture of each picture-decoder node, kept until
    // the node leaves the graph or a patch document replaces it (NOT until the patch stops: the face keeps the last
    // picture, as it always has). The pumping thread's own map; what an interface reads is the immutable set built from
    // it (ApiImageSet, read_image), so nothing here is ever read from another thread. Each picture is moved in whole from
    // the decoder's runner (pumpDecoderOutput -> takePatchImage) and never written again.
    struct PatchImage {
        std::uint64_t id = 0;
        std::string caption;
        std::shared_ptr<const cascade::core::HostImage> image;
    };
    std::map<cascade::core::patch::NodeId, PatchImage> patchImages_;
    std::uint64_t patchImageLastId_ = 0;       // the last id given (ids start at 1 and are never reused)
    std::uint64_t patchImagesEpoch_ = 0;       // the graph epoch the pictures belong to
    bool patchImagesDirty_ = false;            // a picture arrived or went since the set was last built
    std::vector<cascade::core::patch::NodeId> patchImagesFresh_;  // nodes whose picture arrived this pass (room kept)
    void takePatchImage(cascade::core::patch::NodeId node, cascade::core::HostImage&& img);
    // Once a pass, in publishApiLists: pictures of nodes the graph no longer holds go (all of them with a new document),
    // the set read_image serves is rebuilt when anything moved, and the pass's arrivals are announced.
    void syncPatchImages();
    std::shared_ptr<const ApiImageSet> apiImages_;
    // GUI thread: rebuilds the two lists above from pluginHost_.
    void rebuildPatchCatalogue();
    // A DECODER COMPONENT FOLLOWS ITS PLUGIN'S CATALOGUE ID (lane E38, core/patch_plugin_follow.hpp): every pass that runs the patch step, before the plan is compiled, each Decoder node is
    // settled against the loaded modules - a file that an update removed is replaced by the same plugin's file, a plugin that is not fitted is said once. Changes patchGraph_ (a version of its own).
    void followPatchPlugins();
    std::set<std::string> patchNeedLogged_;   // "node|key" of the decoders already said to need a plugin that is not fitted (said once, until it is fitted or the node changes)
    // True when the node's Text output reaches a Text sink - the only way
    // its lines are shown in the Decoder output window.
    bool patchDecoderIsShown(cascade::core::patch::NodeId node) const;

    // --- the patch's own radios (0.99.17, app_window_patch_radios.cpp) --------
    // UP TO FIVE, EACH ITS OWN DEVICE. Every Radio node with a device chosen
    // runs a core::patch::PatchRadio while the page is open: its own device
    // open, reader thread, runner and spectrum. Keyed by node.
    std::map<cascade::core::patch::NodeId, std::unique_ptr<cascade::core::patch::PatchRadio>>
        patchRadios_;
    // What each running radio was opened AS ("<device key>@<rate>"), so a
    // changed device or rate reopens it and nothing else does.
    std::map<cascade::core::patch::NodeId, std::string> patchRadioOpenedAs_;
    // A hardware open in flight, per node. The open is a multi-second USB
    // walk, so it runs on a worker exactly as the receiver's own does.
    struct PatchRadioOpen {
        std::unique_ptr<cascade::source::IqSource> src;
        std::string label;
        std::string error;
        // The crystal correction the worker applied before the first tune (0.99.56): in the radio (radioPpm) or by retuning
        // (softwarePpm, with the memo of that first tune so the view reads it back exactly).
        double radioPpm = 0.0;
        double softwarePpm = 0.0;
        cascade::core::PpmMemo ppmMemo{};
        long long openMs = -1;   // how long the hardware open took, for the radio journal (-1: not a hardware open)
    };
    std::map<cascade::core::patch::NodeId, std::future<PatchRadioOpen>> patchRadioPending_;
    std::map<cascade::core::patch::NodeId, std::string> patchRadioPendingAs_;
    // The device key each pending open of a patch radio is opening (the node's own device when it was launched: the node may be changed while it opens).
    std::map<cascade::core::patch::NodeId, std::string> patchRadioPendingKey_;
    // PATCH OPENS STILL IN FLIGHT AFTER THE PATCH LET GO (radio holder fix, 0.99.114): patchStopAll hands a pending open to a detached thread, which waits for the
    // answer and drops it (closing the device). The radio is still being opened until that thread has returned, so the ledger keeps it held; the thread raises `done`
    // (a shared flag, no lock) when it has, and the next rebuildDeviceLedger forgets the entry.
    struct InFlightPatchOpen {
        cascade::core::patch::NodeId node = 0;
        std::string key;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<InFlightPatchOpen> inFlightPatchOpens_;
    // THE DEVICE KEY EACH OPEN PATCH RADIO WAS OPENED ON (review D3): the node may be re-pointed or deleted while its radio is open, and the pass closes the radio later than the
    // commands are applied, so the books hold the radio it HAS (set where patchRadios_ gets it, erased where it goes), not what the node names now.
    std::map<cascade::core::patch::NodeId, std::string> patchRadioOpenedKey_;
    // THE HAND-BACK WAITS (review D1): STOP found a patch open still on its worker for the very radio the receiver lent (inFlightPatchOpens_), so patchMainKeep_ stays and the
    // receiver gets its radio back (patchHandBackMain) on the first pass after that open has returned - never an open of it beside the detached one.
    bool patchHandBackWaits_ = false;
    bool inFlightPatchOpenHolds(const std::string& key) const;
    void patchHandBackMain();
    void patchHandBackWhenFree();
    // Why a radio is not running, when it tried and failed; drawn on its face
    // and turned into Problem::RadioFailed for the plan.
    std::map<cascade::core::patch::NodeId, std::string> patchRadioError_;
    // The "<key>@<rate>" that failed, so a radio that would not open is not
    // retried every frame - only when its device or rate is changed.
    std::map<cascade::core::patch::NodeId, std::string> patchRadioFailedAs_;
    // Decoder nodes that refused to start, per radio, merged into
    // patchRefused_ for the plan.
    std::map<cascade::core::patch::NodeId, std::vector<cascade::core::patch::NodeId>>
        patchRefusedBy_;
    // After the plan is compiled: make and drop speaker outputs, and publish
    // each running radio's set when it has changed.
    void patchPublishSets();
    // Per radio: what its running set was built from (radioSignature).
    std::map<cascade::core::patch::NodeId, std::string> patchRadioSig_;
    // Each speaker's output, and the output key it was made for.
    cascade::core::patch::DestTable patchDests_;
    // The slow-disk seams of a speaker's file (core/patch_audio.hpp). Empty in the application; a test binds ones that sleep.
    cascade::core::patch::DestSeams patchDestSeams_;
    std::map<cascade::core::patch::NodeId, std::string> patchDestMadeFor_;
    std::map<cascade::core::patch::NodeId, std::string> patchDestError_;
    // Each radio's newest spectrum, for its Spectrum parts and channel levels.
    struct PatchSpectrum {
        std::vector<float> db;
        std::uint64_t seq = 0;
    };
    std::map<cascade::core::patch::NodeId, PatchSpectrum> patchSpectra_;
    // THE RECEIVER'S RADIO, HANDED TO THE PATCH (owner: "when the patch panel
    // is running unpopulate the sdr from the main sdr software so it show
    // signal generator"). Opening the page switches the receiver to the
    // generator and remembers the radio here; closing the page opens it again.
    struct PatchMainKeep {
        bool valid = false;
        std::string kind;
        std::string args;
        std::string label;
        double rateHz = 0.0;
        // The receiver's AIR centre when the patch took the radio; no value
        // when it had none to give. May be below 0 Hz (see
        // DeviceOpenResult::keepCenterHz).
        std::optional<double> centreHz;
        // A lent SOUND CARD, as it was running when the patch took it - what
        // the hand-back reopens (gui::receiverSourceForPatch).
        cascade::source::SoundCardSettings card;
    };
    PatchMainKeep patchMainKeep_;
    // THE DEVICE LEDGER (engine/device_ledger.hpp, multi-radio stage 2): who holds which radio - a receiver slot, a patch radio node or the
    // transmitter - and the one limit on radios open in total. Rebuilt from the state above by rebuildDeviceLedger() on every patchReconcile (so it
    // cannot drift), after the receiver's radio has been lent. A patch radio node whose claim is refused is never opened, and
    // patchLedgerRefusal_ says why in words that name the holder ("in use by patch radio 3"); it is a fact (fact.patch.refusal.<node>).
    DeviceLedger deviceLedger_{kMaxReceivers};
    std::map<cascade::core::patch::NodeId, std::string> patchLedgerRefusal_;
    void rebuildDeviceLedger();
    // One device a patch Radio can be set to, for the inspector's list.
    struct PatchDeviceChoice {
        std::string key;     // core/patch_devices.hpp
        std::string label;
    };
    std::vector<PatchDeviceChoice> patchDeviceChoices() const;
    // THE I/Q RECORDINGS a Radio can play (0.99.40): every playable WAV in the
    // recordings folder and in FOXSDR_PATCH_SAMPLES's, read by
    // core::patch::listIqRecordings when a Radio's device list is opened or
    // "Look for radios" is pressed - never at launch, and never per frame.
    std::vector<cascade::core::patch::RecordingInfo> patchRecordings_;
    // What each file's header said, so reopening the list reads only files
    // that are new or changed (core::patch::RecordingProbeCache).
    cascade::core::patch::RecordingProbeCache patchRecordingCache_;
    void patchListRecordings();
    std::string patchDeviceLabel(const std::string& key) const;
    // Per frame while the page is open: take the receiver's radio, open and
    // close radios to match the nodes, make and drop speaker outputs, and
    // publish each radio's set when it has changed.
    void patchReconcile();
    std::vector<cascade::core::patch::RadioInfo> patchRadioInfos() const;
    // Stops every patch radio and drops every output. `restoreMain` then hands
    // the receiver its radio back.
    void patchStopAll(bool restoreMain);
    // The patch transport (0.99.18): the START/STOP key, the red ALL OFF,
    // what a change of running does, and each radio's own switch.
    void patchPressStart();
    void patchAllOff();
    void patchApplyRunning();
    // Every demodulator's squelch setting, handed to the runner of the radio
    // its channel is on - every frame, lock-free, so a drag is live.
    void patchPushSquelch();

    // --- THE TRANSMITTER (0.95.0) --------------------------------------------
    //
    // The TX thread, the modulator, the microphone and the radio all live
    // inside Transmitter; this is everything the PAGE needs and nothing more.
    //
    // NOTHING HERE CAN KEY IT. The key is decided by the engine API's rules
    // (core/tx_key_rules.hpp, API 0.2's THE KEY) for the session that asked
    // - a PTT that is a 2 s hold its interface re-asserts, a latch only a
    // LOCAL session may close, a remote PTT only with a local session's
    // consent - and the API host drives the Transmitter from them once a
    // pass (engine/fox_engine_api.cpp). None of it is persisted;
    // core/config.hpp says why at length.
    cascade::core::Transmitter transmitter_;
    bool transmitOpen_ = false;    // is the PAGE open
    mutable std::mutex frontEndFactsMutex_;
    FrontEndFacts frontEndFacts_;
    mutable std::mutex statusTextMutex_;
    EngineStatusText statusText_;
    mutable std::mutex configSnapMutex_;
    cascade::core::AppConfig configSnap_;
    // RULE R, the save at once: counted at every edge of a data switch, after the engine's own state has changed (consent command, diagnosticsFamilyEdge); publishConfig
    // reads it BEFORE it fills the snapshot and stores it with the snapshot, so a snapshot that carries number N includes edge N.
    std::atomic<std::uint64_t> switchEdges_{0};
    std::uint64_t configSnapEdges_ = 0;   // (under configSnapMutex_)
    // THE CONFIG AS LOADED (0.99.84 merge, 2026-10-21): publishConfig starts from it, so a field no half of this tree writes yet - the
    // ones master's 0.99.43-0.99.84 added and the merge has not re-expressed (docs/engine-merge-0.99.84.md: PPM, patch presets, plugin
    // sites, the per-radio gain memory ...) - goes back into the file as it was read instead of as a default. Every field a half DOES
    // write is overwritten by it. Written by applyConfig (the control thread's own call), read by publishConfig on the same thread.
    cascade::core::AppConfig loadedCfg_;
    // THE INTERFACE'S HALF (shell retirement R5): what the interface owns of the settings file, kept as a whole AppConfig of which only the
    // Interface and Shared fields (core/config_halves.hpp) mean anything. It starts as the config applyConfig was given - the half as loaded -
    // and is replaced by every FOXAPP_OP_INTERFACE_CONFIG; publishConfig puts it over the snapshot after fillConfig. `interfaceSpoke_` is
    // whether any interface has sent one: the Shared fields (dbMin, dbMax) are the engine's own until then. Under its own mutex: the op
    // writes it on the control thread, the table's fact reads it from whichever thread asks.
    mutable std::mutex interfaceHalfMutex_;
    cascade::core::AppConfig interfaceCfg_;
    bool interfaceSpoke_ = false;
    // ControlThreadOptions::diagnosticsDir, set by startControlThread: where the control watchdog's reports may go when the half says the
    // Diagnostics switch is on. Read and written on the control thread's own calls (the op and the start).
    std::string controlDiagDir_;
    // (servers_, the web server's and the CAT listener's host, is declared LAST - after api_ - so it is destroyed first.)
    // TESTS ONLY (an engine created through the table with testHooks=1): the
    // fault test.fault stands in for (published as FAULTED until RUN 1), and
    // the dummy load TX_OPEN "test:tx:dummy" installs. Empty / null in the
    // product.
    std::string testFault_;
    std::unique_ptr<cascade::source::IqSink> (*txSinkForTest_)() = nullptr;
    // TESTS ONLY: stands in for "make a PlutoTx and open it" on the open worker (a fake connect). Null in the product. Returns the sink, or null with the reason in `err`.
    std::unique_ptr<cascade::source::IqSink> (*txOpenForTest_)(const std::string& args, std::string& err) = nullptr;
    bool txOpenNoThreadForTest_ = false;   // TESTS ONLY: the worker cannot be started (std::async throws), to prove the pending flag is not left set
    // TESTS ONLY (test.rds, test.autoNotch, test.pilot; API 0.3 8.4): stand-ins
    // for what the DSP thread measures, which a hermetic engine on the signal
    // generator cannot produce - the RDS decoder's snapshot, the auto-notch's
    // readout, the stereo decoder's pilot lock. Read and written on the
    // pumping thread only. Off (the real pipeline's answer) in the product.
    bool testRdsOn_ = false;
    cascade::core::RdsSnapshot testRds_;
    bool testAutoNotchOn_ = false;
    bool testAutoNotchEngaged_ = false;
    double testAutoNotchHz_ = 0.0;
    bool testPilotOn_ = false;
    bool testPilotLocked_ = false;
    // TESTS ONLY (test.bandPlanDir): where the band plans are read from, when
    // not the folder beside the executable.
    std::string bandPlanDirForTest_;
    // The control thread (startControlThread).
    void controlLoop(std::chrono::milliseconds period, std::chrono::milliseconds floor, bool stepped);
    std::thread controlThread_;
    // Set by the control loop as its last act (after transmitter_.stop()),
    // so stopControlThread can bound its wait for the thread before joining.
    std::mutex controlExitMutex_;
    std::condition_variable controlExitCv_;
    bool controlExited_ = false;
    std::atomic<bool> controlRun_{false};
    std::atomic<std::thread::id> controlThreadId_{};
    std::atomic<bool> controlAbandoned_{false};   // stopControlThread let the thread go after kControlAbandonWait (see there)
    std::chrono::milliseconds controlAbandonWait_{10000};   // = kControlAbandonWait; a member so a test can shorten it
    cascade::core::HangWatchdog controlWatchdog_;
    bool controlWatchdogArmed_ = false;   // armControlWatchdog() has started it and stopControlThread() has not stopped it (the caller's thread only)
    std::atomic<std::uint64_t> controlPasses_{0};
    // TESTS ONLY: while true the control thread is parked at the top of its
    // loop - no pass, no tick, no heartbeat (tests/test_engine_control_thread).
    std::atomic<bool> controlParkForTest_{false};
    // TESTS ONLY: true while the free-running loop sits in that park (set by the loop itself, so a test that parks the thread knows
    // that no pass is in progress - a pass under a thread sanitizer can outlast any pause a test could judge it settled by).
    std::atomic<bool> controlParkedForTest_{false};
    // TESTS ONLY: the next pass first sleeps this long, uninterruptibly (a
    // bounded wait the thread cannot leave early), with controlInStallForTest_
    // set meanwhile.
    std::atomic<int> controlStallForTestMs_{0};
    std::atomic<bool> controlInStallForTest_{false};
    bool transmitSplit_ = false;
    double transmitSplitHz_ = 145.5e6;
    int transmitModeIndex_ = 0;    // dsp::TxMode
    int transmitInputIndex_ = 1;   // core::TxInput; 1 is TONE, and deliberately
    double transmitPowerDb_ = -89.75;
    double transmitToneHz_ = cascade::dsp::kToneDefaultHz;
    // LISTEN WHILE TRANSMITTING. Off by default: a receiver left unmuted on
    // the frequency it is transmitting on is a howl, and on a full-duplex
    // board like the Pluto the receiver really is still running. On is what
    // somebody working split, or listening to their own signal through a
    // second radio, actually wants.
    bool transmitMonitor_ = false;
    // The address the transmit radio is opened at. Seeded from the Source
    // section's own args when that is a Pluto, because the overwhelmingly
    // common case is one board doing both.
    std::string transmitArgs_;
    std::string transmitError_;
    // What a failed retune last wrote into transmitError_ (followTransmitFrequency), so the retune that succeeds can take it back; empty when none stands.
    std::string transmitRetuneNote_;
    // THE MICROPHONE'S OPEN, OFF THIS THREAD. Pa_OpenStream on an input is
    // waveInOpen, with the same missing timeout as the output side's
    // waveOutOpen that held this thread 57 s in the field, so the MIC key goes
    // through the same gate as audioOpen_ (bug hunt 2026-09-24,
    // audio-sink-02). Bound to Transmitter::microphoneOpener(), which owns the
    // microphone, so the worker can be abandoned at quit. Nothing on this
    // thread may query the microphone while inFlight() is true.
    cascade::gui::AudioOpen micOpen_;
    // Decoded output, newest last, bounded. The panel is a tail, not an
    // archive; the recorder is where a permanent copy belongs.
    std::deque<cascade::core::DecodedLine> decoderLog_;
    mutable std::mutex privatePluginsMutex_;
    std::shared_ptr<const std::vector<std::string>> privatePlugins_;
    // TESTS ONLY (reached through the friend): plugin names treated as private besides the loaded plugins' own flag; empty in a product run.
    std::vector<std::string> testPrivatePlugins_;
    static constexpr std::size_t kDecoderLogMax = cascade::engine::kDecoderLogMax;
    // THE ONLY MESSAGE COUNT THIS APPLICATION HAS. No decoder plugin reports a
    // message tally over the ABI and the runner keeps none, so the one
    // countable thing a decoder produces is a LINE of output, counted here as
    // pumpDecoderOutput drains it. Cumulative and never reset, so the status
    // column can difference it over a window; decoderLog_ itself cannot serve
    // (it is a bounded tail and drops its oldest entries).
    std::uint64_t decoderLinesTotal_ = 0;
    // THE ONE WAY A LINE ENTERS THE LOG: counted, then appended (the caller trims the tail). The count is in ROWS - a line longer than a list item holds is served as several
    // (core/decoder_wrap.hpp), and the DECODER_LINES ring takes "the rows the count says are new", so a writer that counted such a line as one would lose rows and repeat ids.
    void appendDecoderLine(cascade::core::DecodedLine line) {
        decoderLinesTotal_ += cascade::core::decoderRowCount(line.text.c_str());
        decoderLog_.push_back(std::move(line));
    }
    std::string pluginDir_;

    // --- Retirement enforcement (P11) -----------------------------------------
    //
    // WHY THERE IS A QUARANTINE STEP AND NOT JUST A RED ROW. A retired plugin
    // that is merely painted red is still mapped into this process: its
    // DllMain has run, its static initialisers are live, and its decoder
    // callbacks are one click away. The whole point of the feature is that the
    // stale CODE does not execute, so enforcement has to happen BEFORE
    // LoadLibrary, not after.
    //
    // PluginHost::scan() takes a DIRECTORY and loads every ".dll" in it (there
    // is no per-file load entry point, and plugin_host is fixed), so the only
    // way to keep one file out of a scan is to make it not look like a plugin
    // for the duration. rescanPlugins() therefore runs one ordered sequence:
    //
    //   unloadAll -> un-quarantine everything -> loadInventory (the disk is
    //   now complete, so reconciliation and planUpdates see the truth) ->
    //   blockedPlugins -> rename each blocked file to "<name>.dll.disabled"
    //   -> scan.
    //
    // The renamed file has no plugin extension, so PluginHost never sees it
    // and LoadLibrary is never called on it - not even once, not even at
    // startup. The rename is reversible and local: drop the floor (or update
    // the plugin) and the next rescan puts the name back.
    //
    // FAIL CLOSED on a failed rename. If a blocked file cannot be moved aside
    // (locked, read-only), the scan is SKIPPED entirely and the reason is
    // shown: loading every other plugin while the retired one loads with them
    // would be exactly the state this exists to prevent.
    static const char* pluginQuarantineSuffix();  // ".disabled"
    // Renames every "<name>.dll.disabled" back to "<name>.dll". A leftover
    // whose live name already exists (an update landed while it was aside) is
    // DELETED instead - it is a copy of a file this code renamed, and keeping
    // stale bytes around under a hidden name helps nobody.
    bool restoreQuarantinedPlugins(std::string& error);
    // Renames every currently blocked plugin file out of the scan's way.
    bool quarantineBlockedPlugins(std::string& error);
    // The manifest + cached policy, as of the last rescan and with the whole
    // directory present (see the ordering above). Everything downstream -
    // the red rows, the badge, planUpdates - reads THIS, not a fresh
    // loadInventory, so nothing ever plans against a quarantined file.
    cascade::core::PluginInventory pluginInventory_;
    std::vector<cascade::core::BlockedPlugin> pluginBlocked_;
    // PLUGINS THAT WOULD NOT LOAD, WAITING TO BE NAMED (0.99.119): "<catalogue id> <version> <reason word>" for the official catalogue's plugins only (a plugin
    // site's ids are not public). The first scan runs before the Usage switch has been read, so they wait for telemetryStartup (usageChoiceRead_); with Usage
    // off they are dropped, never kept for a later ON.
    std::vector<std::string> pluginsNotLoaded_;
    bool usageChoiceRead_ = false;
    void holdPluginsThatWouldNotLoad();      // the scan's refusals and the blocked ones, then the report below
    void reportPluginsThatWouldNotLoad();
    // Why enforcement could not be completed (red, above the list). Empty in
    // the normal case, which is every case where nothing is retired.
    std::string pluginEnforceError_;
    // What the catalogue currently offers over what is installed. Pure, cheap,
    // and empty until the user has fetched a catalogue this session - there is
    // no startup fetch, so an update can only ever be offered on request.
    std::vector<cascade::core::PluginUpdate> plannedPluginUpdates() const;
    // AppConfig::pluginLastUpdateCheck, stamped when a catalogue fetch
    // succeeds and persisted with the rest of the config.
    std::int64_t pluginLastUpdateCheck_ = 0;
    // AppConfig::pluginTuneAllowed. THIS is the durable copy of the grant, and
    // the API core holds the live one: a release (every rescan) drops its set
    // with the live modules, so the permission has to survive somewhere
    // that a rescan does not touch.
    std::vector<std::string> pluginTuneAllowed_;
    // AppConfig::pluginSettingsAllowed - the durable copy of the level-1
    // SETTINGS grant, for exactly the reason pluginTuneAllowed_ is one.
    std::vector<std::string> pluginSettingsAllowed_;
    // AppConfig::pluginTransmitAllowed - the durable copy of the level-2 TRANSMIT grant (stub campaign B13): kept here, saved by fillConfig, restored by applyConfig,
    // and pushed to the API core and the plugin runner (applyPluginTransmitGrants) the way the other two are. THE ENGINE'S: a grant is a decision about what may
    // key this radio, and it is made only by FOXAPP_OP_PLUGIN_TX_GRANT, a LOCAL op that is not on the web profile. It is worth nothing alone (the arming window is the other half).
    std::vector<std::string> pluginTransmitAllowed_;
    // AppConfig::pluginSettings - the durable copy of every plugin's own
    // settings. PluginApiCore holds the live one; applyPluginApi copies it
    // here whenever its generation moves, and currentConfig() saves this.
    std::map<std::string, std::map<std::string, std::string>> pluginSettings_;
    std::uint64_t pluginSettingsGen_ = 0;
    // AppConfig::pluginSettingsNames (0.99.118, core/plugin_settings_follow.hpp): the names each catalogue id's settings have been filed
    // under. followPluginSettingNames() judges the scanned modules against it and copies a renamed plugin's settings to its new name; it
    // does nothing until a configuration has been loaded (pluginSettingsLoaded_), because until then the store is not the file's.
    std::map<std::string, std::vector<std::string>> pluginSettingsNames_;
    bool pluginSettingsLoaded_ = false;
    void followPluginSettingNames();
    // The newest WARN or ERROR each plugin logged, by module file name, for
    // the notice on its plate. Session only, like the decoder output.
    struct PluginNotice {
        std::uint32_t level = 0;
        std::string text;
    };
    std::map<std::string, PluginNotice> pluginNotices_;
    // The plugins' marks, copied out of the core only when its sequence moves.
    std::vector<cascade::core::HostMarker> pluginMarkers_;
    // What plugins PREDICT (CascadeScheduleHint: the satellites plugin's next passes), for the user to pick into the schedule: copied when the API's counter moves.
    std::vector<cascade::core::PluginApiCore::HostScheduleHint> pluginHints_;
    std::uint64_t pluginHintsSeq_ = 0;
    std::uint64_t pluginMarkersSeq_ = 0;
    // AppConfig::pluginsStopped. The durable copy of "the user stopped this
    // plugin", by module file name, held here for the same reason the grants
    // are: PluginRunner and PluginUi are rebuilt on every source change and
    // cleared on every rescan, so the decision has to live somewhere neither
    // touches.
    //
    // 0.99.73 (stub campaign B2): the durable state is now HOW EACH PLUGIN RUNS, by plugin id (AppConfig::pluginRun); a stop is
    // `Stopped` in it, and the old file-name list is only migrated at the config's door (restorePluginRun; fillConfig writes it back).
    std::map<std::string, cascade::core::PluginRun> pluginRun_;
    // THE PLUGIN CONTAINMENT (see beginPluginContainment): the crash-loop breaker's plan for this start, the run ids the guard switched off this
    // session (the pass's cache of fault::isQuarantined: it reads no lock), a counter that moves whenever the picture changes (it is hashed into
    // the lists' fingerprint), and --safe-plugins.
    cascade::core::Containment containment_;
    std::vector<std::string> quarantinedIds_;
    std::uint64_t pluginFaultGen_ = 0;
    bool safePlugins_ = false;
    void installPluginLoadGate();
    void applyPluginQuarantines();
    // Each plugin's life, by id: whether it has been woken and when it was last wanted (core/plugin_run.hpp). Only the pass writes it.
    std::map<std::string, cascade::core::PluginLife> pluginLife_;
    // What the window reported it shows (FOXAPP_OP_PLUGIN_USE), by id: FOXAPP_PLUGIN_USE_* bits. The whole table, replaced by each report.
    std::map<std::string, std::uint32_t> pluginUseReported_;
    // THE "THIS COMPUTER IS SHORT" OFFER (lane TB1, 0.99.120; engine/engine_plugin_pressure.cpp, core/plugin_pressure.hpp). The program never closes a plugin
    // because processors are short: it tells the windows (fact.pluginPressure) and waits for FOXAPP_OP_PLUGIN_PRESSURE.
    cascade::core::PluginPressureAdvisor pressureAdvisor_;
    bool pluginPressureOfferOff_ = false;                 // AppConfig::pluginPressureOfferOff
    std::set<std::string> pluginPinnedThisSession_;       // ids set to ALWAYS by a press during THIS run (not the ones the settings file held)
    std::uint64_t pressureSerial_ = 0;                    // names the offer on show; moves whenever its content changes
    std::string pressureFact_;                            // the offer as the facts carry it ("" = none)
    std::int64_t pressureLastMs_ = -1;                    // the last reading's time (the pass reads at most four times a second)
    struct PressureCost { std::uint64_t costNs = 0; std::int64_t atMs = 0; std::uint32_t permille = 0; };
    std::map<std::string, PressureCost> pressureCost_;    // by plugin key: the last cost reading and the rate worked out from it
    std::vector<cascade::core::PluginRunner::IqWorkerState> pressureRows_;   // reused: nothing allocates on a quiet pass
    void updatePluginPressure(std::int64_t nowMs, const std::string& playingKey, std::size_t browserSessions);
    std::int32_t pluginPressureOp(std::int64_t what, std::int64_t serial, const std::string& ids);
    // The ids of the plugins set to AUTO and asleep, as pushPluginHoldSets last worked them out: what a directive carries to the plugin UI.
    std::vector<std::string> pluginDormantIds_;
    // A manual tune gives an audio-output decoder its first chance to play (an independent wake signal before it has an instance); the
    // lifecycle step consumes it.
    bool audioOutputTunePending_ = false;
    // The hysteresis, read from the environment on the first step (FOXSDR_DORMANT_AFTER_MS, else 30 s).
    std::int64_t pluginDormantAfterMs_ = -1;
    // Set by setPluginUiApplier: a window-less engine treats AUTO as pinned.
    std::atomic<bool> frontEnd_{false};
    // Set by expectFrontEnd (shell retirement R7): the host that built this engine will attach a window after its restore. Until it does, the engine
    // behaves as the window's engine always did - AUTO is a window's to ask for, the plugin UI's directives are kept and not built for nobody - and the
    // first attach consumes it.
    std::atomic<bool> frontEndExpected_{false};
    // apiPluginKeys_'s ids (core::pluginRunId of each key), the pass's lookup keys for the run maps above.
    std::vector<std::string> apiPluginIds_;
    // AppConfig::pluginMuteOverride. Held here for the same reason: the value
    // is a decision about a plugin, and the objects that act on it are torn
    // down and rebuilt underneath it.
    std::vector<std::string> pluginMuteOverride_;
    // What the mute policy is evaluated against, rebuilt whenever the plugin
    // set, a stop, or an override changes (see rebuildMuteStates).
    std::vector<cascade::core::MutePlugin> muteStates_;
    // Display names of the plugins currently holding the audio down. Empty
    // when nothing is. Read by the Sinks panel, the banner, the popup and the
    // web snapshot, so all four say the same thing.
    std::vector<std::string> mutedBy_;
    // Their module file names, in the same order. Kept beside the names rather
    // than looked up from them because the popup's Stop button must act on
    // EXACTLY the plugins the sentence above it named.
    //
    // Measured on the running application: stopping "every running plugin that
    // mutes" instead stopped AIS as well, which was running on a band 900 MHz
    // away and muting nothing - a dialog that said "ADS-B" and switched off
    // two decoders.
    std::vector<std::string> mutedByKeys_;
    // Was the receiver on a muting plugin's preset LAST frame. The popup fires
    // on the true -> false edge (cascade::core::tuneAwayEdge) and re-arms only
    // when this goes true again, which is what stops a modal reappearing on
    // every frame of a slow tune.
    bool mutePrevOnPreset_ = false;
    // The user tuned away and chose "Keep it running". The audio stays muted -
    // that is the model they were offered, sound comes back when the plugin
    // stops - and the banner stays up until it does, or until the tune returns
    // to a preset.
    bool muteKeptRunning_ = false;
    std::string quietPageKey_;   // FOXAPP_OP_QUIET_PAGE_PLUGIN (the Simple view), "" none: OR'd into the demodulator's mute only; no plugin's setting, not the person's mute, not the volume
    // WHAT THE POPUP IS ASKING ABOUT: the plugin names and keys captured when
    // the edge opened it, and never re-read from the live decision afterwards.
    // See cascade::core::advanceMutePopup for the measured failure that made
    // this a captured value rather than a call to muteSubjectText().
    cascade::core::MutePopupSubject mutePopup_;
    // Set when mutePopup_ goes open, consumed by the next drawMutePopup().
    // Deferred rather than calling ImGui::OpenPopup from the tune path because
    // the evaluation runs before the frame's windows exist, and a popup opened
    // against no ID stack is a popup that never appears.
    bool mutePopupQueued_ = false;
    // Bound on how many one-click presets a single plugin may put on the
    // panel. A plugin is third-party code and a list this long is not a menu.
    static constexpr std::uint32_t kMaxPresetsPerPlugin = 16u;
    // What the last preset click did, shown under the list — a receiver that
    // moved with no acknowledgement reads as a button that did nothing.
    std::string presetNote_;

    // --- The user's own presets (0.99.4) ---------------------------------------
    // AppConfig::userPresets, for every plugin (see core/user_presets.hpp for
    // what they are and why). Held here, like the plugin lists above, because
    // everything that acts on them is rebuilt underneath them.
    std::vector<cascade::core::UserPreset> userPresets_;
    // A SAVE OR A FORGET. Both end in rebuildMuteStates(), which replaces the
    // muteStates_ entry a preset bar is reading its keys from while it draws
    // them - so a press only submits a command (USER_PRESET_SAVE,
    // APP_USER_PRESET_FORGET_AT) and the edit happens at the top of the next
    // frame. `pluginFileKey` is the module file name (core::pluginKey); the
    // version-stripped key the list is stored under is derived from it when
    // the edit is applied.
    struct PendingUserPresetEdit {
        enum class Op { None, Save, Forget };
        Op op = Op::None;
        std::string pluginFileKey;
        std::size_t ordinal = 0;  // Forget only: which of that plugin's presets
    };
    // A save or a forget of the user's own presets, applied: a Save stores
    // the receiver's CURRENT tuning (absolute frequency, mode, channel
    // bandwidth) against that plugin, a Forget removes one. Reports what
    // happened in presetNote_. Reached only through applyCommand
    // (USER_PRESET_SAVE, APP_USER_PRESET_FORGET_AT), which the drain runs at
    // the top of a frame - the safe point these edits always waited for.
    void applyUserPresetEdit(const PendingUserPresetEdit& edit);

    // --- Plugin browser (P9) --------------------------------------------------
    //
    // THE PRIVACY PROMISE. Nothing here contacts the catalogue origin until
    // the user presses Browse. Not at startup, not when the section is
    // expanded, not on a config restore that remembers the browser was open.
    // The published catalogue's README makes that promise to plugin authors
    // and users, and a paid product has to keep it, so the ONLY caller of
    // startCatalogFetch() is a button.
    //
    // THREADING. Identical in shape to the Soapy scan/open pair above and for
    // the same reason: a catalogue fetch is a TLS handshake plus an HTTP
    // round trip, and an install is a multi-megabyte download — seconds of
    // blocking work that would otherwise freeze the window and stall the
    // radio. Both run on a worker via std::async; the GUI polls the future
    // once per frame (pollPluginAsync) and applies the result on the GUI
    // thread. The worker touches pluginRepo_ and nothing else the GUI reads,
    // except progress()/cancel(), which are atomics for exactly this.
    cascade::core::PluginRepo pluginRepo_;

    // Result carriers. The catalogue entries are COPIED out of the repo on
    // the worker thread so the GUI never reads pluginRepo_.entries() while a
    // transfer could be rewriting it.
    struct CatalogFetchResult {
        bool ok = false;
        std::vector<cascade::core::PluginCatalogEntry> entries;
        std::string error;
        // cacheCataloguePolicies() runs on the SAME worker, immediately after
        // a successful fetch: that call is the only moment a retirement floor
        // is ever written to this machine, and deferring it to "some later
        // fetch" would mean a user who browses once and never again is never
        // protected. It is done off the GUI thread because it re-hashes every
        // installed plugin. A failure here is reported, never swallowed - the
        // catalogue still loaded, but the policy the user just saw was not
        // remembered.
        std::string policyError;

        // The catalogue cache (0.99.72): the time of this read, whether the two cache files were written on the worker and why not when
        // they were not - a failed cache write is reported next to a catalogue that nevertheless loaded, like policyError. `parseReport`
        // is what parseIndex() dropped from the PUBLIC index and why (never the regional list's: that outcome is not disclosed). `pruned`
        // is how many cached pictures the catalogue no longer names that the worker deleted.
        std::int64_t readTime = 0;
        std::string cacheError;
        std::vector<std::string> parseReport;
        std::size_t pruned = 0;
        // A FAILED read brings the kept copy back (read on the worker, so the pass does no disk work): empty when there is none, or it was
        // unusable.
        std::vector<cascade::core::PluginCatalogEntry> keptEntries;
        std::int64_t keptTime = 0;

        // REGIONAL CATALOGUE outcome, for the CASCADE_PLUGIN_TEST hook only (reportPluginTestResult). "not-asked" - the default - covers
        // both "the public fetch failed" and "regionalWanted() said no". NEVER surfaced to an ordinary reader (a regional failure is
        // swallowed: the outcome itself would say which country answered) and NEVER logged - the facts are LOCAL.
        std::string regionalState = "not-asked";
        int regionalAdded = 0;
        int regionalDropped = 0;

        // THE PLUGIN SITES (0.99.74), read on this same worker after the official catalogue, one after another. `entries` is then the
        // MERGED list (official, regional, then every site's, official winning an id - PluginRepo::mergeSite), whether or not the official
        // read itself succeeded: when it did not, the official part is what was on screen (or the kept copy). `sitesDone` is false when no
        // site is configured, and then none of this was touched.
        struct SiteResult {
            std::string url;
            bool ok = false;          // read this time
            std::string error;        // !ok: the reason, verbatim
            std::vector<std::string> parseReport;
            int listed = 0;           // how many of its plugins the merge kept
            int hiddenSameId = 0;
            int hiddenOffHost = 0;
            std::int64_t readTime = 0;  // ok: now. !ok: the kept copy's time, 0 = none or unknown
            bool keptShown = false;   // !ok, and an earlier read or the kept copy is what is listed
            std::string cacheError;   // ok, but the kept copy could not be written
        };
        bool sitesDone = false;
        std::vector<SiteResult> sites;
    };
    struct PluginInstallResult {
        bool ok = false;
        std::string name;           // display name, for the report
        std::string installedPath;  // set on success
        std::string error;          // verbatim from PluginRepo on failure
        bool isUpdate = false;      // applyUpdate (records itself) vs install
        // recordInstall's failure, for a PLAIN install only. The file is
        // installed and verified either way; what failed is the manifest
        // write, which leaves the plugin unmanaged (and therefore fail-open,
        // never retired) until an install or a catalogue fetch repairs it.
        std::string recordError;
    };
    std::future<CatalogFetchResult> catalogFuture_;
    std::future<PluginInstallResult> installFuture_;
    bool catalogPending_ = false;
    bool installPending_ = false;
    std::string installBusyName_;  // shown in "Downloading <name>..."

    // Starts the catalogue fetch on a worker. https:// goes through
    // PluginRepo::fetchIndex; a path with no "://" scheme is read from disk
    // and parsed with the same parseIndex — see AppConfig::pluginCatalogueUrl
    // for why the local form exists and why it grants nothing extra.
    void startCatalogFetch();
    // Starts one install on a worker. Takes the entry BY VALUE: the worker
    // outlives the frame that spawned it, and catalog_ can be replaced by a
    // Refresh in the meantime.
    void startInstall(cascade::core::PluginCatalogEntry entry);
    // Starts ONE user-requested update on the same worker slot as an install
    // (PluginRepo has a single progress/cancel pair, so only one transfer runs
    // at a time). The plan's `entry` aliases catalog_, which a Refresh can
    // replace mid-transfer, so the worker takes its own COPY of the entry and
    // re-points the plan at it before calling applyUpdate.
    void startUpdate(const cascade::core::PluginUpdate& u);

    // --- ADD ALL PLUGINS (0.96.0) -------------------------------------------
    //
    // ONE RUN, MANY TRANSFERS, AND NOT ONE NEW CODE PATH FOR THE BYTES. The
    // store's key hands back a list of catalogue rows; this queue starts them
    // through startInstall / startUpdate one at a time, because PluginRepo has
    // a single progress/cancel pair and applies exactly one transfer at a
    // time. Everything a single FIT gets - the https rule, the byte cap, the
    // ABI test, the sha256, the manifest record, the rescan afterwards - a
    // module in this queue gets, because it IS a single FIT.
    //
    // IDENTIFIED BY CATALOGUE ID, NOT BY INDEX. A run outlives many frames and
    // a Refresh can replace catalog_ under it; an index would then name a
    // different module. An id that is no longer in the catalogue is recorded
    // as a failure with that reason rather than silently dropped.
    struct AddAllRun {
        bool active = false;
        std::vector<std::string> ids;
        std::vector<bool> isUpdate;
        std::size_t next = 0;  // the next id to start
        int installed = 0;
        int failed = 0;
        // {name, reason}, the reason verbatim and in English from whatever
        // refused it. Kept apart so the log gets the English and the panel a
        // translation of the same words (gui::trStoredReason).
        std::vector<std::pair<std::string, std::string>> failures;
        std::string currentName;  // what is moving right now
        std::size_t total = 0;
    };
    AddAllRun addAllRun_;
    // ONE RESCAN FOR THE WHOLE RUN (0.99.118): an install that finishes inside an ADD ALL / UPDATE ALL run does not rescan; this notes that one is owed,
    // and pumpAddAll does it once when the queue ends (or finds the run gone). `updatedInRun_` holds the files the run's updates wrote: the copies
    // they replaced are cleared after that rescan, which is when they are known (cleanUpAfterUpdate).
    bool rescanAfterAddAll_ = false;
    std::vector<std::string> updatedInRun_;
    // WHAT A RESCAN REMEMBERS OF THE LAST (core/plugin_repo.hpp InventoryHashCache): the control thread's, like pluginScans_.
    cascade::core::PluginRepo::InventoryHashCache inventoryHashes_;
    // Builds the queue from the store's own plan and starts it. Re-plans from
    // live state rather than trusting the plan the key was drawn from.
    // ADD ALL, planned HERE (core/add_all_plan.hpp, docs/engine-stage3.md
    // OPEN 5) from the catalogue and inventory. `acknowledgedId` is the one
    // module whose own notice tick is on in the store window (empty: none).
    // `updatesOnly` is the store window's UPDATE ALL key (0.99.72): the same queue with nothing to fetch in it (stub campaign B4;
    // FOXAPP_OP_STORE_ADD_ALL's ival[1]).
    // The one rescan a run owes, and the clean-up of the copies its updates replaced (pumpAddAll).
    void rescanAfterRun();
    void startAddAll(bool noticesAcknowledged, const std::string& acknowledgedId = {}, bool updatesOnly = false);
    // Starts the next module in the queue when the slot is free, and writes
    // the summary when the queue empties. Called once per frame, after
    // pollPluginAsync has had its chance to clear installPending_.
    void pumpAddAll();
    // What a finished run left behind: "23 installed, 0 failed", or the names
    // that failed with the reason each gave. Kept until the next run starts.
    std::string addAllSummary_;
    bool addAllFailed_ = false;

    // Consumes finished catalogue/install futures; called once per frame from
    // drawUi, right beside pollSourceAsync.
    void pollPluginAsync();
    // True if the catalogue entry's file name already exists in the plugins
    // directory, comparing against every record PluginHost produced — loaded
    // AND refused — and against the manifest's own records. A refused DLL
    // still occupies the name, so treating it as "not installed" would offer
    // an install that could not replace it; and a RETIRED plugin has been
    // renamed out of the scan, so the host has no record of it at all — the
    // manifest is what keeps it from looking uninstalled and sending the user
    // down an Install path when Update is the remedy.
    //
    // BY PLUGIN ID AND VERSION FIRST (0.99.72; stub campaign B4): an installed 1.8.0 makes the 1.8.1 entry an UPDATE, where the file-name test
    // alone called it not installed (the 1.8.1 file has never been on disk) and offered a second install. The records and the scan speak for it
    // (pluginInstallState); the file name is the second question - a file with the very name install() would write is in the folder.
    bool catalogEntryInstalled(const cascade::core::PluginCatalogEntry& e) const;
    // What the host scanned, as PluginRepo::installStateFor wants it (master's AppWindow::scannedModules): one row a module whose descriptor
    // was read, its catalogue id and source coming from the install record that names its file.
    std::vector<cascade::core::ScannedModule> scannedModules() const;
    // How an entry stands against the install records and the scan, by id, source and version.
    cascade::core::InstallState pluginInstallState(const cascade::core::PluginCatalogEntry& e) const;
    // The module file of the NEWEST scanned copy of this entry's plugin (id and source), else the host record under the name this machine's
    // build would be written as, else "" - what joins the entry to PLUGINS (fact.store.<key>.installedFile).
    std::string installedModuleFile(const cascade::core::PluginCatalogEntry& e) const;
    // WHAT THE INSTALL CHECKS READ OF THE FITTED MODULES, taken once for a whole list (lane E28). The one-entry forms above each walked every fitted module for
    // themselves - building its path and searching the install records - so a list that asked about every catalogue entry walked the modules up to four times an
    // entry, on the control thread, and the web status asked twice an entry on EVERY pass: with 112 modules and 140 entries a pass that had nothing to do took
    // 29 ms on a fast PC (tests/test_publish_cost.cpp). A caller that asks about MANY entries takes one view and hands it to each. Good until the next rescan.
    struct InstallView {
        std::vector<cascade::core::ScannedModule> scanned;   // scannedModules()
        std::vector<std::string> recordFiles;                // the file name of every host record, in the host's order
    };
    InstallView installView() const;
    bool catalogEntryInstalled(const cascade::core::PluginCatalogEntry& e, const InstallView& view) const;
    cascade::core::InstallState pluginInstallState(const cascade::core::PluginCatalogEntry& e, const InstallView& view) const;
    std::string installedModuleFile(const cascade::core::PluginCatalogEntry& e, const InstallView& view) const;
    const cascade::core::LoadedPlugin* installedPluginRecord(const cascade::core::PluginCatalogEntry& e, const InstallView& view) const;
    std::string pluginInstallBlockedReason(int idx, bool acknowledged, const InstallView& view) const;
    // WHAT THE LAST LIST REBUILD ANSWERED FOR EVERY CATALOGUE ENTRY, by the entry's index in catalog_: installed, and the install gate's reason with the notice
    // taken as read. The web status is filled on every pass and reads these. Whatever can change an answer is in the list fingerprint, and the rebuild that
    // rewrites them runs earlier in the same pass than the status is filled (publishReceiverState).
    std::vector<std::uint8_t> catalogInstalledListed_;
    std::vector<std::string> catalogBlockedListed_;
    // The HOST RECORD for a catalogue entry, or null when the host has none.
    //
    // Narrower than catalogEntryInstalled on purpose, and the difference is
    // the point: this answers "did the loader see this file", which is what
    // lets the store's data plate report loaded, refused, running and the tune
    // grant from the same record the fitted window uses. A RETIRED module is
    // installed and has no host record - it was renamed out of the scan - so
    // this returns null for one while catalogEntryInstalled still says true,
    // and neither answer is wrong.
    //
    // The pointer is into PluginHost's own vector and is valid only until the
    // next rescan; every caller uses it inside the frame that asked.
    const cascade::core::LoadedPlugin* installedPluginRecord(
        const cascade::core::PluginCatalogEntry& e) const;

    // THE INSTALL GATE, as one named predicate so the button, the tooltip and
    // the --frames diagnostic can never disagree about it. Returns the reason
    // Install must stay disabled for catalog_[idx], or an EMPTY string when it
    // may be clicked. `acknowledged` is the state of the legal-notice
    // checkbox; it is a parameter rather than a member read so the same
    // function answers "would this be installable if the box were ticked",
    // which is what makes the gate observable in a headless run.
    std::string pluginInstallBlockedReason(int idx, bool acknowledged) const;

    // Deletes one installed plugin (see drawPluginsSection for the
    // unload-first rationale) and rescans.
    void removeInstalledPlugin(const std::string& fileName);

    // Deletes one BLOCKED (retired or ABI-mismatched) plugin. Separate from
    // removeInstalledPlugin because a blocked plugin is not on disk under its
    // own name: it has been renamed aside with pluginQuarantineSuffix(), so it
    // needs PluginRepo::removeQuarantined rather than remove().
    void removeBlockedPlugin(const std::string& fileName);
    std::string pluginCatalogueUrl_;  // committed value (persisted)
    std::vector<cascade::core::PluginCatalogEntry> catalog_;
    // THE COMPANION SHELF'S STATES, computed on a worker and read here from memory (core/companion_state_cache.hpp; freeze B058596B: stateForEntry's file reads
    // were on the pass, twice per companion row per list rebuild). Ticked once a pass by publishApiLists; its generation is in the list fingerprint.
    cascade::core::companion::StateCache companionStates_;
    // How many times catalog_ has been replaced, cleared or pushed to (a fetch starting, a fetch landing or
    // failing, the test hook's entry): the list fingerprint hashes this one value for everything a catalogue entry
    // carries (API 0.3 8.9: author, licence, platforms, floor, size, the long texts), where hashing each entry's
    // texts every pass would cost far more than the lists are worth. Bumped at every write of catalog_.
    std::uint64_t catalogSeq_ = 0;
    std::string catalogError_;   // red: fetch/parse failure, verbatim
    std::string catalogStatus_;  // neutral: "N plugins in the catalogue"

    // WHICH CATALOGUE ROW IS SELECTED, AND WHETHER ITS NOTICE WAS TICKED, both
    // live in PluginStoreDeck now (selected, legalAck) - the store window owns
    // its own selection and clears the tick whenever that selection moves, so
    // consent given for one plugin can never be carried to the next. The two
    // members that used to hold them are gone rather than kept in step with
    // the deck: two copies of a consent flag is one copy too many.
    std::string installReport_;  // green: last successful install/remove
    std::string installError_;   // red: last failed install/remove, verbatim

    // =========================================================================================================================
    // THE STORE'S KEPT COPY, SITES, PICTURES AND CLEAN-UP (0.99.72 - 0.99.74; stub campaign B3, engine/engine_store.cpp)
    //
    // Master ran all of this in the window; it is the engine's now, because a headless engine serves a store too (its web page lists
    // the catalogue, fits and removes) and because every one of these is the network or the disk. NOTHING HERE WAITS ON EITHER IN
    // THE PASS: a read, a picture and a clean-up run on a worker each, and the pass only collects a finished one (pollPluginAsync).
    // ONE OF THEM AT A TIME - a catalogue read, a module download, a picture, a clean-up: PluginRepo has one progress/cancel pair, and
    // the clean-up edits the manifest a catalogue read edits (installed.json).
    // =========================================================================================================================

    // --- THE CATALOGUE CACHE AND ITS FRESHNESS (0.99.72) --------------------------------------------------------------------
    //   catalogueFromCache_  true while catalog_ is a kept copy; false once a read succeeded this session (and while catalog_ is empty);
    //   catalogueReadTime_   seconds since the epoch of the read behind catalog_ - the read's own time, or the time the cache file
    //                        recorded; 0 = no catalogue, or a kept copy whose time was not recorded (drawn as unknown, never as 1970);
    //   catalogueRefreshFailed_  the last read failed: catalogError_ is then a refresh that did not happen, and the rows are a kept copy
    //                        or an earlier read (as against a catalogue that LOADED with a warning beside it).
    // THE SESSION'S ONE AUTOMATIC READ and the rail chip's IDLE both mean "read THIS session": catalog_ non-empty AND NOT from the cache.
    std::int64_t catalogueReadTime_ = 0;
    bool catalogueFromCache_ = false;
    bool catalogueRefreshFailed_ = false;
    bool catalogueReadThisSession() const { return !catalog_.empty() && !catalogueFromCache_; }
    // Start-up: loads the kept copy into catalog_ (no network). One that cannot be used is ignored and said so in the log; nothing is
    // repaired or deleted.
    void loadCachedCatalogue();
    // REGIONAL CATALOGUE, for the CASCADE_PLUGIN_TEST report and the LOCAL facts only: never shown to an ordinary reader, never logged.
    std::string regionalState_ = "not-asked";
    int regionalAdded_ = 0;
    int regionalDropped_ = 0;

    // --- PLUGIN SITES (0.99.74) ----------------------------------------------------------------------------------------------
    // AppConfig::pluginSites, committed: the addresses of other people's index.json the store lists beside the official catalogue
    // (docs/THIRD-PARTY-SITES.md; the PLUGIN SITES block of core/plugin_repo.hpp holds the rules). Changed only by FOXAPP_OP_STORE_SITE,
    // which re-checks every request (PluginRepo::normaliseSiteUrl: https only, no credentials, at most kMaxPluginSites), and by the
    // configuration at start-up.
    std::vector<std::string> pluginSites_;
    // What the last read (or the kept copy) said of each site, in the same order.
    struct SiteStatus {
        std::string url;
        enum class State { NotRead, Kept, Read, Failed } state = State::NotRead;
        int listed = 0;
        int hiddenSameId = 0;
        int hiddenOffHost = 0;
        std::string error;
    };
    std::vector<SiteStatus> siteStatus_;
    // Start-up (and a configuration that names the sites): the kept copy of each site merged under the official part of catalog_, by the
    // rules a fresh read is merged by.
    void loadCachedSites();
    // ADD, applied: re-validates, adds and starts a read. False with `why` (English) when it refused. NOT under a read or a download.
    bool addPluginSite(const std::string& url, std::string& why);
    // REMOVE, applied: forgets the site and drops its entries from the list; what was installed from it stays installed. Its kept copy
    // is deleted on a worker.
    void removePluginSite(const std::string& url);
    // The index in catalog_ of the entry whose catalogue key (PluginRepo::catalogueKey) is `key`, or -1.
    int catalogIndexByKey(const std::string& key) const;
    // What a finished read said of each site; one anonymous line to the log.
    void applySiteResults(const std::vector<CatalogFetchResult::SiteResult>& results);
    // The sentence a site's plugin is refused with when it is asked for by a REMOTE session (the web page): English, like every reason in
    // installError_. THE ONE LITERAL for the install op and the web page's catalogue rows.
    static constexpr const char* kSitePluginDesktopOnly =
        FOX_TR_NOOP("plugins from sites you added can only be fitted from the plugin store on this computer");
    // WHICH PLUGIN THE TRANSFER IN FLIGHT / THE LAST INSTALL OUTCOME CONCERNS, by catalogue key (the id for an official plugin,
    // "<id>@<site label>" for a site's): the store draws FITTING... on that plugin's key and the outcome under that plugin's header only.
    std::string installBusyId_;
    std::string installResultId_;
    // THE NOTICES' ENGINE HALF (CASCADE_CAP_NOTICES, 0.99.118; core/plugin_notices.hpp): what the catalogue and the install records say of each installed
    // module, and the transfers a press brought. Read by the window through the plugin UI port and by NOTHING ELSE: no list, fact, report or log line carries it.
    cascade::core::NoticeBoard noticeBoard_;
    // The transfers of the run in flight: posted to the board as one batch when the whole run is over.
    std::vector<cascade::core::NoticeArrival> noticeRun_;
    // The kept copy of the official catalogue, read once (and only while no catalogue has been read this session) so that an installed plugin's legal notice is
    // there without a fetch.
    std::optional<std::vector<cascade::core::PluginCatalogEntry>> noticeKept_;
    void publishNoticeFacts();

    // THE NEWEST VERSION ON A PRESS (0.99.118, lane E33). Install, Update and the install-all / update-all key (FOXAPI_OP_STORE_INSTALL, FOXAPP_OP_STORE_UPDATE,
    // FOXAPP_OP_STORE_ADD_ALL, FOXAPI_OP_STORE_UPDATE_ALL) used to fit what the catalogue LAST READ named - after a publish since that read, the older version, or
    // an HTTP 404 for a file the server had already taken away. Now a press FIRST reads the catalogue again (the request CHECK AGAIN makes) and fits what that
    // fresh list names, the newest, never an intermediate one:
    //   - a read that fails fits nothing: installError_ says so in one line with the age of the list in hand, and the SAME press again goes on with that list (goOn_);
    //   - a read made less than pressFreshMs_ ago (the window's own, just before its notices sheet; a CHECK AGAIN) is not made again;
    //   - a download that answers 404, or whose checksum does not match the row, reads the catalogue ONCE more and tries the row it now has (retryFacts_ keeps what
    //     failed, so a list that still names the same build is reported as the failure it is, not tried again);
    //   - the op's num[0] != 0 is "go on with the list in hand": no read.
    // NOTHING HERE IS A BACKGROUND REQUEST: every read is the person's press, or the retry of a download that press started.
    struct PressRun {
        enum class Kind { None, Install, Update, AddAll };
        Kind kind = Kind::None;
        std::string key;             // Install, Update: the catalogue key
        bool acknowledged = false;   // Install: the notice tick; AddAll: every notice acknowledged
        std::string ackId;           // AddAll: the one module acknowledged by its own tick
        bool updatesOnly = false;    // AddAll: the UPDATE ALL key
        bool listInHand = false;     // the person chose to go on with the list in hand
        bool isRetry = false;        // this read follows a failed download
        std::string origError;       // isRetry: what the download said
        bool quiet = false;          // the program's own fetch (the street maps): no line in the store, no arrival notice, whatever happens
    };
    struct RetryFacts {
        std::string url, sha, error;
    };
    PressRun pressRun_;                         // a press waiting for its read
    PressRun lastPress_;                        // the single press whose transfer is in flight
    // THE PLUGINS FOXSDR PUTS IN BY ITSELF (core/own_plugins.hpp: the street maps, the aircraft decoder): the settings folder that holds their notes, which are to be looked at (once a run, and again when a setup is
    // finished), and whether the transfer in flight is that fetch.
    std::string streetMapsDir_;
    unsigned ownPluginsDue_ = 0;   // one bit for each of core/own_plugins.hpp kOwnPlugins still to be looked at in this run
    bool quietInstall_ = false;
    void pumpStreetMaps();
    PressRun goOn_;                             // a press whose read failed: the same press again goes on with the list in hand
    std::chrono::steady_clock::time_point goOnAt_{};
    std::set<std::string> pressRetried_;        // keys already retried in this press
    std::map<std::string, RetryFacts> retryFacts_;
    std::string attemptUrl_, attemptSha_;       // the download in flight
    std::uint64_t catalogueReads_ = 0;          // catalogue reads that have ENDED, whatever they said: fact.store.readSeq (the window waits on it after its own CHECK before a notices sheet)
    std::chrono::steady_clock::time_point lastReadOk_{};
    bool haveReadOk_ = false;
    int pressFreshMs_ = 30000;                  // a test sets it
    // Starts the press: the read first, or at once when the list is fresh or the person chose to go on with it. False: nothing started (a transfer is in progress).
    bool beginPress(PressRun run);
    // The read that a press waited for has ended.
    void continuePress(PressRun run, bool readOk);
    // The press's own action, against catalog_ as it stands.
    void runPress(const PressRun& run);
    // A download that failed with a 404 or a checksum that did not match: reads the catalogue once more, and the run goes on with the row it has then. True: the read started.
    bool armRetry(const std::string& error, const std::string& key);
    static bool retryableFailure(const std::string& error);
    std::string staleListLine() const;
    // Why the last STORE_SITE was refused (English; "" after one that was not): the SITES panel's red line. LOCAL (it can carry the address).
    std::string siteError_;

    // --- SCREENSHOTS (0.99.72) -----------------------------------------------------------------------------------------------
    // A plugin's pictures are fetched ONLY when asked for (FOXAPP_OP_STORE_PICTURES_WANT: the page of one plugin being opened - never for
    // the grid), one at a time, and NEVER while a catalogue read, a download or an ADD ALL run is in flight (those refuse to start while a
    // picture is). Each picture is tracked by its sha256 - the cache key, so a picture two plugins share is one request:
    //   Pending  queued or in flight;
    //   Ready    on disk at `path` (<plugins dir>/store-cache/<sha256>.png), its bytes hashed to the catalogue's digest;
    //   Failed   `reason`, verbatim and in English from PluginRepo.
    // Nothing is decoded here and nothing is drawn.
    enum class PictureState { None, Pending, Ready, Failed };
    struct PictureStatus {
        PictureState state = PictureState::None;
        std::string path;    // Ready only
        std::string reason;  // Failed only
    };
    struct ScreenshotFetchResult {
        std::string sha256;
        bool ok = false;
        std::string path;
        std::string error;
    };
    std::future<ScreenshotFetchResult> screenshotFuture_;
    bool screenshotPending_ = false;
    std::string screenshotInFlight_;  // the sha256 of the picture on the worker
    std::deque<cascade::core::CatalogScreenshot> screenshotQueue_;
    std::map<std::string, PictureStatus> pictures_;  // by sha256
    // Moves whenever pictures_ or screenshotQueue_ changes (the list fingerprint hashes it - nothing is rebuilt per pass).
    std::uint64_t picturesSeq_ = 0;
    // Queues every picture of the entry whose catalogue KEY is `pluginKey` that is not already Ready, queued or in flight; a Failed one
    // only when `retryFailed` (the page's first frame, not the sixty after it). A key the catalogue does not hold queues nothing, and a
    // site's picture whose address is not on the site's own host queues nothing either.
    void requestScreenshots(const std::string& pluginKey, bool retryFailed = false);
    PictureStatus pictureStatus(const cascade::core::CatalogScreenshot& s) const;
    // Starts the next queued picture when the slot is free. Called last in pollPluginAsync.
    void pumpScreenshots();
    // After a catalogue replaced catalog_: drops the status and the queue entry of every picture the new catalogue does not name.
    void forgetStalePictures();

    // --- CLEAN-UP OF OLD COPIES (0.99.49 - 0.99.72) --------------------------------------------------------------------------
    // THE ONLY FILES THIS DELETES are the OLD copies a scan turned off as another copy of a loaded, strictly newer, catalogue-recorded
    // plugin (core/plugin_cleanup.hpp: the rules are in supersededPlugins and nowhere else). The deletes run on a worker; a copy that
    // cannot be deleted now (Windows will not delete a mapped module) is queued in pending-removal.json for the next start.
    struct CleanupResult {
        cascade::core::PluginCleanupResult res;
        bool report = false;       // an old-copy clean-up: its sentence is the store's line (a site's kept copy removed says nothing)
        bool afterUpdate = false;  // an update's own clean-up: its sentence is added to the install report
    };
    std::future<CleanupResult> cleanupFuture_;
    bool cleanupPending_ = false;
    // What the last clean-up did (core -> gui::pluginCleanupReport), the store's line under its key.
    std::string pluginCleanupReport_;
    // Starts one clean-up of `which` on a worker; empty `which` does nothing. `afterUpdate` joins its sentence to installReport_.
    void startCleanUp(std::vector<cascade::core::SupersededPlugin> which, bool afterUpdate);
    // FOXAPP_OP_STORE_CLEAN_OLD 0: every old copy the last scan found (the key, once confirmed). Not under a transfer: an update in
    // flight is about to change which copy is the newest.
    void cleanUpOldVersionsConfirmed();
    // An update that succeeded takes the copies it superseded with it - for THAT plugin only: `installedPath` is the new file.
    void cleanUpAfterUpdate(const std::string& installedPath);
    // The queue the last session left (pending-removal.json), worked through once the first scan has run.
    void processPendingPluginRemovals();
    // FOXAPP_OP_STORE_CLEAN_OLD 1: REMOVE FILE on an orphaned module - the file is judged again against this engine's own scan (a row gone
    // stale removes nothing and says why).
    void removeOrphanedPlugin(const std::string& fileName);
    // The remover every delete above goes through (TestHooks::pluginRemove, else PluginRepo's).
    static cascade::core::PluginFileRemover pluginRemoverFor();

    // The store's tables (engine_store.cpp): the facts and the pictures list, built with the lists block.
    void buildApiListsStore(ApiListBlock& b, const InstallView& installed);
public:
    // Where a raised keyword alert is shown on the desktop (screen lane S4b: foxsdr-slint gives its real run the Windows notification, never a bounded run or a test; none by default).
    void setDesktopNotifier(std::shared_ptr<cascade::core::alerts::NotificationSink> sink);
    // What carries out a confirmed open of a plugin's page or folder; the system's own when never set. Both programs give a bounded (scripted) run the recording
    // stand-in (engine/wire_c_open.hpp), so no test run opens a browser or a file manager.
    void setPluginOpener(std::function<bool(const std::string& what, bool isFolder, std::string& why)> opener);
    // THE ONE PUBLISH (engine stage 2, docs/engine-stage2.md): fills a
    // PublishedState - FoxReceiverState and the app's extension - and the
    // /api/status text and lists from this window's members and the
    // pipeline, and publishes them to receiverSnapshot_, which the plugin host
    // API, the web server and CAT all read. Also copies the newest spectrum
    // frame for the browser (the members below). Called once per frame from
    // pumpPublish (drawUi's phase), unconditionally, after every command of the frame has landed
    // and before anything is drawn: the panel being collapsed must not stop
    // anyone being served.
    double publishReceiverState();
private:
    // Its two halves. Every read is a GUI-thread read, which is the contract
    // activeSource() and its readbacks require. `faultMessage` and `rds` are
    // read once by the caller and handed to both.
    void fillPublishedState(cascade::core::PublishedState& ps, const std::string& faultMessage,
                            const cascade::core::RdsSnapshot& rds);
    static void applyTrackFeedInfo(const TrackFeed& x, cascade::net::RadioStatus::Track& w);
    void fillStatusLists(cascade::net::RadioStatus& s, const std::string& faultMessage,
                         const cascade::core::RdsSnapshot& rds, std::vector<std::uint64_t>& bookmarkIds);
    // The runner's feeding keys, reused every frame (fillPublishedState), and
    // the last sink name a try-locked read answered (keepLastGoodName).
    std::vector<std::string> feedingKeysScratch_;
    std::string sinkNameLastGood_;

    cascade::core::Scanner scanner_;
    // --- Scanner state (P6) -----------------------------------------------------
    // The Scanner itself is a pure state machine (core/scanner.hpp); these
    // mirrors exist because ImGui edits by pointer. Defaults come from
    // Scanner::Params's own member initializers so the two can never drift.
    double scanStartMhz_ = cascade::core::Scanner::Params{}.startHz / 1.0e6;
    double scanStopMhz_ = cascade::core::Scanner::Params{}.stopHz / 1.0e6;
    double scanStepKhz_ = cascade::core::Scanner::Params{}.stepHz / 1.0e3;
    double scanDwellMs_ = cascade::core::Scanner::Params{}.dwellMs;
    double scanHoldMs_ = cascade::core::Scanner::Params{}.holdMs;
    double scanResumeMs_ = cascade::core::Scanner::Params{}.resumeMs;
    double scanListenMs_ = cascade::core::Scanner::Params{}.listenMs;
    // Readback (center + offset) right after the last scanner-commanded
    // retune. Any later frame where the live readback differs is a tune the
    // scanner did not make — a manual tune, and the user wins (scan stops).
    double scannerExpectedAbsHz_ = 0.0;
    bool scannerHasExpected_ = false;  // false until the scan's first retune

    // --- THE SCANNER'S LIST MODE (stub campaign B6, 0.99.60; engine_airband.cpp) ---------------------------------------
    // The scanner scans the TICKED ROWS of the frequency list, in frequency order, instead of its range, each tuned with its own mode and
    // bandwidth (core::Scanner's list mode, ScannerParams::list). SESSION-ONLY, as it always was: never in the config. While a list scan runs
    // it follows the ticks (scannerFrame): a row ticked or unticked restarts it from the first row, nothing ticked stops it.
    bool scanTicked_ = false;
    unsigned scanListVersion_ = 0;        // the list's version the running scan's list was read at
    std::vector<double> scanList_;        // ...and what it was (a version that moved with the same list restarts nothing)
    mutable unsigned tickedCountVersion_ = ~0u;   // the version tickedScanCount() last counted at
    mutable std::size_t tickedCount_ = 0;
    // The ticked rows' frequencies, ascending (the list is kept sorted), one per row.
    std::vector<double> tickedScanList() const;
    // How many rows are ticked: counted once a version of the list, not once a call.
    std::size_t tickedScanCount() const;
    // scanner_.configure(scannerParams()) with the list mode's bookkeeping kept in step, and the user-tune baseline re-armed.
    void configureScanner();
    // FOXAPP_OP_SCANNER_LIST. Returns the status; `why` is the sentence of a refusal.
    std::int32_t applyScannerListOp(const FoxCommand& c, std::string& why);
    // FOXAPP_OP_BOOKMARK_TICK and FOXAPP_OP_BOOKMARK_ADD_ROWS (engine_airband.cpp).
    std::int32_t applyBookmarkTick(const FoxCommand& c, std::string& why);
    // FOXAPP_OP_BOOKMARK_GROUP (master 0.99.93; engine_airband.cpp, beside the tick and the typed rows): add current in a group, move one, rename a group.
    std::int32_t applyBookmarkGroup(const FoxCommand& c, const std::string& text, FoxCommandResult& res, std::string& why);
    std::int32_t applyBookmarkAddRows(const FoxCommand& c, const std::string& text, FoxCommandResult& res, std::string& why);

    // --- THE AIRBAND MONITOR (stub campaign B6, 0.99.60 - 0.99.71; engine_airband.cpp) ----------------------------------
    // Several ticked AM and NFM channels off ONE radio (the one selected when LISTEN was pressed: airbandSlot_, since 0.99.121), mixed to the speakers, each behind its own squelch: core/airband_monitor.hpp
    // cuts them into blocks the radio's band can hold (planAirbandBlocks) and builds the set that plays a block (buildMonitorSet), and this runs
    // it on the pipeline's patch runner - the same runner, on the same radio, the patch page's receiver radio uses; the two are never on it at
    // once (the patch view that is showing stops the monitor, LISTEN closes the patch view first and waits for it to let go). With more than one
    // block a second core::Scanner, in list mode, walks the block centres: it stops where anybody is talking and moves on when the block has been
    // quiet for the hold time.
    //
    // ONE THREAD. Every member below belongs to the pass: the monitor is started, stopped and stepped by it and its figures are read by it. What
    // an interface sees is copied out once a pass (fact.airband.* in the list block, AIRBAND_CHANNELS in a block of its own).
    //
    // THE HEARD TIME HAS ONE WRITER. "Which ones are busy" - every second a channel's squelch is open while the monitor plays it - is added to
    // that row's heardSeconds in the frequency list, which the engine saves on a worker from a snapshot taken on this thread
    // (flushBookmarkSave). Nothing else ever writes the figure, and the channel names the row BY ID - the first ticked row on the frequency.
    struct AirbandChan {
        double freqHz = 0.0;
        double bandwidthHz = 0.0;
        std::string name;                 // the row that names it
        std::uint64_t rowId = 0;          // ...and that row's id: where its heard time is credited, and nowhere else
        bool open = false;                // its squelch is open now
        float levelDb = -200.0f;          // the level its squelch judges (-200: none reported)
        double pendingHeardS = 0.0;       // heard, not yet written to the list
    };
    // What a wanted row is: its name and its id.
    struct AirbandRow {
        std::string name;
        std::uint64_t id = 0;
    };
    // What the last published set was built as, per channel, read off the set as built - the monitor's own record of what it put on the air
    // (the test seam of the NFM de-emphasis and the mix levels; nothing in the product reads it).
    struct AirbandBuilt {
        double freqHz = 0.0;
        bool nfm = false;
        double deemphasisUs = 0.0;
        double mixLevel = 1.0;
        float squelchDb = 0.0f;
        cascade::core::patch::NodeId node = 0;
    };
    bool airbandListening_ = false;
    bool airbandStartPending_ = false;      // LISTEN was pressed with the patch view showing: waiting for the patch to hand the radio back
    // THE RADIO THE MONITOR IS ON (0.99.121, lane AB1; slot index, 0 = radio 1). There is still ONE monitor. LISTEN puts it on the radio selected when it is pressed
    // (a LISTEN with another radio selected moves it, stopping it on the old radio first); STOP, next block, above the noise, squelch, hold and tune one go to THIS radio
    // whatever is selected by then. Meaningful while airbandListening_ or airbandStartPending_; not saved (it starts on the selected radio).
    std::size_t airbandSlot_ = 0;
    // True while the monitor is on the radio the calling thread has scoped.
    bool airbandHere() const { return airbandListening_ && airbandSlot_ == scopedSlot(); }
    // The radio an Airband command works on: the monitor's while it listens or waits (except LISTEN, which goes to `selected`), else `selected`.
    std::size_t airbandCommandSlot(const FoxCommand& c, std::size_t selected) const;
    std::string airbandGroup_;              // the preset played ("" = every ticked AM or NFM row)
    std::string airbandNote_;               // what the monitor last said (a stop's reason, a refusal)
    float airbandSquelchDb_ = -55.0f;
    double airbandHoldS_ = 2.0;
    std::vector<AirbandChan> airbandChans_;                    // index for index with airbandPlanned_
    std::vector<cascade::core::MonitorChannel> airbandPlanned_;   // what the blocks were cut from
    std::vector<cascade::core::AirbandBlock> airbandBlocks_;
    std::size_t airbandBlock_ = 0;                          // the block on the air
    cascade::core::Scanner airbandScanner_;                 // walks the block centres when there is more than one
    cascade::core::patch::NodeId airbandFirstId_ = 0;       // the channel identities of the set on the air: firstId + member
    cascade::core::patch::NodeId airbandNextId_ = 0x40000000u;
    double airbandRateHz_ = 0.0;
    double airbandCentreHz_ = 0.0;                          // the readback after the last block tune
    bool airbandTuned_ = false;                             // a block has been tuned this session
    bool airbandTunePending_ = false;                       // a block's tune is still with the radio's lane: the block is built when it answers
    const void* airbandSourceDevice_ = nullptr;             // the radio the blocks were cut for...
    std::string airbandSourceKind_;                         // ...and its kind: a different one means cut them again
    std::uint64_t airbandBlocksSeen_ = 0;
    double airbandProgressS_ = 0.0;
    double airbandPublishedS_ = 0.0;
    double airbandLastFrameS_ = 0.0;
    double airbandFlushDueS_ = 0.0;
    unsigned airbandListVersion_ = 0;                       // the list's version the rows were last read at: the pass looks again only when it moves
    std::vector<AirbandBuilt> airbandBuilt_;
    // The live list's own copy (see ApiAirbandBlock).
    std::shared_ptr<const ApiAirbandBlock> apiAirband_;

    // The rows the monitor plays: ticked AM or NFM rows of the preset, one channel to a frequency - the FIRST ticked row on it names it and
    // gives it its mode and width. `rows`, when given, is filled index for index with the channels.
    std::vector<cascade::core::MonitorChannel> airbandWanted(std::vector<AirbandRow>* rows = nullptr) const;
    // FOXAPP_OP_AIRBAND. Returns the status; `why` is the sentence of a refusal (and `res.applied[0]` the state after: 0 idle, 1 listening, 2
    // waiting for the patch).
    std::int32_t applyAirbandOp(const FoxCommand& c, const std::string& text, FoxCommandResult& res, std::string& why);
    // FOXAPP_OP_PLUGIN_SETTING_EDIT (stub campaign B9, engine_plugin_settings.cpp): "<module file>\x1F<key>\x1F<value>" judged against the field the
    // module's own table declares and written through PluginApiCore::settingsUiSet. Returns the status; `verdict` is the core::SettingEditResult
    // (0 when accepted) and `why` its English.
    std::int32_t applyPluginSettingEdit(const std::string& text, double& verdict, std::string& why);
    // FOXAPP_OP_MARKER_DROP / _REMOVE / _CLEAR / _NOTE (stub campaign B10, engine_markers.cpp): the waterfall's markers (freqMarkers_), worked by number. Returns the
    // status; `why` is the sentence of a refusal and `res.applied` what the op says it carries.
    std::int32_t applyMarkerOp(const FoxCommand& c, const std::string& text, FoxCommandResult& res, std::string& why);
    // --- TIMED RECORDINGS (engine_schedule.cpp; docs/API.md 6.23) ---
    // The pure clock (core/schedule.hpp) holds the entries and decides; this engine turns its decisions into the commands a person would give.
    struct ScheduleRt {
        std::string state = "waiting";   // waiting, starting, recording, done, stopped early, missed, refused, skipped, disabled
        std::string note;                // the sentence for a refusal, an early end or a miss
        int radio = 0;
        bool audio = false, iq = false;  // what THIS entry started (and so what it ends)
        bool tuned = false, restore = false, modeChanged = false, bandwidthChanged = false;
        double prevCentre = 0.0, prevOffset = 0.0, prevBandwidth = 0.0;
        std::uint32_t prevDemod = 0;
        int passes = 0;
        std::int64_t startedUnixMs = 0;
    };
    cascade::core::sched::Runner schedule_;
    std::map<std::uint32_t, ScheduleRt> scheduleRt_;
    std::uint32_t scheduleNextId_ = 1;
    std::atomic<std::int64_t> scheduleClockMs_{0};   // the test hook's clock (unix ms); 0 = the system's
    std::uint64_t scheduleVersion_ = 1;               // moves with any change of the list, a state or a note (the fact block's fingerprint)
    void pumpSchedule();
    // MACROS (engine_macros.cpp; docs/api-0.3-additions.md 9.34): the model's player, pumped on the Back part of every control pass.
    void pumpMacros();
    // THE FREQUENCY LOCK (FOXAPP_OP_RADIO_LOCK, engine wiring W2; Receiver::tuneLocked_): which commands it refuses, and the fingerprint counter of its facts.
    static bool isTuningCommandOfLock(const FoxCommand& c);
    // THE STEREO SYSTEM (FOXAPP_OP_SET_STEREO_SYSTEM, engine wiring W2): run once a pass for every radio, under its scope, after its retune is polled.
    // VFO A / B (engine serial lane A, row T6; engine_vfo.cpp): the radio's own tune is the active letter's, Receiver::vfoOther_ is the other letter's register; this swaps them (the active
    // radio's frequency, mode and bandwidth against the register's) and retunes. Used by FOXAPP_OP_VFO_SELECT and VFO_SWAP, under the radio's scope.
    void vfoExchange();
    // HOT-PLUG (engine serial lane A, row R10; engine_hotplug.cpp; core/sys_device_watch.hpp): one watcher per engine; the settled callback sets atomics and pumpHotplug (the control pass) acts.
    void pumpHotplug();
    std::atomic<int> hotplugArr_{0};
    std::atomic<int> hotplugRem_{0};
    std::atomic<bool> hotplugSettled_{false};
    int hotplugBursts_ = 0;
    int hotplugArrivalsTotal_ = 0;
    int hotplugRemovalsTotal_ = 0;
    std::uint64_t hotplugVersion_ = 1;
    std::unique_ptr<cascade::core::sys::DeviceArrivalWatcher> hotplugWatch_;   // (declared last of these: destroyed first, its thread joined before the atomics go)
    // RADIO HAND-OFF (field fix A2; engine_handoff.cpp): the state is behind a shared pointer so the pipe's thread and the workers never outlive what they touch.
    struct HandoffImpl;
    std::shared_ptr<HandoffImpl> handoff_;
    std::uint64_t handoffVersion_ = 1;
    void offerHandoff(const std::string& kind, const std::string& args, double requestRateHz, int row);   // a radio failed to open BUSY (once per failed open, never per retry)
    bool handoffAnswer(bool move);               // FOXAPP_OP_RADIO_HANDOFF: false when no question is open
    void pumpHandoff();                          // the control pass
    void handoffRadioRemoved(std::size_t slot);  // RADIO_REMOVE: a question about that radio goes with it
    void handoffFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    // TUNER POOLING (engine serial lane A, row R19; engine_pool.cpp, core/tuner_pool.hpp): the claim and the release; the fingerprint counter of fact.radio.<n>.claimed.
    FoxCommandResult claimChannel(const FoxCommand& c);
    FoxCommandResult releaseChannel(const FoxCommand& c);
    std::uint64_t poolVersion_ = 1;
    // THE FM MULTIPLEX TAKE (engine serial lane A, row D4; engine_mpx.cpp): start, stop (also at the radio's end), and the fingerprint counter of fact.radio.<n>.mpx.
    void pumpPpmAuto();   // (R18) once a pass: one pilot reading per radio per 100 ms into the measurements that are running
    void stopIfRecording();   // (P4)
    void stopMpxRecording();
    std::uint64_t mpxVersion_ = 1;
    std::uint64_t ppmAutoVersion_ = 1;
    void pollStereoSystem();
    std::uint64_t stereoSystemVersion_ = 1;
    // RECORDING FILE NAMES FROM A TEMPLATE (engine_recname.cpp; FOXAPP_OP_SET_RECORD_NAME, engine wiring W2).
    std::string recordNameFilePath() const;
    void loadRecordName();
    std::int32_t applyRecordNameOp(const FoxCommand& c, const std::string& text, std::string& why);
    void applyRecordName(cascade::core::Recorder::OpenRequest& req, cascade::core::Recorder::Opener& open);
    std::string recordNameTemplate_;
    bool recordNameLoaded_ = false;
    std::uint64_t recordNameVersion_ = 1;
    std::string recordNamePathForTest_;   // TESTS ONLY (through the friend): the file to use instead of the per-user folder's
    std::uint64_t radioLockVersion_ = 1;
    // wire-c begin (wiring lane C; engine_wire_c.cpp, wire_c.hpp): the op block 0x8A00-0x8AFF, its facts and its pump
    cascade::engine::wirec::State& wireC();
    std::int32_t applyWireC(const FoxCommand& c, const std::string& text, FoxCommandResult& res, std::string& why);
    void wireCFacts(const std::function<void(const std::string&, const std::string&)>& fact);
    std::uint64_t wireCVersion();
    void pumpWireC();
    // The RDS log (engine lane E1, core/rds_log.hpp): called from the publish with the snapshot it already holds; a change of the station name, programme type or radio text
    // of a radio becomes one queued line when the user's switch is on. Control thread only; does no file work.
    void observeRdsForLog(int radio, const cascade::core::RdsSnapshot& rds);
    void wireCShutdown();
    // sessions (0.99.121, RB1; engine_session.cpp): sound and the map's objects recorded together, the rolling buffer and the player. sessionRt_ is made on first use: an engine
    // that never records a session (the buffer off, no op sent) never makes it, and pumpSession() then costs one setting read.
    FoxCommandResult applySession(const FoxCommand& c, const std::string& text, FoxCommandResult res);
    void pumpSession();
    void sessionReconcile();
    void sessionFacts(const std::function<void(const std::string&, const std::string&)>& put) const;
    void sessionShutdown();
    std::shared_ptr<void> sessionRt_;
    // The recorder a plugin may ask for (plugin_abi.h recorder_start / recorder_stop): drained once a pass; one take per radio, remembered by radio slot -> plugin client.
    void wireCPluginRecorder();
    std::map<std::size_t, std::size_t> wireCPluginTakes_;
    // a start asked for while the radio's previous file is still being closed waits (up to about two seconds) rather than being queued by the recorder, which would lose its label
    struct WireCDeferredStart {
        cascade::core::PluginApiCore::RecorderRequest req;
        int passes = 0;
    };
    std::vector<WireCDeferredStart> wireCDeferred_;
    std::set<std::string> wireCHelperConsent_;   // catalogue keys the user has consented to install the helper program of (this run only)
    std::string wireCStartLabel_;   // the label of the take being started, for applyRecordName (empty = a user's take)
    void wireCLabelTake(cascade::core::Recorder::OpenRequest& req);
    bool wireCRecordingBusy() const;
    void wireCResumeAction();
    // The resource facts ("perf.cpu_percent" ...), read at the call (fox_engine_api.cpp, a friend); false for a key that is not one.
    bool wireCLiveFact(const std::string& key, std::string& value);
    std::vector<std::size_t> wireCStoreOrder();   // the order the store's list is built in (key store.sort; the catalogue's own order by default)
    std::unique_ptr<cascade::engine::wirec::State> wireC_;
    std::mutex wireCMutex_;
    std::uint64_t wireCVersion_ = 1;
    std::uint64_t txSettingsSeen_ = 0;   // the settings' version the transmit settings were last read at (pumpWireC)
    std::string wireCFolderForTest_;   // TESTS ONLY (through the friend): the folder wirec.json lives in, instead of the per-user one
    // wire-c end
    void loadMacros();
    std::int32_t applyMacroOp(const FoxCommand& c, const std::string& text, std::string& why);
    void macroFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    std::string macrosFilePath() const;
    std::int64_t macroNowMs() const;
    // wire-b begin: the measurement / radio-source wiring lane (engine_wire_b.cpp, wire_b_*; operation block 0x8900-0x89FF). One state object for all of it.
    std::shared_ptr<WireBState> wireB_;
    std::uint64_t wireBVersion_ = 1;   // moves whenever a wire-b result or setting changes (the fact block's fingerprint)
    WireBState& wireBState();
    void openWireBSourceAt(const wireb::SourceKind& kind, const std::string& typed);   // "open-<key>:<arguments>" (wire_b_sources.cpp)
    FoxCommandResult applyWireB(const FoxCommand& c, const std::string& text, FoxCommandResult res);
    FoxCommandResult sigmeasOp(const FoxCommand& c, const std::string& text, FoxCommandResult res, bool& changed);
    FoxCommandResult bitsOp(const FoxCommand& c, const std::string& text, FoxCommandResult res, bool& changed);
    FoxCommandResult sweepOp(const FoxCommand& c, const std::string& text, FoxCommandResult res, bool& changed);
    FoxCommandResult iqOutOp(const FoxCommand& c, const std::string& text, FoxCommandResult res, bool& changed);
    FoxCommandResult followOp(const FoxCommand& c, FoxCommandResult res, bool& changed);
    FoxCommandResult sbsOp(const FoxCommand& c, const std::string& text, FoxCommandResult res, bool& changed);
    void pumpSbs();   // (inside pumpWireB, with the lane's mutex held)
    FoxCommandResult tracksOp(const FoxCommand& c, const std::string& text, FoxCommandResult res, bool& changed);
    void pumpTracks();   // (inside pumpWireB, with the lane's mutex held)
    // second pass: the stitched sweep of an ordinary radio (engine_wire_b_stitch.cpp; the lane's mutex held in all three)
    FoxCommandResult stitchStart(std::size_t slot, const wireb::StitchSettings& s, FoxCommandResult res);
    void pumpStitch();
    void stitchEnd(const std::string& sentence);   // restores the radio's centre and closes the sweep host's run
    FoxCommandResult coverageOp(const FoxCommand& c, const std::string& text, FoxCommandResult res, bool& changed);
    FoxCommandResult neededLibOp(const FoxCommand& c, const std::string& text, FoxCommandResult res, bool& changed);
    void wireBStopIqOut(std::size_t slot);   // the radio's output ends (the pipeline's tap is cleared first)
    void wireBShutdown();                    // the engine is going: every output ends while the pipelines still exist
public:
    WireBState& wireBStateForTest() { return wireBState(); }   // TESTS ONLY: a frame log nobody can fill yet (no plugin call) is filled by the test through this
private:
    void wireBFacts(const std::function<void(const std::string&, const std::string&)>& fact) const;
    std::uint64_t wireBStamp() const;
    void pumpFollow();   // (inside pumpWireB, with the lane's mutex held)
    void pumpWireB();   // once per control pass (the Back part): the limit mask of every open radio
    // wire-b end
    std::vector<cascade::core::macros::Macro> macros_;
    cascade::core::macros::Player macroPlayer_;
    std::string macrosError_;     // the file's refusal, "" when it loaded (or is absent)
    std::string macroName_;       // the macro that is running, "" when none
    std::string macroLast_;       // how the last run ended: running / finished / stopped (+ the words)
    std::uint64_t macroStepsApplied_ = 0;
    std::uint64_t macroVersion_ = 1;   // moves with any change of the macros, a run or a note (the fact block's fingerprint)
    bool macrosLoaded_ = false;
    std::string macrosPathForTest_;                    // TESTS ONLY (through the friend): the file to read instead of the per-user folder's
    std::atomic<std::int64_t> macroClockMs_{-1};      // TESTS ONLY: the player's clock (ms); negative = the steady clock
    std::int32_t scheduleFromHint(const FoxCommand& c, const std::string& text, FoxCommandResult& res, std::string& why);
    std::int64_t scheduleNowMs() const;
    void loadSchedule(const std::vector<cascade::core::sched::Entry>& entries);
    std::vector<cascade::core::sched::Entry> scheduleEntries() const;
    std::int32_t applyScheduleOp(const FoxCommand& c, const std::string& text, FoxCommandResult& res, std::string& why);
    // S-METER IN dBm AND S UNITS, AND ITS CALIBRATION (engine_smeter.cpp; engine wiring lane 1).
    struct SmeterMeasure {
        bool active = false;
        std::size_t slot = 0;
        std::string key;
        double knownDbm = 0.0, lo = 0.0, hi = 0.0, startS = 0.0, sum = 0.0, gainDb = 0.0;
        int n = 0;
        bool gainIsDb = true;
    };
    static constexpr double kSmeterMeasureS = 3.0;
    std::string smeterKey(const Receiver& r) const;
    void smeterGain(const Receiver& r, double& gainDb, bool& isDb) const;
    void smeterReading(const Receiver& r, double dbfs, double frequencyHz, double& dbm, double& sUnits, bool& calibrated) const;
    std::int32_t applySmeterOp(const FoxCommand& c, FoxCommandResult& res, std::string& why);
    void pollSmeterCal();
    void pushAudioEq();   // the selected radio's equaliser bands and audio filters into its pipeline (engine_smeter.cpp)
    void pushManualNotches();   // the selected radio's ten notch slots into its pipeline (engine_smeter.cpp, beside the other per-radio audio helpers)
    std::map<std::string, cascade::core::smeter::CalTable> smeterCal_;   // device key -> its calibration (saved: AppConfig::smeterCal)
    SmeterMeasure smeterMeasure_;
    std::string smeterState_ = "idle";
    std::string smeterMessage_;
    std::uint64_t smeterVersion_ = 1;   // moves with every change of the tables or of the measurement's state (the fact block's fingerprint)
    std::string scheduleRefusal(const cascade::core::sched::Entry& e, std::size_t slot);
    void scheduleBegin(std::uint32_t id, std::int64_t occurrence, std::int64_t nowMs);
    void scheduleStopRun(std::uint32_t id, const std::string& why, bool early);
    void scheduleFacts(const std::function<void(const std::string&, const std::string&)>& put) const;
    // SCREEN LANE S3 (engine_recplay.cpp): the facts the recording and playback controls read.
    void recplayPump();   // once a pass, every radio (G3-10 rollover, G3-03 / G3-09 clips, G3-02 replay buffer)
    void recplayPreRoll(cascade::core::Recorder& rec);   // the replay buffer's audio, written ahead of an audio take that has just begun
    void recplayFacts(const std::function<void(const std::string&, const std::string&)>& put) const;
    void recplayRadioFacts(std::uint32_t n, const std::function<void(const std::string&, const std::string&)>& put) const;
    // Starts the monitor on the preset in airbandGroup_: 0 it did not start (airbandNote_ says why), 1 listening, 2 waiting for the patch.
    int airbandStart();
    void airbandStop(const std::string& why);
    void airbandTuneBlock(std::size_t index);
    void airbandBuildBlock();   // the block airbandBlock_, once the radio has answered its tune
    // Once a pass, after the scanner's: the monitor's whole life (the hand-back, the rules that stop it, the squelch reports, the heard time,
    // the scan between blocks).
    void airbandFrame();
    // The heard time not yet in the list goes into it, each channel's to its own row.
    void airbandFlushHeard();
    // The monitor's "above the noise" rule, the one place it is written: 8 dB over the MEDIAN channel level. False, and nothing done, when no
    // channel has reported a level or the result is within `minMoveDb` of where the threshold is.
    bool airbandAboveTheNoise(float minMoveDb);
    // The block's line ("Block 2 of 6: 10 channels, 118.100-119.950 MHz" / "All 7 channels at once, ..."); empty when not listening.
    std::string airbandBlockText() const;
    // At exit, with the pass stopped: the last heard seconds into the list, before the final save.
    void airbandShutdown();
    // The block AIRBAND_CHANNELS serves, built once a pass when its own fingerprint moved (publishApiLists).
    void refreshAirbandLive();
    // The monitor's facts and the scanner's list-mode facts (fact.airband.*, fact.scanner.listMode / .ticked).
    void buildApiListsAirband(ApiListBlock& b);

    bool& squelchAuto_ = receivers_[0]->squelchAuto_;
    cascade::core::NoiseFloorTracker& noiseFloor_ = receivers_[0]->noiseFloor_;
    double& squelchAutoSetS_ = receivers_[0]->squelchAutoSetS_;
    double& squelchAutoAbsHz_ = receivers_[0]->squelchAutoAbsHz_;
    double& squelchAutoBwHz_ = receivers_[0]->squelchAutoBwHz_;
    int& squelchAutoMode_ = receivers_[0]->squelchAutoMode_;
    bool& squelchAutoOnAirband_ = receivers_[0]->squelchAutoOnAirband_;
    // FOXAPP_OP_SET_SQUELCH_AUTO. Returns the status; `res.applied[0]` the switch after.
    std::int32_t applySquelchAutoOp(const FoxCommand& c, FoxCommandResult& res, std::string& why);
    // Off, because a hand chose a threshold (`why` goes to the diagnostic log). Does nothing when it is off already.
    void squelchAutoOff(const char* why);
    // The switch from a config (quietly: a restored setting is not a decision to log) and the floor's history forgotten.
    void squelchAutoRestore(bool on);
    // Once a pass, after the monitor's: the rule.
    void squelchAutoFrame();
    // The floor as published, whole decibels; INT_MIN when there is none to say (switch off, the monitor listening, no measurement yet).
    int squelchFloorWhole() const;
    // fact.squelch.auto / fact.squelch.floorDb.
    void buildApiListsSquelch(ApiListBlock& b);

    // ===== A PLUGIN MAY KEY THE TRANSMITTER (stub campaign B13, engine_tx_plugin.cpp; 0.99.74's CASCADE_CAP_TX_AUDIO; docs/api-0.3-additions.md 9.10) =====
    // SAFETY-CRITICAL. The rule is master's (core/tx_audio.hpp: pluginMayKey, TxArming) and so is the Transmitter's half (setPluginKey, the cap, the fault latch, one source);
    // what moved is WHO DECIDES: master's window decided once a frame, so a window that stopped stopped deciding. Here the ENGINE does, once a key drive (ApiHostImpl::txPass,
    // before Transmitter::tick), from state it holds itself:
    //   - the GRANT (pluginTransmitAllowed_, FOXAPP_OP_PLUGIN_TX_GRANT) and the ARMING WINDOW (txArming_, FOXAPP_OP_TX_PLUGIN_ARM), both LOCAL-only and neither on the web profile;
    //   - the window's LEASE: it belongs to the session that opened it and lives while that session is open, keeps its heartbeat and keeps saying the TRANSMIT page is on screen
    //     (txArmLiveMs_, said by ARM -1 every frame the page is drawn). A window that crashed, froze or closed its page lets the lease go within Transmitter::kKeyAliveWait and
    //     the window closes with it - the plugin cannot be left able to key by anything the window failed to do;
    //   - a plugin's key request is rebuilt from nothing every drive and honoured only while the grant AND the arming are current (revoking either unkeys in the same drive).
    // Every closing reason is the master's (page closed, radio closed, OFF, grant withdrawn, fault, cap, the window's own time, a configuration loaded) plus the engine's: the
    // receiver stopped, the transmitter changed, the engine stopping, the window gone or silent, and (a deliberate hardening master lacked) THE KEYED PLUGIN GOING DORMANT, STOPPED,
    // UNLOADED OR REBUILT - which unkeys AND closes the window, so a plugin woken again does not re-key until a person arms it.
    std::shared_ptr<cascade::core::TxAudioLink> txLink_ = std::make_shared<cascade::core::TxAudioLink>();  // the ring the runner writes and the Transmitter reads
    // THE LEASE'S STATE AND WHICH THREAD MAY TOUCH IT (the closing ThreadSanitizer sweep of the stub campaign, B20, docs/engine-stage4.md 6.23 finding 1; fixed after it).
    // The lease is DECIDED on the pass (txPluginStep, txPluginArmOp, txPluginAfterTick, ApiHostImpl::txPass reading the owner) and in the PRODUCT every write to it is on the pass
    // or on a thread with no pass beside it: the config's load (applyConfig runs before startControlThread, in the window's constructor and in EngineService::restore), the
    // plugin unload/rebuild/stop/dormancy paths (the pass), the shutdown paths (shutdownQuiesce/teardown join the control thread first), and stopControlThread (atomics only).
    // But Engine::applyCommand is also CALLED DIRECTLY by tests (th::engine, e.applyCommand(RUN 0) beside a free-running pass: tests/test_web_pictures.cpp), and its stop reaches
    // txPluginEnd -> txPluginDisarm from that thread. So the three things txPluginDisarm and the readers of them share are made safe for ANY thread, and nothing else is:
    //   - txArmOwner_, txArmLiveMs_, txArmRefusal_: std::atomic, every access seq_cst (the discipline of txPluginStopping_, commit 5415eca1: one total order for the whole
    //     TX path's cross-thread state, nothing weaker to reason about). They are independent scalars - a reader needs no other value to interpret one - so seq_cst is chosen for
    //     uniformity, not because anything here needs more than release/acquire.
    //   - txArming_: TxWindow, below - core::TxArming under a mutex, because it holds a std::string (the last reason) and no atomic can.
    // NOT made safe, on purpose: txFaultsSeen_ (written by the arm op and the drive, both the pass), txKeyedKey_/txKeyedName_/txWhyNot_ and the rest (the drive and the module-going
    // paths, the pass). An off-pass caller of txPluginModuleGoing, or of the drive, is outside this contract.
    // WHAT AN OFF-PASS txPluginEnd DOES NOT GIVE (and the product never needs): the key is lowered FIRST and the window closed SECOND (engine_tx_plugin.cpp), so a drive that
    // had already decided "yes" can raise the key again between the two. The window is closed by then, so the NEXT drive finds it closed and lowers it (one pass, and the
    // Transmitter's own dead-man and cap bound it either way). On the pass the two steps are one step.
    class TxWindow {
    public:
        using Clock = cascade::core::TxArming::Clock;
        cascade::core::TxArming::Refusal arm(int minutes, bool radioOpen, bool anyGrant, Clock::time_point now) {
            std::lock_guard<std::mutex> lk(m_);
            return w_.arm(minutes, radioOpen, anyGrant, now);
        }
        bool disarm(const char* reason) {
            std::lock_guard<std::mutex> lk(m_);
            return w_.disarm(reason);
        }
        bool update(Clock::time_point now, bool* expired = nullptr) {
            std::lock_guard<std::mutex> lk(m_);
            return w_.update(now, expired);
        }
        bool armed() const {
            std::lock_guard<std::mutex> lk(m_);
            return w_.armed();
        }
        int minutes() const {
            std::lock_guard<std::mutex> lk(m_);
            return w_.minutes();
        }
        int secondsLeft(Clock::time_point now) const {
            std::lock_guard<std::mutex> lk(m_);
            return w_.secondsLeft(now);
        }
        // BY VALUE: TxArming::lastReason hands out a reference to a string disarm() rewrites.
        std::string lastReason() const {
            std::lock_guard<std::mutex> lk(m_);
            return w_.lastReason();
        }

    private:
        mutable std::mutex m_;      // a leaf: nothing is called, logged or locked while it is held
        cascade::core::TxArming w_;
    };
    TxWindow txArming_;                                 // THE WINDOW. Session-only: no field of the config can hold one.
    std::atomic<std::uint64_t> txArmOwner_{0};          // the lease: the session that opened it (0 none)
    std::atomic<std::int64_t> txArmLiveMs_{0};          // ...and the steady-clock millisecond it last said the page is on screen
    std::atomic<cascade::core::TxArming::Refusal> txArmRefusal_{cascade::core::TxArming::Refusal::None};   // why the last ARM was refused (published; cleared by what answers it)
    std::uint64_t txFaultsSeen_ = 0;                    // Transmitter::faultCount() at the last drive: a change closes the window (pass thread only)
    std::string txKeyedKey_;                            // the module file of the plugin that is on the air ("" none)
    std::string txKeyedName_;                           // ...and its name, for the log and the page
    std::string txWhyNot_;                              // why the last drive withheld the key (the unkey line says it)
    std::string txHolderScratch_;                       // the runner's holder, copied here (no new string each drive)
    bool txPluginKeyedPrev_ = false;                    // the last drive found the plugin keyed
    bool txRunnerKeyed_ = false;                        // the runner was last told keyed (it is told only on a change: its lock is the DSP thread's)
    bool txPublishedArmed_ = false;                     // what the plugins were last told (CASCADE_STATE_TX_ARMED / _TRANSMITTING) - told every drive while anything is up
    std::string txPublishedKey_;
    bool txDataFlat_ = true;                            // DATA (flat): a plugin's audio goes out NFM flat; session-only
    std::atomic<bool> txPluginStopping_{false};         // stopControlThread's: no plugin keys again (set before its setPluginKey(false); read by the step after its own set)
    // The grants into the API core and the runner (the way applyPluginTuneGrants does it): after every rescan and every config load, and on each change.
    void applyPluginTransmitGrants();
    // FOXAPP_OP_PLUGIN_TX_GRANT. NOT_FOUND for a grant to a module that is not loaded or declares no transmit audio; a revoke is taken for any name.
    std::int32_t applyPluginTxGrantOp(const std::string& moduleFile, bool grant, std::string& why);
    // FOXAPP_OP_TX_PLUGIN_ARM, for the SESSION `session` (the table's host calls it from apply(), which knows the sender; applyCommand refuses the op). `remote`: the
    // sender is a REMOTE session - refused here as well as at submit.
    FoxCommandResult txPluginArmOp(std::uint64_t session, bool remote, bool sessionOpen, const FoxCommand& c);
    // The window closes, saying why (the log line and the page's amber sentence). Does nothing when it is closed already.
    void txPluginDisarm(const char* why);
    // The key goes up NOW and the window closes (the receiver stopped, the transmitter changed, the engine stopping, a config loaded, the plugins unloaded or rebuilt):
    // setPluginKey(false) and txPluginDisarm, from the pass or (the atomic half only) from the thread that stops it.
    void txPluginEnd(const char* why);
    // A module's instances are going away or going to sleep (stop, dormancy): if it is the one on the air, the key goes up and the window closes.
    void txPluginModuleGoing(const std::string& moduleFile, const char* why);
    // The decision, once a key drive and BEFORE Transmitter::tick() (it is master's applyPluginTransmitKey), and what the tick did (afterTransmitTick).
    void txPluginStep(const TxPluginLease& lease);
    void txPluginAfterTick();
    bool txAnyGrant() const;
    // The first granted loaded module that declares transmit audio, by name ("" none): the page's "ARMED: <name> may key ...".
    std::string txFirstGrantName() const;
    // fact.tx.plugin.* and fact.plugin.<file>.tx (LOCAL only). The fingerprint's half is in apiListsFingerprint.
    void buildApiListsTxPlugin(ApiListBlock& b);
    // One module's transmit state as the facts carry it: PluginRunner::txBits plus kTxGrantedBit / kTxOnAirBit (docs/api-0.3-additions.md 9.10).
    std::uint32_t txPluginBitsOf(const std::string& moduleFile) const;

public:
    // --- THE ENGINE'S LIFE (engine stage 3a) ---------------------------------
    // A front end constructs the engine, calls initialise() once, restores
    // its config (applyConfig) and bookmarks (loadBookmarks) if its run is
    // persistent, then runs the pump every pass - the phases one by one at
    // the points of its own frame (gui::AppWindow::drawUi), or pump() for
    // all of them at once. stopTransfers() then teardown() take it down;
    // ~Engine does both for a front end that did not. GUI thread in 3a.
    void initialise();
    // HOT-PLUG (engine serial lane A, R10; engine_hotplug.cpp): the OS device-change notice. The real service starts it after initialise(); stop is also done by shutdownQuiesce().
    // THE IF ZOOM FRAME (engine serial lane A, S12): the newest high-resolution spectrum of radio `radio`'s passband (1-based), bins dB values fftshifted, DC at bins/2. frame 0 = none (off, no such radio, cap too small).
    // In process only: the C API serves one spectrum frame per radio. Any thread.
    cascade::core::Pipeline::ZoomFrameInfo zoomFrame(std::uint32_t radio, float* out, std::size_t cap);
    void startHotplugWatch(bool registerWithOs, cascade::core::sys::ArrivalConfig cfg = {});
    void stopHotplugWatch();
    // ONE RADIO, TWO FOXSDR WINDOWS (field fix A2; engine_handoff.cpp, core/radio_handoff.hpp): the window process starts this before it restores its radio, so a saved radio found held by another
    // FoxSDR window can be offered to this one, and so this window can be asked to let a radio go. Not started (and so nothing is offered or answered) by a service, a bounded run or a test that does not ask.
    void startHandoffServer(const std::string& windowWord);
    void stopHandoffServer();
    bool handoffActive() const;
    // TESTS ONLY (lane E20B): what another window's "Move it here" is answered, without the named pipe (a real FoxSDR of this user is never asked or answered): the
    // request is filed as the pipe's thread files it and one pass of the hand-off answers it. "released", "notheld", "refused:<code>" or "unanswered". Pass thread only.
    std::string handoffReleaseForTest(const std::string& key);
    void loadBookmarks();
    // Reads the previous session out of the config, counts a crash if it
    // never finished, and sends its report. Start-up only, after applyConfig (the crash count and the pending report are read
    // from the file, not from freshly defaulted members). The host process calls it (EngineService::restore: main.cpp, the test host, and the headless
    // engine, engine/engine_service.cpp).
    // `configDir`: where config.json lives (the usage record's ledgers and send marker sit beside it); empty = memory only.
    void telemetryStartup(const cascade::core::AppConfig& cfg, const std::string& configDir = std::string());
    // The settings file was rejected, so telemetryStartup is not run and the stored Usage choice is unknown (0.99.118). Call before the first publishConfig.
    void telemetryChoiceNotRead();
    // TWO RUNNING COPIES ON ONE PROFILE (0.99.115, brief 83; core/consent_file.hpp, engine_consent.cpp). The service calls this BEFORE telemetryStartup for a run with a settings file:
    // `holder` is whether this copy holds the settings lock. A copy that does not is the SECOND copy: it keeps both data families off for its whole run and never writes the consent fields
    // of the file; a click in it still reaches the file (as a merge) and the copy that holds the lock adopts it. A run without this call (a hermetic one) is as it always was.
    void setConsentGuard(const std::string& configPath, bool holder);
    bool consentSecondCopy() const { return consentGuarded_ && !consentHolder_; }
    bool consentGuarded() const { return consentGuarded_; }
    cascade::core::consent::Role consentRole() const { return consentHolder_ ? cascade::core::consent::Role::Holder : cascade::core::consent::Role::Second; }
    // The holder's look at the file (the pass makes it; a test may force one): a switch the disk says is OFF is turned OFF here at once (the same functions as a click), an ON is adopted from empty.
    void consentPoll(bool force = false);
    // Waits (bounded) for the merges a click started on a worker. The service calls it at the head of its stop.
    void consentFlush(int boundMs = 3000);
    // The service's start calls it before its first save: the identifier minted at the start (a consent write) goes into the file, as a merge.
    void consentStartWrites();
    // What a window reads to follow an adoption (fact.consent.*): "holder" 1/0, "generation" (moves when the holder adopted a change of the Diagnostics or update-check switch), "diagnostics", "updateCheck".
    bool consentFact(const std::string& key, std::string& value) const;
    // The folder the web page's own HTTPS certificate ("web-tls.cer") is kept in: the settings folder (engine lane E1; EngineService calls it before the configuration is applied).
    void setWebCertFolder(const std::string& folder);
    void stopTransfers();
    void teardown();

    // The receiver's half of the config (AppConfig): restore it from the
    // start-up state (core::startupState) and write it into a snapshot.
    // The front end owns the file and the view state beside it.
    void applyConfig(const cascade::core::AppConfig& cfg);
    void fillConfig(cascade::core::AppConfig& cfg);
    // THE CONFIG'S RECEIVER HALF, HANDED OVER (engine/stage3b-pre, docs/
    // engine-stage3.md OPEN 2). publishConfig: the ENGINE's side - fills the
    // receiver half (fillConfig) into a copy behind a mutex; run by the
    // engine's own frame (pumpAudio, and so Engine::pump) and at the two
    // points a save must be current (the window's first snapshot and its save
    // at shutdown). configSnapshot: ANY thread - that copy. The window's
    // currentConfig() reads only this, never fillConfig, so no receiver field
    // is read across threads once the engine has one of its own.
    void publishConfig();
    // `edge` (optional): the number of data-switch edges (Usage reporting on or off, Diagnostics on or off) this snapshot already includes. The keeper saves a snapshot
    // whose number is above what it last saved AT ONCE, without the debounce window (rule R, brief 80): a crash right after the click must not leave the earlier period's
    // pending record or an enabled flag on disk.
    cascade::core::AppConfig configSnapshot(std::uint64_t* edge = nullptr) const;
    // THE INTERFACE'S HALF OF THE CONFIGURATION (shell retirement R5; core/config_halves.hpp, docs/api-0.3-additions.md 9.16). An interface
    // owns part of the settings file (its view state, the key bindings, the update and diagnostics switches ...) and hands it to the engine
    // as a DOCUMENT, FOXAPP_OP_INTERFACE_CONFIG; the engine stores it and puts it into every snapshot (publishConfig), so the snapshot is the
    // whole file and whoever saves it saves the interface's half with it. interfaceConfigDocument: ANY thread - the half of the start-up
    // state (core::startupState, applied to the half held NOW: every open flag cleared) as a document, the table's LOCAL fact
    // fact.config.interface, read AT THE CALL because the window reads it in its constructor, before the first publish. applyInterfaceConfig:
    // the control thread (the op's handler); false with `error` for a document that is not JSON, and then nothing changes. The Diagnostics
    // switch in it moves the control watchdog's report directory between "off" and ControlThreadOptions::diagnosticsDir.
    std::string interfaceConfigDocument() const;
    bool applyInterfaceConfig(const std::string& document, std::string& error);
    // THE STATUS LINES, HANDED OVER (engine/stage3b-pre, docs/engine-stage3.md
    // OPEN 3, strings first): every sentence the engine writes for a panel to
    // letter - an error under the Source controls, a GPS refusal, the
    // catalogue's failure, and so on - as ONE copy behind a mutex. Published
    // with the frame's snapshot (pumpPublish, before anything is drawn) and
    // at the end of the frame (pumpAudio, after the workers' answers); the
    // window reads its own copy of it, refreshed once a frame, and never these
    // fields themselves (the interface cannot name them: it cannot include this header).
    using StatusText = cascade::engine::EngineStatusText;
    void publishStatusText();
    StatusText statusText() const;
    // The front end's facts for the publish (FrontEndFacts above). Any
    // thread; the publish reads the newest handed over.
    void setFrontEndFacts(FrontEndFacts f);
    FrontEndFacts frontEndFacts() const;
    // Just the track feed of the newest facts (a pointer copy under the same lock), for the publish.
    std::shared_ptr<const TrackFeed> trackFeed() const;

    // THE REMOTE CONTROLS' PHASE (pump move step P1; the review's F3, docs/engine-stage4.md). The web server and the CAT connections hold
    // SESSIONS on the table (stage 5c, 5d; net/web_session.hpp, net/cat_server.hpp) and what they submit goes to the INTERNAL TIER, which the
    // ENGINE drains in its own pass, in a phase of its own, where the window's applyWebControls used to run in the frame: after the local and
    // API queues and the inputs, before the plugins' requests and the scanner - the web session's commands first, then CAT's. Nothing else
    // applies a remote request, so the key rules (ApiHostImpl::rules_, single-threaded by contract) and the whole of applyCommand are touched
    // by the pumping thread alone. (There was a PULL here until stage 5d: a source the front end installed, drained once a pass - the
    // browser's queue and the "is the server running" flag. A server that stops now closes its session, which the key rules judge.)
    //
    // WHY A TIER AND NOT THE API QUEUE: the API queue drains BEFORE this phase, in arrival order, so a remote request that arrived in the same
    // pass as a local one would be applied FIRST and could win the key (rule 6, the operator at the machine comes first, whenever the
    // browser arrived); the tier keeps that order by construction (docs/api-0.3-additions.md 8.16.4).
    void pumpRemoteControls();

    // THE PLUGIN UI'S OWNER (pump move step P3). The front end that holds the plugin UI installs a function that applies one
    // directive to it (core/plugin_directive.hpp); the engine never calls it from the control thread - it posts, and the front
    // end applies at the head of its frame (pluginDirectives().applyNewest). The engine runs it INLINE, on the calling thread,
    // only where that thread is the front end's own: the thread that installed it, or any thread while no control thread runs
    // (the pass is then in the front end's frame, as it is today). The calling thread is recorded as the front end's. An empty
    // function removes the front end: the engine drives its own plugin UI again. Install before the first scan.
    void setPluginUiApplier(PluginUiApplier applier);
    // A FRONT END THAT ARRIVES AFTER THE ENGINE STARTED (shell retirement R4; docs/engine-stage4.md 6.25, survey 2.5): installs the applier as
    // setPluginUiApplier does - the calling thread becomes the front end's - and then (1) lets go of the instances the engine's own plugin UI
    // built while nobody was attached (they were built for no one: headlessUi_ is released), and (2) posts the plugin UI's CURRENT state as the
    // newest directive, which the new front end applies at its next applyNewestDirective, so the first scan's instruments, tracks and basemap
    // are not lost to a window that came after it. Returns false, installing nothing, while another front end is attached (one at a time).
    // CALL IT ON THE THREAD THAT RAN THE SCAN and before the control thread runs (the headless instances are destroyed on the calling thread,
    // which is where the ABI created them): the engine host's start-up order, a window constructed before start(). A host that said so BEFORE its
    // restore (expectFrontEnd) has no headless instances to let go of: the scan kept its directives and built nothing for nobody.
    bool attachPluginUi(PluginUiApplier applier);
    // Whether a front end is attached now (its applier is installed).
    bool pluginUiAttached() const { return frontEnd_.load(std::memory_order_acquire); }
    // A HOST THAT RESTORES BEFORE ITS WINDOW EXISTS (shell retirement R7: main.cpp, the test host) says so BEFORE the restore: a front end will attach its
    // plugin UI when the restore is done. Until the first attach the engine is exactly the engine a window built: (1) the plugin lifecycle is the
    // window's - an AUTO plugin nobody uses is given no instance by the scan, where a window-less host treats AUTO as pinned and starts every fitted
    // plugin (the decoders would run for the dormancy's 30 s at every launch, and every one would be created and destroyed for nothing); (2) the plugin
    // UI's directives are KEPT for the front end (attachPluginUi replays them) and not applied to the engine's own instances, so a GUI-class plugin that
    // runs at launch is created ONCE, by the window, as it was when the window attached before the scan - not once for nobody, destroyed, and once more.
    // The first attach (attachPluginUi or setPluginUiApplier) consumes the expectation: a window that goes later leaves a window-less engine, as before.
    // False (the default): the headless engine.
    void expectFrontEnd(bool on) { frontEndExpected_.store(on, std::memory_order_release); }
    // LANE F2 (0.99.118): a host of a REAL session (ServiceOptions::networkRadioSearch) lets the engine look for openHPSDR radios on the local network when it
    // looks for radios. False (the default): no datagram is ever sent, which is every test's and every bounded run's engine. The user's switch
    // ("net.hpsdr_search", on by default) is a second condition: both must hold.
    // `loopbackTarget` ("127.0.0.1:port[,127.0.0.1:port...]", bounded runs and tests only): the datagrams go there instead of the local networks.
    void setNetworkRadioSearchAllowed(bool on, const std::string& loopbackTarget = std::string()) { networkSearchHost_ = on; networkSearchTarget_ = loopbackTarget; }
    cascade::core::PluginDirectiveLink& pluginDirectives() { return pluginLink_; }
    // The notices' engine half, for the plugin UI port (thread-safe).
    const cascade::core::NoticeBoard& noticeBoard() const { return noticeBoard_; }
    // The engine-owned API core the window builds its PluginUi over.
    const std::shared_ptr<cascade::core::PluginApiCore>& pluginApiShared() const { return pluginApi_; }
    // THE BOUND ON THE INTERFACE ACKNOWLEDGING A DIRECTIVE (the unload handshake): the pass waits at most this long for the
    // front end's frame to apply the directive it posted, with the control thread's watchdog paused. On a release that runs
    // out, the modules are NOT unmapped (unmapping one the interface still holds is the failure the handshake exists to
    // prevent): the pass logs it and retries when the interface frames again.
    static constexpr std::chrono::milliseconds kPluginUiHandshake{250};

    // The per-frame pump (engine.cpp says what each phase runs, in order).
    void pumpFrameBegin();
    void pumpInputs();
    void pumpPlugins();
    double pumpPublish();  // returns the centre it published (publishReceiverState)
    void pumpAudioMute();
    // THE KEY (engine stage 4): no longer a slot the window writes. Every
    // interface - the standard window included - keys the transmitter through
    // its own engine API session (TX_PTT, TX_LATCH, TX_REMOTE_ARM), under the
    // rules in core/tx_key_rules.hpp, applied on the pass by the API host
    // (engine/fox_engine_api.cpp), which also ticks the Transmitter.
    // THE ENGINE'S TEARDOWN (engine/stage3b-pre, docs/engine-stage3.md OPEN
    // 9), in three ordered phases a front end calls between its own steps -
    // the window has a final config save that must read live state before
    // the pipeline stops, and a clean-exit marker that must wait for the join:
    //   shutdownQuiesce  the transmitter FIRST, the GPS reader and its last
    //                    poll, both recordings finalised. Stage 3b joins the
    //                    control thread AFTER this, so the transmitter is
    //                    always stopped before that join (OPEN 7 (d)).
    //   shutdownStop     the bookmark flush, the pipeline stopped and joined.
    //   shutdownRelease  the patch's radios, then the plugins unloaded - BEFORE the clean-exit marker (master 0.99.60: a plugin's destroy() is
    //                    third-party code that can wedge, and a marker written first reads a session killed inside it as a clean one).
    //   shutdownDrain    after the marker's save: the lists' last saves and the takes' files, waited for against the window's deadline.
    // shutdown() runs all of them, for a front end with nothing in between.
    // Every step is idempotent, so a phase called twice costs nothing.
    void shutdownQuiesce();
    void shutdownStop();
    void shutdownRelease();
    // `drainDeadline`: what is left of the window's drain deadline (taken before the settings' last save), against which the lists' saves and the
    // takes' files still being closed on workers are waited for. A default-constructed one waits for nothing and collects what has finished.
    void shutdownDrain(std::chrono::steady_clock::time_point drainDeadline = std::chrono::steady_clock::time_point{});
    void shutdown();
    // ===== PLUGIN CONTAINMENT (plugin containment P1; engine/engine_plugin_fault.cpp, core/plugin_fault.hpp, core/plugin_marker.hpp) =====
    // --safe-plugins (or the key held at launch): every plugin is refused for this session and the crash-loop records are neither read as
    // news nor changed. Set BEFORE initialise().
    void setSafePlugins(bool on) { safePlugins_ = on; }
    bool safePlugins() const { return safePlugins_; }
    // Reads the previous run's marker and the strike records from `settingsDir` (the folder of the settings file; empty for a hermetic run:
    // nothing read or kept), plans, and opens the marker for this run. BEFORE initialise() - the first scan is inside it. Once; a second call
    // changes nothing. initialise() makes a hermetic call itself if nobody has. `settingsFile` is the settings file's name or path (empty: the default file):
    // it names the marker and the store this program keeps beside it (core/plugin_marker.hpp markerFileNameFor), so two programs on two settings files in one
    // folder do not read each other's marker (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31).
    void beginPluginContainment(const std::string& settingsDir, const std::string& settingsFile = std::string());
    // THE STREET MAPS A FINISHED SETUP ASKED FOR (0.99.122, core/street_maps.hpp): `settingsDir` is the folder of the settings file (empty for a hermetic run: nothing
    // is read and nothing is ever fetched). The fetch itself starts on a later control pass, once the plugin scan has run and the store is free.
    void beginStreetMaps(const std::string& settingsDir, bool lookNow = true);   // false: wait for FOXAPP_OP_STREET_MAPS (a setup is about to show)
    const cascade::core::Containment& pluginContainment() const { return containment_; }
    // The person's click: a plugin the guard switched off, or one skipped at this start, is allowed again and the folder is scanned afresh.
    // LOCAL only (FOXAPP_OP_PLUGIN_REENABLE refuses a remote session). `why` says what stopped it when it returns false.
    bool reenablePlugin(const std::string& pluginKeyOrId, std::string& why);
    // THE CLEAN-EXIT MARKER (stage 7c): what the shell's markCleanExit set for the window until R8 moved it to the service - the
    // host's service (engine/engine_service.cpp), for the window and the headless engine alike. From here every snapshot the engine publishes says telemetryCleanExit = true, so the
    // call belongs AFTER shutdownRelease (the pipeline join and the plugins' destroy() are the two places a shutdown wedges: a marker
    // written before them reads a session killed inside them as a clean one), and the service writes its marker by rewriting the LAST
    // REQUESTED snapshot, not by publishing a fresh one (engine_service.cpp, stop()). tests/test_engine_service_order.cpp holds the order.
    void markCleanExit() {
        telemetryCleanExit_ = true;
        // ...and the crash-loop breaker's half of the same moment (core/plugin_marker.hpp): the strikes of a plugin that ran clean come off, and the
        // marker is cleared - a run that ends in order leaves no plugin "in play".
        containment_.cleanShutdown();
    }

    // --- what a HOST of the engine needs of it (shell retirement R6): the window application becomes a second host of EngineService (R7, R8), and the
    // service is not the shell's friend. Each was the shell's inline body and is the engine's own now; the shell forwards. ---
    // THE CONFIG TEST'S READ-BACK: the demod mode the pipeline mirrors hold and the centre the active source reports (see ConfigReadback).
    ConfigReadback configReadback();   // (not const: Pipeline::activeSource() is not)
    // THE USAGE HEARTBEAT, armed (the endpoint, this run's install id and the version are the engine's to name). An interactive host arms it after the
    // receiver starts; configure() refuses an empty id, so a run that opted out arms nothing. heartbeatConfigured: whether it armed.
    void configureHeartbeat();
    bool heartbeatConfigured() const { return telemetryHeartbeat_.configured(); }
    // WHICH WINDOW IS RUNNING (wave 8): the host says "new" (the Slint window) or "legacy" (the old window) once, as it starts. The usage record
    // and the journal's session_env say it as `window`; any other word is not sent.
    void noteWindowKind(const std::string& window);
    // A BOUNDED RUN'S PLUGIN STATUS REPORT (CASCADE_PLUGIN_STATUS), asked for by a host that has no interface to hand over a plugin half: the report is
    // printed once, at the end of the first teardown phase, with an empty plugin half. A host whose interface DID hand one over (the window: its last
    // setFrontEnd) is left alone.
    void requestPluginStatusReport();
    // A BOUNDED RUN'S CATALOGUE DIAGNOSTIC (CASCADE_PLUGIN_TEST; shell retirement R9 - it was two fields of FrontEndFacts, handed over by the window each
    // frame): the host's harness arms it (setPluginTestReport) and tells the engine the frame the window has reached (notePluginTestFrame, once at
    // the end of each frame), and the pass that sees a catalogue fetch resolve prints the report naming that frame (reportPluginTestResult). Both are
    // atomics: the harness writes them on the window's thread and the pass reads them on its own.
    void setPluginTestReport(bool on) { pluginTestReport_.store(on, std::memory_order_relaxed); }
    void notePluginTestFrame(int frame) { pluginTestFrame_.store(frame, std::memory_order_relaxed); }
    // THE TWO BOUNDED-RUN PLUGIN DIAGNOSTICS (window port group 14, part e; engine_diagnostics.cpp). Test machinery that
    // prints what the engine decided to stdout; they read nothing but the engine's own state and were the window's until
    // then. A front end calls reportPluginStatus once, right after shutdownQuiesce (the state a bounded run finished in,
    // including any retirement a catalogue fetch brought into force) when CASCADE_PLUGIN_STATUS asked, handing over the
    // receiver plugins' pictures it holds (the plugin windows poll them into a buffer of their own); and
    // reportPluginTestResult from onCatalogueResult when CASCADE_PLUGIN_TEST asked, naming the frame the fetch resolved on.
    // Neither changes the engine (the status report is not const only because the pipeline's accessors are not).
    // THE PLUGIN UI IS THE FRONT END'S (pump move step P3), so it hands over what it polled for the "plugin ui:" lines.
    void reportPluginStatus(const std::vector<cascade::core::HostImage>& images, const PluginUiReport& ui);
    void reportPluginTestResult(int frame) const;
    void pumpWorkers();
    void pumpAudio();
    // THE SDRPLAY SERVICE'S TROUBLE, counted on the change to it (0.99.55 / 0.99.64; master's AppWindow::pollSdrPlayService). Only the COUNTING
    // is here: the service card, its restart key and the note are the window's (ledger SDRPLAY-SERVICE, stubbed).
    void pollSdrPlayTrouble();
    cascade::source::SdrPlayServiceTrouble sdrPlayTroubleSeen_ = cascade::source::SdrPlayServiceTrouble::None;
    void pump();

    // --- THE CONTROL THREAD (stage 3b, docs/engine-stage3.md section 10) -----
    // The engine pumping itself, on a thread of its own: one controlPass()
    // per period - pump()'s phases in pump()'s order, with the transmitter's
    // CONTROL half only (the front end, on its own thread, submits the page's
    // key through its API session) - and a heartbeat of the thread's own hang
    // watchdog. While it runs, a front end talks to the engine ONLY through
    // the thread-safe surface: the engine API's table, submitCommand, the
    // snapshot, statusText, configSnapshot, setFrontEndFacts - never
    // applyCommand, the pump phases or a field. THE WINDOW STARTS IT since the
    // pump move's step P5 (AppWindow::run, before its frame loop): free-running
    // in the product, STEPPED in a bounded run (ControlThreadOptions::stepped).
    // How it is paced and driven from another thread - the wake every submit
    // gives it, the floor between passes, stepPass, runPassNow, the work posted
    // to it - is declared below; docs/engine-stage4.md records the design.
    //
    // stopControlThread() lets go of every key FIRST, from the calling thread
    // (the front end's key-up stores, under the request slot's lock, and the
    // remote's release), asks the loop to end, and joins; the loop's own last
    // act is transmitter_.stop(), made by the thread that ticks it - so stop()
    // never runs beside a tick(). A control thread stuck inside a wait is
    // still no danger to the air: with no tick, the TX thread releases the key
    // itself within kKeyAliveWait. Idempotent; teardown and ~Engine call it.
    // THE BOUND ON THE CONTROL THREAD COMING BACK (stopControlThread). The
    // key is already up before this is spent (stopControlThread lets go of it
    // first, from the calling thread), so what it waits out is the rest of
    // one control pass. Everything a pass can wait on has its own bound (the
    // audio and microphone opens' grace, the plugin rescan, a vendor call),
    // the longest of which is the source's 3000 ms, so a thread not back by
    // then is logged as late - and then JOINED, not abandoned, because the
    // thread runs on this Engine and must not outlive it (the same trade as
    // Transmitter::kThreadJoinWait; tests/test_shutdown_budget.cpp charges it).
    static constexpr std::chrono::milliseconds kControlJoinWait{3000};
    // THE LAST BOUND ON THE QUIT (0.99.121; 0.99.120 field report: Quit stood 67 s in the join of a control thread that was 35 s inside a call of the system's shell, and the person
    // ended the program from the task bar). A control thread that has not come back by this time is not coming back soon: the quit goes on WITHOUT it - the thread is let go (it can
    // only be inside a call that does not return), controlAbandoned() says so, shutdownQuiesce stops there, and EngineService::stop saves the settings and ends the process. The
    // Engine is never destroyed under that thread. TESTS shorten controlAbandonWait_.
    static constexpr std::chrono::milliseconds kControlAbandonWait{10000};
    bool controlAbandoned() const { return controlAbandoned_.load(); }
    // The destructor's first act: an Engine whose control thread was let go and is still inside its call must NEVER be destroyed (the thread runs on it). The process is ended instead
    // (ShutdownGuard::endProcess); in a test the thread has returned by then and this does nothing.
    void abandonedControlThreadGuard();
    // How often a STEPPED control thread that is idle (its front end is drawing) beats its watchdog: the wait is a heartbeat interval, not a
    // bound anyone depends on - it ends the moment a step is asked for or the thread is told to stop.
    static constexpr std::chrono::milliseconds kSteppedIdleBeat{250};
    // The safety net on a front-end thread's wait for the pass (stepPass, runPassNow): the wait ends on the pass's own notification, and this
    // is how often it looks again in case one was missed - never the way it is normally left.
    static constexpr std::chrono::milliseconds kPassWaitNet{20};
    void startControlThread();
    void startControlThread(const ControlThreadOptions& options);
    // Starts the control thread's watchdog (and its start-up budget) WITHOUT the thread, so a first pass run on the caller's thread before the thread exists
    // (EngineService::start) is already watched (review of fix/freezes, finding 5). startControlThread() then finds it running and does not start it again.
    void armControlWatchdog(const ControlThreadOptions& options);
    void stopControlThread();
    bool controlThreadRunning() const { return controlRun_.load(); }
    // Where the control thread's hang reports go (empty: none); the front end moves it with its own diagnostics switch.
    void setControlWatchdogReportDir(const std::string& dir) { controlWatchdog_.setReportDir(dir); }
    bool onControlThread() const { return controlThreadId_.load() == std::this_thread::get_id(); }
    // One pass of the control loop (the thread calls it; tests may).
    void controlPass();
    // One PART of a pass, in the pass's own order (controlPass is the three in turn). The control thread calls these.
    void runPassPart(PassPart part);
    // --- THE PASS, DRIVEN FROM ANOTHER THREAD (pump move P4/P5) ---------------
    // stepPass: for a STEPPED control thread, runs `part` on it and waits for it to finish; for a free-running one, does nothing
    // (the pass runs by itself); with no control thread at all, runs the part inline on the calling thread (the front end is
    // then the pump, as it was before the move). While it waits, a caller that is the front end's own thread (the one that
    // installed the plugin UI's applier) applies any plugin directive the part posts - a part that waits for the interface's
    // acknowledgement (the unload handshake) must find it "framing" even though the interface's frame is blocked in this call -
    // so a stepped run answers the handshake in microseconds, not by timing out.
    void stepPass(PassPart part);
    // runPassNow: wakes the control thread and waits for ONE WHOLE PASS THAT STARTED AFTER THIS CALL to finish, so everything
    // submitted before the call has been applied and published when it returns. Works on a free-running and a stepped thread (a
    // stepped one runs the three parts in turn); with no control thread it runs controlPass() inline. Returns false when the
    // pass did not come back within `bound` (a pass held by a test hook, or one stalled past it) or the control thread stopped.
    // This is the test seam for "the look after the pass" and the front end's way to say "I need a pass now".
    bool runPassNow(std::chrono::milliseconds bound = std::chrono::milliseconds(30000));
    // THE FRAME'S KICK (the capped-tail cure, docs/engine-stage4.md 6.9): the window calls it once a frame, from its own thread, and the
    // pass is woken by it - "a pass per frame" - so while frames flow the pass's timer never has to fire (it was thought that a timed wake beating against the
    // window's frame-cap wait was the capped-frame tail; 6.9 measured that it is not: the tail stayed with no timed wake at all). The timer stays as the FALLBACK: a pass is still started at the period when no kick came (a
    // headless engine never calls this and is paced exactly as before; a minimized or stalled window stops calling it and the pass is back on
    // its period within ControlThreadOptions::kickGrace). The kick is a wake that does not count as a submit's (it stamps no
    // submit-to-publish lag), obeys the floor like any wake, and is dropped when a pass began less than ControlThreadOptions::kickGap ago, so
    // a window drawing 1 000 frames a second asks for ~125 passes, not 500. A no-op with no free-running control thread (stepped: the
    // window's stepPass calls are the passes; none: the front end is the pump).
    void frameKick();
    bool controlStepped() const { return controlStepped_.load(); }
    // (A function the front end's thread called every kPassWaitNet while it waited inside stepPass or runPassNow - Engine::setFrontEndWaitBeat, the
    // window's watchdog heartbeat - was here until shell retirement R9. The window's frame is BLOCKED in that wait, not hung: it wraps its own call
    // in a WatchdogPause now (AppWindow::stepPass), and a pass part that really hangs is the control thread's own watchdog's to report.)
    // WHAT THE FREE-RUNNING PASS COSTS (the measurement run's pass-specific figures, the survey's section 4; written by the pass, read by anyone):
    // how many passes, the sum and the longest of their durations in microseconds, how many ran longer than the period, and how many were
    // started by a wake rather than by the period running out. A stepped thread keeps none (its parts are timed by the front end that asks).
    //
    // AND (the pump move's P7) THE TWO DISTRIBUTIONS the measurement run reports: a pass's duration, and the LAG from a submit's wake to the
    // publish of the pass that served it (the survey's "submit-to-publish"; a wake is any session's submit or close, Engine::submitCommand,
    // postToPass). The percentiles are the upper edge of a log-linear histogram bucket (engine/pass_stats.hpp: "at most", about 19 % wide).
    // Written by the control thread alone, with no lock and no allocation; read by anyone.
    struct PassStats {
        std::uint64_t passes = 0, sumUs = 0, maxUs = 0, overPeriod = 0, wakes = 0;
        std::uint64_t durationP50Us = 0, durationP99Us = 0;
        std::uint64_t lagCount = 0, lagSumUs = 0, lagMaxUs = 0, lagP50Us = 0, lagP99Us = 0;
        // The frame's kick (frameKick): kicks that woke the loop, kicks dropped for coming within kickGap of a pass's start, passes a kick
        // started (a pass a submit and a kick both woke counts in both), and passes the TIMER started (neither a wake nor a kick: the
        // period or the grace ran out) - the fallback's own count.
        std::uint64_t kicks = 0, kicksDropped = 0, kickedPasses = 0, timedPasses = 0;
    };
    PassStats passStats() const;
    // THE MEASUREMENT WINDOW: markPassStats() starts it (the harness calls it where its own warm-up ends), passStatsJson() reports the figures
    // since the mark (since the thread started when there was none) as one JSON object, for the measurement result.
    void markPassStats();
    std::string passStatsJson() const;
    // Passes begun and finished (whole passes; a stepped pass counts when its Back part ends).
    std::uint64_t passesBegun() const { return passesBegun_.load(); }
    std::uint64_t passesEnded() const { return passesEnded_.load(); }
    // WORK THE FRONT END MAY NOT DO ITSELF, run by the pass instead: queued here and run on the control thread at the head of the
    // next pass, after the command queues' drain (the same place a command lands), on the pumping thread with every engine field
    // legal to touch. A bounded run's seams (a device found by name, the measurement harness installing a source) use it, so
    // they never write an engine field from the window's thread while a pass runs. Wakes the control thread. Order is the order
    // of the posts.
    void postToPass(std::function<void()> work);
    // runOnPass: `work` is run with the pass out of the way, and has run when this returns (true). Where the control thread is
    // STEPPED or absent the pass is parked between its parts whenever the caller is not inside stepPass, so the work runs right here
    // on the caller's thread - exactly what a bounded run did before the move, which is what keeps its seams deterministic. Where the
    // thread is free-running the work is posted to it and awaited. Either way it never runs beside a pass, so it may read and write
    // any engine field; and it runs at most once and never after this returns (false: the pass stopped first and the work did not
    // run). The seams of a bounded run use this for every engine field they read or write.
    bool runOnPass(const std::function<void()>& work);
    // How many posted works have run (a test that needs to know one did).
    std::uint64_t passWorkRan() const { return passWorkRan_.load(); }
    // The engine's bounded waits (a plugin rescan, the audio and microphone
    // opens) bracket themselves with these: on the control thread they pause
    // the control thread's own watchdog, anywhere else the host's (the GUI's,
    // whose frame the wait then really is blocking) - OPEN 8.
    void pauseWaitWatchdog();
    void resumeWaitWatchdog();

    // --- THE ENGINE API (stage 4, engine/fox_engine_api.hpp) -----------------
    // The table's host for this engine: sessions, the command queue, results
    // and events. Built with the engine; its two pass calls run in
    // pumpFrameBegin and pumpPublish, on whichever thread pumps.
    ApiHost& api() { return *api_; }
    // THE SERVER HOST (engine/server_host.hpp): the web server and the CAT listener, which the engine OWNS since stage 5b, their configuration
    // (FOXAPI_OP_SERVER_CONFIG, the engine's half of the config file), their status and live counters.
    ServerHost& servers() { return servers_; }
    // What the web page's status is read from: the newest publish (the whole block of one), on the server's own threads. The provider the
    // engine's constructor hands the host. (CAT's figures are each connection's own session's read_state since stage 5c.)
    cascade::net::RadioStatus webStatusNow() const;
    // The C handle an in-process interface opens its sessions on.
    FoxEngine* apiHandle() { return api_->handle(); }
    // Rebuilds the API host with engine options (FoxEngineParams::options) -
    // only before any session is open (the table's create()).
    void configureApi(const std::string& options);
    // The lists read_list serves (engine_api_lists.cpp): the pumping thread
    // builds a new block only when its fingerprint moves, and hands it to the
    // API host before the publish that carries the fingerprint (listSeq).
    std::uint64_t publishApiLists();
    // Wakes the control thread for a pass now (a submit, a close): a command
    // is applied within a pass's time of its submit, not a period's.
    void wakeControl();
    // A snapshot of the interface-wait counters (see PluginUiWaitCounters).
    struct PluginUiWaitStats {
        std::uint64_t waits = 0, totalUs = 0, maxUs = 0, timeouts = 0, silenceSkips = 0;
    };
    PluginUiWaitStats pluginUiWaitStats() const {
        return {pluginUiWait_.waits.load(), pluginUiWait_.totalUs.load(), pluginUiWait_.maxUs.load(), pluginUiWait_.timeouts.load(),
                pluginUiWait_.silenceSkips.load()};
    }
    // THE ENGINE'S OWN CLOCK (pump move P4, adopted decision 5): seconds on a steady clock since this engine was built, readable from
    // any thread and always current. The pass used to ask the front end for the frame's time (EngineHost::frameTimeS), which the
    // window answered from ImGui's clock - a clock that stands still when the window does (a drag of its title bar, a modal loop) and,
    // read from the control thread, a cache the window refreshed once a frame - so the scanner's dwell, the bookmark save's debounce,
    // the audio watchdog's cadence, the radio reopen's hold-off and the recordings' elapsed time all froze with the window. They are
    // the engine's business and run on the engine's clock now.
    double clockS() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - clockOrigin_).count(); }

    // What the receiver published last: the one receiver snapshot (read()
    // and readFull() are the reader side; core/receiver_snapshot.hpp).
    std::shared_ptr<const cascade::core::ReceiverSnapshot> snapshot() const {
        return rx().receiverSnapshot_;
    }

private:
    bool tornDown_ = false;  // teardown() ran (so ~Engine does not run it again)
    // The origin of clockS(). Not const: tests/test_bookmark_save_async.cpp moves it (EngineTestAccess) to put the pass's clock where its debounce
    // cases need it, as the window's version of that test moved ImGui's.
    std::chrono::steady_clock::time_point clockOrigin_ = std::chrono::steady_clock::now();
    // THE PASS'S PACING (everything below the mutex is guarded by it unless it says atomic). The wake a submit gives the control
    // loop (wakeControl); the wake runPassNow gives it, which is exempt from the floor; and, in a stepped run, the request a
    // stepPass makes and the count of steps the thread has finished.
    std::mutex controlWakeMutex_;
    std::mutex stepRequestMutex_;             // one stepPass at a time (the request slot holds one part)
    std::condition_variable controlWakeCv_;   // the control thread waits here
    std::condition_variable passDoneCv_;      // a front-end thread waiting for a pass or a step waits here
    bool controlWake_ = false;
    bool controlWakeNow_ = false;
    // The frame's kick (frameKick), set under the mutex like the wake flags and taken by the pass that starts. Apart from controlWake_ so
    // that a kick is not a submit: it stamps no controlWakeAtNs_ and the submit-to-publish figure stays the submits'.
    bool controlKick_ = false;
    // Steady ns of the newest frameKick call (kept even when the kick was dropped: the frames are flowing) and of the newest pass start;
    // the loop reads the first to decide whether the frames are flowing (the longer fallback), frameKick reads the second for kickGap.
    // The two spans, from ControlThreadOptions, are set by startControlThread before the thread exists.
    std::atomic<std::int64_t> lastKickNs_{0};
    std::atomic<std::int64_t> passStartNs_{0};
    // The control thread's processor time at that moment, -1 where the platform cannot say: what a stop that finds the pass still running reads beside the
    // pass's age (stopControlThread).
    std::atomic<std::int64_t> passStartCpuNs_{-1};
    std::atomic<std::int64_t> kickGapNs_{0};
    std::atomic<std::int64_t> kickGraceNs_{0};
    bool stepPending_ = false;
    PassPart stepPart_ = PassPart::Front;
    std::uint64_t stepsAsked_ = 0;
    std::uint64_t stepsDone_ = 0;
    std::chrono::milliseconds controlFloor_{0};
    std::atomic<bool> controlStepped_{false};
    // THE PASS'S OWN CLOCK (Windows; the capped-tail fix, docs/engine-stage4.md). The free-running loop waits for its period, its floor
    // and a wake on a HIGH-RESOLUTION WAITABLE TIMER plus an auto-reset event (WaitForMultipleObjects) - the mechanism the frame cap
    // already uses - so it keeps its ~60 passes a second without asking the process for a finer system tick (timeBeginPeriod). Both are
    // created once (the first free-running start) and closed by ~Engine: wakeControl may run on any thread at any time, so a handle
    // that stopControlThread closed under it could be a reused one. They are void* so this header needs no windows.h. The condition
    // variable stays: a stepped run waits on it, and so does any system that cannot make the timer (Windows 10 before 1803).
    std::atomic<void*> passTimer_{nullptr};
    std::atomic<void*> passWakeEvent_{nullptr};
    // The wake the loop's waitable-timer wait needs beside the condition variable's notify (a no-op where there is no such timer).
    void kickControlWait();
    // Only the FALLBACK's request now: set when no high-resolution timer could be made and the loop fell back to the condition variable's
    // millisecond waits, which the process's timer resolution governs (timeBeginPeriod); given back by stopControlThread. 0: none.
    unsigned timerResolutionApplied_ = 0;
    struct PassStatsCounters {
        std::atomic<std::uint64_t> passes{0}, sumUs{0}, maxUs{0}, overPeriod{0}, wakes{0};
        std::atomic<std::uint64_t> lagCount{0}, lagSumUs{0}, lagMaxUs{0};
        std::atomic<std::uint64_t> kicks{0}, kicksDropped{0}, kickedPasses{0}, timedPasses{0};
    };
    PassStatsCounters passStats_;
    PassHist passDurHist_;
    PassHist passLagHist_;
    // When the first wake since the last pass started was made (steady ns; 0 none) - set by wakeControl, taken by the pass that serves it,
    // both under controlWakeMutex_. And when the newest pass finished publishing (results included).
    std::int64_t controlWakeAtNs_ = 0;
    std::atomic<std::int64_t> lastPublishNs_{0};
    struct PassMark {
        bool have = false;
        std::int64_t atNs = 0;
        std::uint64_t passes = 0, sumUs = 0, overPeriod = 0, wakes = 0, lagCount = 0, lagSumUs = 0;
        std::uint64_t kicks = 0, kicksDropped = 0, kickedPasses = 0, timedPasses = 0;
        std::uint64_t dur[PassHist::kBuckets] = {};
        std::uint64_t lag[PassHist::kBuckets] = {};
    };
    mutable std::mutex passMarkMutex_;
    PassMark passMark_;
    std::atomic<std::uint64_t> passesBegun_{0};
    std::atomic<std::uint64_t> passesEnded_{0};
    // THE BOUNDED RUN'S CATALOGUE DIAGNOSTIC (setPluginTestReport / notePluginTestFrame): armed, and the frame it names.
    std::atomic<bool> pluginTestReport_{false};
    std::atomic<int> pluginTestFrame_{0};
    // The wait a front-end thread makes for a pass or a step; applies a plugin directive for it if it is the front end's thread.
    bool waitForPassCounter(std::unique_lock<std::mutex>& lk, const std::function<bool()>& done, std::chrono::milliseconds bound);
    // WORK POSTED TO THE PASS (postToPass).
    std::mutex passWorkMutex_;
    std::vector<std::function<void()>> passWork_;
    std::atomic<std::uint64_t> passWorkRan_{0};
    void runPassWork();
    std::uint64_t apiListsFingerprint();
    std::shared_ptr<const ApiListBlock> buildApiLists(std::uint64_t fingerprint);
    void buildApiLists03(ApiListBlock& b);
    void buildApiListsSource(ApiListBlock& b);
    std::string transmitArgsSeed() const;
    std::shared_ptr<const ApiListBlock> apiLists_;  // the pumping thread's newest
    // PATCH_LIVE (API 0.3 8.12): the pass's copy of what the patch's running nodes are doing, in a block of its own
    // that moves no listSeq (ApiLiveBlock), rebuilt only when its own fingerprint moved. Once a pass, from
    // publishApiLists, on the pumping thread.
    void refreshPatchLive();
    // WHICH RUNNING I/Q DECODERS ARE BEING DENIED PART OF THE STREAM (lane MU1; core/iq_loss_watch.hpp): once every half second from publishApiLists, on the pumping
    // thread, each radio's runner is READ (publishIqShed: its bounded publish read, the existing shedFrames counts) and judged. The verdict is the text of
    // fact.plugin.starved and part of the lists' fingerprint, so the lists are rebuilt when a decoder goes over the line and again when it comes back.
    void refreshIqLoss();
    std::array<cascade::core::IqLossWatch, kMaxReceivers> iqLoss_;
    std::chrono::steady_clock::time_point iqLossAt_{};
    std::string iqLossText_;
    std::shared_ptr<const ApiLiveBlock> apiLive_;
    // The pass's readings before they are text: kept between passes so that a pass which finds nothing new (the common
    // one) reuses the room and allocates nothing. `ref` points at what the strings of the entry come from (an
    // AudioDest, a PatchDecoderFace or a patchDestError_ text), valid for the pass that took it.
    struct PatchLiveRaw {
        std::uint64_t node = 0;
        int kind = 0;
        double v0 = 0.0, v1 = 0.0;
        bool open = false;
        const void* ref = nullptr;
    };
    std::vector<PatchLiveRaw> patchLiveRaw_;
    // The receiver's radio as a patch Radio node names its device (fact.patch.receiverRadio, API 0.3 8.12): the radio
    // lent to the patch, else the one the receiver has open, "" for the generator, a file or a card the receiver
    // has not opened as a radio.
    std::string patchReceiverRadioKey() const;
    unsigned apiListsBookmarkVersion_ = 0;
    // The plugins' keys (core::pluginKey), kept so the per-pass fingerprint
    // allocates nothing: rebuilt only when the plugins' paths change.
    std::vector<std::string> apiPluginKeys_;
    std::uint64_t apiPluginPathsHash_ = 0;
    void refreshApiPluginKeys();
    // How many times rescanPlugins has run: everything the host reads from the modules' files (a descriptor's
    // strings, a refusal, the file's size) can only have changed across one, so it is hashed into the list
    // fingerprint as one value (API 0.3 8.8).
    std::uint64_t pluginScans_ = 0;
    // How many times a plugin was WOKEN or STOPPED (the decoders' create() runs with the runner's lock held, so a slow wake stalls the DSP
    // thread's next call into it for as long as it takes). With pluginScans_ it is the plugin kind of the DSP minute's NAMED events
    // (core/minute_events.hpp: context in a log line, never a reason not to file). The pass thread's, like pluginScans_.
    std::uint64_t pluginLifeEvents_ = 0;
    // The monotonic event counts the DSP minute names its events from (minuteEventsSince), for the slot being worked on.
    cascade::core::MinuteEventCounts minuteEventCounts();
    // THE DIGESTS' CLOCK (2026-11-23, review of 70d16f00): true from the moment the DSP thread has read the ring, or kDigestStartTimeoutS
    // after the receiver was started if it has not by then - so the digests ALWAYS arm, and a thread that never arrives is judged like any
    // other loss. The first judged minute is the full minute after arming (no grace that excuses anything). Says once, in the log, which of
    // the two armed it. Both digests' polls ask it.
    static constexpr double kDigestStartTimeoutS = 10.0;
    bool digestClockStarted(double now);
    // EVERY SAMPLE DISCARDED WHILE THE DSP THREAD WAS ABSENT IS SAID (before or after the digests arm): one line per episode, with its count and
    // the event that began it, written the moment the pipeline says the episode is over.
    void reportAbsentDiscards();
    // FOXAPI_OP_SCAN_SERIAL_PORTS (API 0.3): the ports the last scan found.
    std::vector<std::string> serialPorts_;
    std::uint64_t serialPortsScans_ = 0;
    // wire-a begin: the tuning / recording / display wiring lane's state (engine/wire_a.hpp); made at first use, a friend of this class.
    friend class WireA;
    std::shared_ptr<void> wireA_;
    // wire-a end
    // LAST, so it is destroyed FIRST: nothing of the engine it names is gone
    // yet when it goes, and the control thread is stopped (teardown) before
    // any member is destroyed.
    std::unique_ptr<ApiHost> api_;
    // THE SERVER HOST (stage 5a configuration and status, stage 5b the servers themselves): the web server, the CAT listener, the worker
    // that starts and stops them, the configuration restored by applyConfig and written by fillConfig. Declared AFTER api_ so it is
    // destroyed BEFORE it: the servers' providers reach the receiver snapshot and the API host (the browser's keep-alive), and no handler
    // may run once either is gone. ~ServerHost stops them (a hard stop: no thread of either survives it); Engine::shutdownQuiesce does so
    // first, before the control thread. (Stage 5e: the host also owns the image feed - the ONE accumulator that polls the receiver plugins'
    // decoders, whose worker encodes their pictures for the web server and publishes into it - and joins that worker in shutdown().)
    ServerHost servers_;
};

// The ops addressed to the open radio itself (the Source panel's device
// controls, the radar scope's gain knob and the bias tee key): a queued one
// is dropped when the radio it was asked of has gone since.
bool isDeviceScopedOp(std::uint32_t op);
// The word for an audio route (fact.radio.<n>.audio): both, left, right, none (engine_radios.cpp).
const char* radioRouteWord(int route);

}  // namespace cascade::engine

#endif  // CASCADE_ENGINE_ENGINE_HPP
