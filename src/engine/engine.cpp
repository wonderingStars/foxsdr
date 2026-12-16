// engine.cpp - the Engine's machinery from gui/app_window.cpp, moved VERBATIM (engine
// extraction stage 3a, docs/engine-stage3.md): each definition is the
// window's, renamed AppWindow:: -> Engine::, with the few lines that reached
// into the window turned into calls on the host (engine_host.hpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/engine.hpp"
#include "engine/net_radio_rows.hpp"   // lane F2: the network radio rows
#include "engine/shutdown_guard.hpp"   // 0.99.121: ShutdownGuard::endProcess, for an engine whose control thread was let go
#include "engine/slow_pass_step.hpp"
#include "engine/wire_a.hpp"   // wire-a
#include "core/companion_programs.hpp"   // companion applications shelf
#include "core/raw_file_id.hpp"
#include "core/plugin_repo_helper.hpp"   // wire-c
#include "core/preset_rate.hpp"

#include "core/band_mode.hpp"
#include "core/gain_write_log.hpp"
#include "core/config_halves.hpp"
#include "core/patch_draft.hpp"
#include "core/serial_port.hpp"
#include "core/add_all_plan.hpp"
#include "core/patch_io.hpp"
#include "core/patch_levels.hpp"
#include "core/patch_plan.hpp"
#include "engine/radio_scope.hpp"
#include "core/radio_reporter.hpp"
#include "core/radio_events.hpp"
#include "core/radio_setup.hpp"   // which USB ids are SDRplay's (withoutSdrPlayRadios)
#include <algorithm>
#include <charconv>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <system_error>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include "core/version.hpp"
#include "core/crash_handler.hpp"
#include "core/breadcrumb.hpp"
#include "core/frame_timing.hpp"
#include "core/damaged_file.hpp"
#include "core/crash_upload.hpp"
#include "core/diag_log.hpp"
#include "core/radio_handoff.hpp"
#include "core/radio_holder.hpp"   // lane KM1: which program may hold a busy radio
#include "core/auto_gain_note.hpp"   // lane KM1: automatic gain the radio would not take
#include "engine/radio_refusal_data.hpp"
#include "core/event_trail.hpp"
#include "core/freq_import.hpp"
#include "core/diag_report.hpp"
#include "core/machine_state.hpp"
#include "core/audio_probe_backoff.hpp"
#include "core/dsp_baseline.hpp"
#include "core/issue_report.hpp"
#include "core/i18n.hpp"
#include "core/utf8_text.hpp"
#include "core/image_write.hpp"
#include "core/package_identity.hpp"
#include "core/rate_follow_status.hpp"
#include "core/soundcard_panel.hpp"
#include "dsp/window.hpp"
#include "core/running_view.hpp"
#include "net/control_ops.hpp"
#include "net/status_compose.hpp"
#include "core/thread_beats.hpp"
#include "core/tune_control.hpp"
#include "source/sdrplay_saved_hint.hpp"
#include "source/iq_file_source.hpp"
#include "source/raw_iq_net_source.hpp"
#include "source/rtl_tcp_source.hpp"
#include "source/kiwisdr_source.hpp"
#include "engine/wire_b_sources.hpp"   // wire-b
#include "source/one_radio_rows.hpp"
#include "source/rsp_rows.hpp"
#include "source/soapy_enum_proc.hpp"
#include "core/device_scan_plan.hpp"
#include "usb/usb_device.hpp"
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <timeapi.h>
#endif

#include "core/audio_open.hpp"
#include "core/bias_tee.hpp"
#include "core/mic_words.hpp"
#include "engine/airspy_panel.hpp"
#include "core/plugin_calls.hpp"
#include "core/plugin_store_reasons.hpp"
#include "core/plugin_settings_follow.hpp"
#include "core/receiver_tables.hpp"
#include "core/source_fallback.hpp"
#include "core/tx_frequency.hpp"
#include "core/tx_program_guard.hpp"


namespace cascade::engine {

namespace rre = cascade::core::radioreport;   // mustfix-b: a refusal the driver did not say is said here (RefusalWatch)
namespace { thread_local std::uint64_t g_tuneRefusalMark = 0; }   // refusalSequence() just before applyRetuneNow's tune call, read by noteTuneRefused on the same thread
// THE NATIVE OPEN THAT FAILED AND WAS THEN SERVED BY SOAPYSDR (mustfix-b, the route fallback). The worker that opened the radio knows the native driver's failure and its sentence;
// the engine's labels (the model the owner's reports name the radio by) are the GUI thread's. So the worker leaves what failed here and finishDeviceOpen, on the GUI thread, files
// it as the radio_fail it is: the owner's rule is every radio failure, not only the recovery that followed it.
namespace {
struct FellBackNative {
    std::string kind, args, error;
    double requestRateHz = 0.0;
    bool recovery = false, savedRetry = false;
    long long openMs = -1;
    bool startHeld = false;   // the native try's journal start was not written (DeviceOpenResult::startHeld)
};
std::mutex g_fellBackMutex;
std::vector<FellBackNative> g_fellBack;
}  // namespace

// The helpers moved out of src/gui keep their namespace (cascade::gui), so
// the code that moved with them reads exactly as it did.
using namespace cascade::gui;
using cascade::i18n::tr;
using cascade::i18n::trId;
using cascade::gui::kBwCount;
using cascade::gui::kBwHz;
using cascade::gui::bandwidthStepIndex;
using cascade::gui::formatBandwidth;

// The Pipeline is built exactly as the window built it: the same rate, FFT
// length and smoothing (core/receiver_tables.hpp), audio on.
Engine::Engine() : Engine(ownHost_) {}

std::size_t Engine::receiverCount() const {
    std::size_t n = 0;
    for (std::uint32_t mask = receiverMask_.load(std::memory_order_acquire); mask != 0u; mask >>= 1u) { n += mask & 1u; }
    return n;
}

Engine::Engine(EngineHost& host)
    : host_(&host),
      receivers_(Receiver::makeSlots(cascade::core::Pipeline::Config{kSampleRateHz, kFftSize, kAveragingAlpha,
                                                                     /*audioEnabled=*/true})),
      api_(std::make_unique<ApiHost>(*this, std::string())) {
    // THE RECOVERY COUNTERS' BASELINE IS THIS MOMENT (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31). The watch used to take the first reading
    // its first poll made as the baseline, which is right for counters that cannot move before the first frame and wrong for the plugin containment's and the
    // per-thread watchdog's: the first pass runs the plugin phase (a plugin that faults in create() on every launch is absorbed THERE) before the health poll
    // at the end of the same pass, so the poll's baseline swallowed the fault most worth reporting. What the process counted before this engine existed is not
    // its news; everything after is.
    recoveryWatch_.baseline(recoveryReadings());
    // THE RING A TRANSMITTING PLUGIN'S AUDIO ARRIVES THROUGH (host API level 2; stub campaign B13): the runner holds the writing end, the Transmitter the reading end, and neither holds
    // a pointer to the other. Harmless with no plugin: nothing writes, and nothing reads unless a plugin's key is the only key down.
    transmitter_.setPluginLink(txLink_);
    pluginRunner_.setTxLink(txLink_);
    // PLUGINS MAY CHANGE THE RECEIVER ONLY ONCE THE ENGINE HAS SAID TRANSMIT IS CLOSED (lane E20B): nobody has asked yet.
    pluginApi_->setOutsideChangeRefused(true);
    // WHETHER THE RADIO IS KEYED, for the watchdog's worker-wedge reports (core/thread_beats.hpp, 6.27): a DSP thread that stops in the
    // middle of a transmission says so in its report. One relaxed atomic read of the transmitter's own flag, called from the watchdog's
    // thread; the monitor never keys or un-keys anything - the dead-man's handles are the transmitter's own. Taken away at the head of
    // ~Engine, before the transmitter it reads is destroyed.
    cascade::core::beats::Registry::setKeyedProbe(this, [this] { return transmitter_.transmitting(); });
    // A directive posted wakes a front-end thread that is waiting for the pass (waitForPassCounter): the pass it waits for may be
    // waiting, in turn, for that thread to apply the directive. The lock is taken and dropped so a waiter between its check and
    // its wait cannot miss the notify.
    pluginLink_.setOnPost([this] {
        { std::lock_guard<std::mutex> lk(controlWakeMutex_); }
        passDoneCv_.notify_all();
    });
    // THE ENGINE OWNS THE WEB SERVER AND THE CAT LISTENER (stage 5b), and they answer from the engine's own publish. Installed once, before
    // any start (a server refuses to change a provider while it runs): the browser's status is the whole block of one publish; (stage 5d) the
    // web server holds ONE SESSION on the table while it runs - the browser's control is that session's submits, and the browser's own poll of
    // its status is that session's heartbeat (API 0.2: only an interface's heartbeat counts), never its PTT re-assertions - and (stage 5c)
    // every CAT connection gets a SESSION of its own: its figures are that session's read_state and its sets are that session's submits. They
    // run on the servers' threads and read nothing but the snapshot and the API host, which outlive them (servers_ is the last member:
    // ~Engine, and shutdownQuiesce before it, stop them first - which closes every session). The host is reached through api_ at the call:
    // configureApi replaces it, before any server starts. The bookmark rows of a browser's request name the ids of the Full block its status
    // is served from, read here at the post.
    ServerHost::Providers providers;
    providers.webStatus = [this] { return webStatusNow(); };
    providers.webSession = [this](const std::string& label) {
        return openWebSession(*api_, [this] { return rx().receiverSnapshot_->readFull()->bookmarkIds; }, label);
    };
    providers.catSession = [this](const std::string& label) { return openCatSession(*api_, label); };
    // The TCI server's connections and the UDP audio's reader are sessions of their own as well (engine/server_host.cpp): a TCI connection serves every
    // radio through one session; the UDP stream reads the one radio it was configured for.
    providers.tciBackend = [this](const std::string& label) { return openTciBackend(*api_, label); };
    providers.udpReader = [this](int radio) { return openUdpAudioReader(*api_, radio, "udp:" + std::to_string(radio)); };
    // (stage 5e) The receiver plugins' pictures: the host's image feed owns the ONE accumulator that polls the decoders (a decoder offers a
    // picture once, so two pollers would split them), through the runner this engine owns.
    providers.pollImages = [this](std::vector<cascade::core::HostImage>& out) { pollAllImages(out); };
    providers.isPrivatePlugin = [this](const std::string& name) { return pluginIsPrivate(name); };
    servers_.attach(std::move(providers));
}

// What the web page's status reads: the whole block of one publish - figures and lists together - so a browser can never be shown two fields
// from different publishes. The lock inside readFull() is held for a reference count (or the install of a handed-over block); the publish
// only ever try-locks it (core/receiver_snapshot.hpp). (AppWindow::webStatusNow, moved here with the server.)
cascade::net::RadioStatus Engine::webStatusNow() const {
    const std::shared_ptr<const cascade::core::ReceiverSnapshot::Full> full = rx().receiverSnapshot_->readFull();
    return cascade::net::composeRadioStatus(full->state, full->lists.get());
}

// (CAT's figures - frequency, offset, rate, mode, bandwidth, run state - are not read here any more: each connection reads them through
// the session it holds, the table's read_state; stage 5c deleted Engine::catStatusNow, and with it the Full-block fallback - the
// connection retries a read that overlapped a publish once and keeps its last good figures.)

void Engine::configureApi(const std::string& options) {
    api_ = std::make_unique<ApiHost>(*this, options);
    servers_.setHosting(api_->hostsServers());  // a hermetic test engine binds nothing (stage 5b)
    apiLists_.reset();  // the new host is handed a block on the next publish
    apiLive_.reset();   // ...and the patch's live readings (API 0.3 8.12)
}

void Engine::wakeControl() {
    {
        std::lock_guard<std::mutex> lk(controlWakeMutex_);
        controlWake_ = true;
        // The first wake since the last pass started: what the lag to the publish is measured from (engine/pass_stats.hpp).
        if (controlWakeAtNs_ == 0) {
            controlWakeAtNs_ = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
    }
    controlWakeCv_.notify_one();
    kickControlWait();
}

// The control loop's timer wait is not a condition variable's: a wake sets the event that wait also listens to. The flags the wake set
// (under controlWakeMutex_) are set BEFORE this, and the event stays signalled until the loop's wait takes it, so a wake that lands between
// the loop's check of the flags and its wait is not lost.
void Engine::kickControlWait() {
#ifdef _WIN32
    if (void* const ev = passWakeEvent_.load(std::memory_order_acquire); ev != nullptr) { (void)::SetEvent(static_cast<HANDLE>(ev)); }
#endif
}

// THE FRAME'S KICK (docs/engine-stage4.md 6.9). Called by the window, once a frame, on its own thread. Same protocol as a submit's wake - the
// flag under the mutex, then the notify and the event - but a flag of its own: a kick stamps no controlWakeAtNs_, so the submit-to-publish
// figure stays the submits'. Nothing happens unless the free-running loop is there to be woken.
void Engine::frameKick() {
    if (!controlRun_.load() || controlStepped_.load() || onControlThread()) { return; }
    const std::int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    lastKickNs_.store(nowNs, std::memory_order_relaxed);  // the frames are flowing, whether or not this one starts a pass
    {
        // The gap is tested and the flag set under the lock the loop clears the flags and stamps passStartNs_ under, so a kick can never be
        // judged against the OLD pass's start and then set the flag after the new pass has taken its own (one spurious pass a flood).
        std::lock_guard<std::mutex> lk(controlWakeMutex_);
        if (const std::int64_t gapNs = kickGapNs_.load(std::memory_order_relaxed);
            gapNs > 0 && nowNs - passStartNs_.load(std::memory_order_relaxed) < gapNs) {
            passStats_.kicksDropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        controlKick_ = true;
    }
    passStats_.kicks.fetch_add(1, std::memory_order_relaxed);
    controlWakeCv_.notify_one();
    kickControlWait();
}

// A front end that did not take the engine down itself (a headless one, a
// test) gets the same teardown, in the same order, here.
//
// SAFETY (engine/stage3b-pre, the Low item docs/engine-stage3.md OPEN
// (fallback teardown)): a WELL-BEHAVED external front end (gui::AppWindow)
// ALWAYS calls teardown() itself before engineHolder_ is destroyed
// (AppWindow::~AppWindow), which sets tornDown_ and makes this whole block
// dead code for it. The one way this block runs with an EXTERNAL host_ is
// the front end's OWN CONSTRUCTOR throwing before it ever reaches that
// point: engineHolder_ is declared FIRST in AppWindow (so destroyed LAST),
// which means by the time this destructor body runs, every AppWindow member
// declared AFTER engineHolder_ may already be gone - even though AppWindow's
// own destructor never runs at all (construction failed, so the object was
// never "born"). AppWindow's vtable is still AppWindow's throughout that
// unwind (its own destructor never started), so calling any EngineHost hook
// here would dispatch, through that still-valid vtable, straight into
// AppWindow's override - which then reads AppWindow's OWN data members,
// some of which the unwind has already destroyed. So: BEFORE running any
// teardown here, repoint host_ at the engine's OWN host. A headless engine
// already has host_ == &ownHost_ (this is then a no-op); a real AppWindow
// that reaches here is, by construction, one whose teardown() the front end
// never got to call - so it has never told the engine anything host_
// specific needs doing, and detaching is the only safe choice. Proven with
// tests/test_engine_fallback_teardown.cpp (a throwing constructor seam).
Engine::~Engine() {
    abandonedControlThreadGuard();
    if (consentWatch_) { consentWatch_->abandonWaits(); }   // (a sender waiting for the settings file lets go of the hook at once)
    cascade::core::consent::clearSendHook(this);   // two copies (brief 83)
    consentFlush(1500);
    stopHandoffServer();   // field fix A2: the pipe's thread is joined before anything it could ask about goes
    wireBShutdown();   // wire-b: every network I/Q output ends while the pipelines still exist
    cascade::core::beats::Registry::clearKeyedProbe(this);
    if (!tornDown_) {
        host_ = &ownHost_;
        // The front end's applier points into a window that is, by construction of this path, no longer there.
        setPluginUiApplier({});
        stopTransfers();
        sessionShutdown();   // sessions (RB1): the writers and the player, while the radios they tap still stand
        wireCShutdown();   // wire-c: the listeners and CAT sessions of wiring lane C are closed while the API host they use still stands (an engine that is destroyed without shutdownQuiesce)
        teardown();
        cascade::core::health::drainRecovered();   // THE RAISED WORDS BECOME REPORTS FIRST (ReaderLeak, CloseLeak are only a bit until drained; the pass that drains them has stopped)
        (void)cascade::core::issue::flushWritesAtShutdown();   // (the same bound, spent once per process: a teardown that raised an issue lands it)
    }
#ifdef _WIN32
    // The control thread is gone (teardown, above or earlier): nothing waits on, or sets, these any more.
    if (void* const t = passTimer_.exchange(nullptr); t != nullptr) { (void)::CloseHandle(static_cast<HANDLE>(t)); }
    if (void* const e = passWakeEvent_.exchange(nullptr); e != nullptr) { (void)::CloseHandle(static_cast<HANDLE>(e)); }
#endif
}

void Engine::abandonedControlThreadGuard() {
    if (!controlAbandoned_.load()) { return; }
    {
        std::lock_guard<std::mutex> lk(controlExitMutex_);
        if (controlExited_) { return; }   // the thread came back after all: nothing runs on this Engine any more
    }
    // The thread is still inside its call and runs on this object: returning would destroy the Engine under it. The process ends here instead (the quit's last step, as EngineService::stop
    // would have made it).
    cascade::core::diagWarnf("engine: ending the process - the control thread is still inside a call that does not return");
    ShutdownGuard::endProcess(0);
}

namespace {

// THE NATIVE ROWS THAT ARE RADIOS FOUND, not choices offered: scanNative() ALWAYS appends two address rows (an ADALM-Pluto's and an rtl_tcp server's, which
// a scan cannot find), so `nativeDevices_.empty()` was never true after a scan and `scan_none` and the "a radio was listed" milestone could only fire in the
// moments before the native scan first ran (radio reports, L1: 34 installs ever sent scan_none).
std::size_t foundNativeRows(const std::vector<cascade::source::NativeDeviceInfo>& rows) {
    std::size_t n = 0;
    for (const cascade::source::NativeDeviceInfo& d : rows) {
        if (d.driver != kPlutoDriverKey && d.driver != kRtlTcpDriverKey && !isNetworkRadioRow(d)) { ++n; }   // (a network radio found by the search is not a USB radio found: not a scan_none / milestone fact)
    }
    return n;
}

// Recording destination: %USERPROFILE%/Documents/SDR-recordings per spec.
// Computed once at construction; the directory itself is created by
// Recorder::start on the first take, never at startup. An unset USERPROFILE
// (deliberately stripped environment) falls back to a relative directory —
// the same "stay writable" philosophy as ConfigStore::defaultPath's ".".
std::string defaultRecordDir() {
    const char* home = std::getenv("USERPROFILE");
    if (home == nullptr || *home == '\0') { home = std::getenv("HOME"); }
    if (home == nullptr || *home == '\0') { return "SDR-recordings"; }
    return std::string(home) + "/Documents/SDR-recordings";
}

// The WatchdogPause the window's plugin rescan held (core/hang_watchdog.hpp):
// paused now, resumed on every way out of the scope - the watchdog of the
// thread the wait is on (Engine::pauseWaitWatchdog; OPEN 8).
class WaitWatchdogPause {
public:
    explicit WaitWatchdogPause(Engine& e) : e_(e) { e_.pauseWaitWatchdog(); }
    ~WaitWatchdogPause() { e_.resumeWaitWatchdog(); }
    WaitWatchdogPause(const WaitWatchdogPause&) = delete;
    WaitWatchdogPause& operator=(const WaitWatchdogPause&) = delete;

private:
    Engine& e_;
};

}  // namespace

namespace {

// THE RSP's THREE OTHER SWITCHES, EACH ONE DRIVER WIDE. Same argument as
// withBiasTee - they are not ports and not gains, and DeviceSource would have
// to invent an answer for every source that has no such thing - but each of
// these is offered by exactly one driver, so there is no dispatch to do
// beyond the cast, and the per-MODEL question is the one that matters: an
// RSP1A has no HDR mode, an RSPdx has no DAB notch, and the driver answers
// for the device that is actually open rather than for the family.
template <typename Fn>
bool withRfNotch(cascade::source::DeviceSource* dev, Fn&& fn) {
    auto* sp = dynamic_cast<cascade::source::SdrPlaySource*>(dev);
    if (sp == nullptr || !sp->rfNotchSupported()) { return false; }
    return fn(*sp);
}

template <typename Fn>
bool withDabNotch(cascade::source::DeviceSource* dev, Fn&& fn) {
    auto* sp = dynamic_cast<cascade::source::SdrPlaySource*>(dev);
    if (sp == nullptr || !sp->dabNotchSupported()) { return false; }
    return fn(*sp);
}

// E4000 OFFSET TUNING (row R12): an rtl_tcp server whose header names an E4000 (hasOffsetTuning()); an R820T, an R828D and every other
// source have none, so the control is offered only where the driver says so.
template <typename Fn>
bool withOffsetTuning(cascade::source::DeviceSource* dev, Fn&& fn) {
    auto* rt = dynamic_cast<cascade::source::RtlTcpSource*>(dev);
    if (rt == nullptr || !rt->hasOffsetTuning()) { return false; }
    return fn(*rt);
}

// DIRECT SAMPLING (row R11): the native RTL-SDR driver on a tuner that is not a Blog V4; a choice, not a switch (0 automatic, 1 never, 2 I branch, 3 Q branch).
template <typename Fn>
bool withDirectSampling(cascade::source::DeviceSource* dev, Fn&& fn) {
    auto* rt = dynamic_cast<cascade::source::RtlSdrSource*>(dev);
    if (rt == nullptr || !rt->directSamplingSupported()) { return false; }
    return fn(*rt);
}

// THE ANALOGUE IF BANDWIDTH (G1-14, screen lane S5b): the native RTL-SDR driver; 0 is automatic (the sample rate), else Hz.
template <typename Fn>
bool withIfBandwidth(cascade::source::DeviceSource* dev, Fn&& fn) {
    auto* rt = dynamic_cast<cascade::source::RtlSdrSource*>(dev);
    if (rt == nullptr) { return false; }
    return fn(*rt);
}

// THE SOAPY DRIVER'S OWN BANDWIDTH AND SETTINGS (G1-15a/b, screen lane S5b): any radio opened through a SoapySDR module. What the driver reports is turned into facts (radio.N.soapy.*) at open and after every write;
// nothing is assumed about a driver, and a driver with neither a bandwidth range nor a setting publishes nothing.
template <typename Fn>
bool withSoapyDriver(cascade::source::DeviceSource* dev, Fn&& fn) {
    auto* sp = dynamic_cast<cascade::source::SoapySource*>(dev);
    if (sp == nullptr) { return false; }
    return fn(*sp);
}

std::string soapyJoin(const std::vector<std::string>& v) {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i > 0) { out += '|'; }
        for (const char ch : v[i]) { out += ch == '|' ? '/' : ch; }
    }
    return out;
}

// (suffix, value) pairs, the suffix after "radio.N.soapy."; empty when the driver has neither a bandwidth range nor a setting.
void soapyFacts(cascade::source::SoapySource& d, std::vector<std::pair<std::string, std::string>>& out) {
    out.clear();
    const cascade::source::SoapySource::BandwidthInfo bw = d.bandwidthInfo();
    const std::vector<cascade::source::SoapySource::SettingInfo> list = d.listSettings();
    if (!bw.supported && list.empty()) { return; }
    const auto num = [](double v) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%.10g", v);
        return std::string(buf);
    };
    if (bw.supported) {
        out.emplace_back("bandwidth", num(bw.currentHz));
        out.emplace_back("bandwidthLo", num(bw.loHz));
        out.emplace_back("bandwidthHi", num(bw.hiHz));
    }
    out.emplace_back("count", std::to_string(list.size()));
    for (std::size_t i = 0; i < list.size(); ++i) {
        const auto& s = list[i];
        const std::string p = std::to_string(i) + ".";
        out.emplace_back(p + "key", s.key);
        out.emplace_back(p + "name", s.name);
        if (!s.description.empty()) { out.emplace_back(p + "description", s.description); }
        out.emplace_back(p + "type", s.type == cascade::source::SoapySource::SettingType::Bool ? "bool" : s.type == cascade::source::SoapySource::SettingType::Int ? "int" : s.type == cascade::source::SoapySource::SettingType::Float ? "float" : "string");
        out.emplace_back(p + "value", s.value);
        out.emplace_back(p + "default", s.defaultValue);
        if (!s.units.empty()) { out.emplace_back(p + "units", s.units); }
        if (s.hasRange) {
            out.emplace_back(p + "min", num(s.lo));
            out.emplace_back(p + "max", num(s.hi));
        }
        if (!s.options.empty()) {
            out.emplace_back(p + "options", soapyJoin(s.options));
            out.emplace_back(p + "optionNames", soapyJoin(s.optionNames));
        }
    }
}
template <typename Fn>
bool withHdrMode(cascade::source::DeviceSource* dev, Fn&& fn) {
    auto* sp = dynamic_cast<cascade::source::SdrPlaySource*>(dev);
    if (sp == nullptr || !sp->hdrModeSupported()) { return false; }
    return fn(*sp);
}

// THE RX888's ADC PAIR, and they travel together because they are one GPIO
// word and one decision: dither trades a little noise floor for spurs that
// stop sitting on exact frequencies, and the output randomiser undoes the
// FX3's own scrambling. The randomiser is ONE switch on purpose - the driver
// flips the chip and the host-side de-randomiser in the same call, because
// turning it on at the chip alone turns the whole band into noise.
template <typename Fn>
bool withAdcSwitches(cascade::source::DeviceSource* dev, Fn&& fn) {
    auto* r = dynamic_cast<cascade::source::Rx888Source*>(dev);
    if (r == nullptr) { return false; }
    return fn(*r);
}

// Takes a resolved device-open result and lets it go, which is precisely what
// closes the device: the result owns the SoapySource and its destructor is the
// close. Templated only so it can live here, at file scope, without naming
// AppWindow's private result type.
template <typename Fut>
void drainDeviceOpen(Fut& f) {
    try {
        auto r = f.get();
        (void)r;  // destroyed here; ~SoapySource releases the handle
    } catch (...) {
        // A worker that threw has no device to release. Never propagate: this
        // runs during teardown, and on the detached path with no catcher above
        // it at all.
    }
}

// The scan's equivalent, and it is deliberately NOT drainDeviceOpen. That one
// exists to CLOSE a device — the result owns the SoapySource. A scan result
// owns nothing but an enumeration list of strings, so there is no handle at
// stake and this drain has exactly one job: let the future's blocking
// destructor run somewhere that is not the GUI thread.
template <typename Fut>
void drainSoapyScan(Fut& f) {
    try {
        auto r = f.get();
        (void)r;  // just an enumeration list; dropped here
    } catch (...) {
        // Never propagate: this runs during teardown, and on the detached path
        // with no catcher above it at all.
    }
}

// The Display sliders keep at least this many dB between min and max: a
// thinner span renders as a near-solid waterfall and a wall-to-wall trace,
// and a zero/inverted span would degrade to the widgets' flat-line fallback.
constexpr float kMinDbSpan = 10.0f;

constexpr double kSoapyRateHz[] = {1.0e6, 2.0e6, 4.0e6, 8.0e6};

constexpr int kSoapyRateDefaultIndex = 1;  // 2 MS/s

constexpr float kSoapyGainDefaultDb = 30.0f;


// SoapyAudio advertises every sound card on the machine as a SoapySDR device.
// They are not receivers: no tuner (centerFrequencyHz reads 0), no RF, and
// selecting one silently swaps your radio for a microphone input — which then
// gets persisted to config and restored on the next launch, so the real SDR
// appears to have "stopped being detected". They are filtered out of the
// Source list entirely, matching the policy --soapy-check already applies.
bool isAudioDriver(const std::string& args) {
    return args.find("driver=audio") != std::string::npos;
}

// Index of the value in arr[0..n) closest to x (ties resolve low). Used to
// point preset combos at whatever a config file or device readback holds.
int nearestIndex(const double* arr, int n, double x) {
    int best = 0;
    for (int i = 1; i < n; ++i) {
        if (std::fabs(arr[i] - x) < std::fabs(arr[best] - x)) { best = i; }
    }
    return best;
}

// The same for a device's own rate list, which is what the Rate combo shows
// now - twelve rows on an RTL-SDR, ten on a HackRF, four on a Soapy driver
// that reports none. Empty answers 0, which is the "no selection" the combo
// draws as blank rather than reading past the end of a vector.
int nearestIndex(const std::vector<double>& v, double x) {
    if (v.empty()) { return 0; }
    return nearestIndex(v.data(), static_cast<int>(v.size()), x);
}

// Scanner user-tune detection slack, Hz. Far above double rounding through
// (absHz - offset) + offset (nano-Hz at 9.99 GHz) and far below the smallest
// manual tuning action (the readout's 1 Hz digit), so it can neither
// false-trigger on arithmetic noise nor miss a real user tune.
constexpr double kScanUserTuneEpsHz = 0.5;

// What the Sinks panel says while a device has not answered yet. Named because
// it is both written and tested for: a user switch takes its own line down
// again, and must not take the audio watchdog's recovery note with it.
// The note is stored TRANSLATED (the Sinks panel draws audioHealthNote_ as it
// stands), so it is written and compared through tr() in both places.
const char* const kAudioBusyNote = FOX_TR_NOOP("audio device busy - still opening");
// ...and what it says when the picked device refused and the sound carried on where it was. Taken down by the next pick that works.
const char* const kAudioRefusedPickNote = FOX_TR_NOOP("That sound output would not start, so FoxSDR is still playing through the one you had before.");
// ...and when there is no sound at all.
const char* const kAudioStoppedNote = FOX_TR_NOOP("The sound stopped and FoxSDR could not start it again. Check that your speakers or headphones are connected, then choose them again under Sinks.");
// Monotonic milliseconds for the retune coalescer — steady_clock, because a
// wall-clock step (NTP, DST) must never stall or flood the tune pacing.
double steadyNowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch())
        .count();
}

FoxCommandResult commandResultFor(const FoxCommand& c) {
    FoxCommandResult r;
    std::memset(&r, 0, sizeof(r));
    r.structSize = static_cast<std::uint32_t>(sizeof(FoxCommandResult));
    r.status = FOXAPI_OK;
    r.op = c.op;
    return r;
}

// Plugin keys (module file names) carried one per line in a command's text.
std::vector<std::string> linesOf(const std::string& text) {
    std::vector<std::string> out;
    std::size_t from = 0;
    while (from <= text.size()) {
        std::size_t to = text.find('\n', from);
        if (to == std::string::npos) { to = text.size(); }
        if (to > from) { out.push_back(text.substr(from, to - from)); }
        from = to + 1;
    }
    return out;
}

// The ops addressed to the open radio itself - the Source panel's device
// controls, the radar scope's gain knob and the bias tee key.
bool isDeviceScoped(std::uint32_t op) {
    switch (op) {
        case FOXAPI_OP_SET_SAMPLE_RATE:
        case FOXAPI_OP_SET_GAIN:
        case FOXAPP_OP_SET_GAIN_NO_READBACK:
        case FOXAPI_OP_SET_DEVICE_AGC:
        case FOXAPI_OP_SET_ANTENNA:
        case FOXAPI_OP_SET_BIAS_TEE:
        case FOXAPI_OP_SET_DEVICE_OPTION:
            return true;
        default:
            return false;
    }
}

}  // namespace

bool isDeviceScopedOp(std::uint32_t op) { return isDeviceScoped(op); }

namespace {

// The shortest decimal that reads back as `f`, as a double: 0.4f -> 0.4.
// No allocation (two stack buffers); used for the handful of float-kept
// figures the publish carries.
double floatAsDecimal(float f) {
    if (!std::isfinite(f)) { return static_cast<double>(f); }
    char buf[32];
    const std::to_chars_result t = std::to_chars(buf, buf + sizeof(buf), f);
    double d = static_cast<double>(f);
    if (t.ec == std::errc()) { (void)std::from_chars(buf, t.ptr, d); }
    return d;
}

// THE FIXED GAIN OF A RECEIVER'S AGC AS PUBLISHED AND SAVED (lane C): in Off the pipeline's own value is the truth - entering Off froze the gain the loop
// held, which is not what was last set - and in every other mode it is the value last set or loaded, which is what Off will use if the user sets it
// next (the engine sets the mode first and the fixed gain after it, so that a loaded value survives the switch).
float agcFixedGainShown(const Receiver& rx) {
    if (rx.agcMode_ == static_cast<int>(FOXAPI_AGC_OFF)) {
        const float live = rx.pipeline_.agcFixedGainDb();
        if (std::isfinite(live)) { return live; }
    }
    return rx.agcFixedGainDb_;
}

// A scanner timing as the state publishes it (API 0.3 8.6): whole milliseconds, rounded to the
// nearest (a half goes up), 0 for a negative or NaN - which Scanner::configure floors the same
// way - and saturating at the top of a uint32.
std::uint32_t wholeMilliseconds(double ms) {
    if (!(ms >= 0.0)) { return 0u; }
    if (ms >= 4294967295.0) { return 0xFFFFFFFFu; }
    return static_cast<std::uint32_t>(std::floor(ms + 0.5));
}

// The bytes of `s` into a fixed field, cut at its size less the NUL, the rest
// of the field zeroed. RAW BYTES, not a UTF-8 cut: the RDS decoder passes the
// bytes at 0x80 and above through as it received them (dsp/rds.cpp,
// sanitizeChar), and the window drew them as they came. No allocation.
void copyFixed(char* dst, std::size_t cap, const std::string& s) {
    if (dst == nullptr || cap == 0) { return; }
    const std::size_t n = std::min(s.size(), cap - 1);
    std::memcpy(dst, s.data(), n);
    std::memset(dst + n, 0, cap - n);
}

}  // namespace

void Engine::refreshDiagContext() {
    cascade::core::DiagContext ctx;
    ctx.version = cascade::versionString();
    ctx.commit = cascade::gitCommit();
    ctx.os = cascade::core::osDescription();
    ctx.arch = cascade::core::archDescription();
    ctx.mode = kModeNames[rx().modeIndex_];
    ctx.sourceKind = rx().sourceKind_;
    ctx.sampleRateHz = rx().pipeline_.activeSource().sampleRateHz();
    // ANY RADIO, not just a Soapy one: what this flag tells a report reader
    // is whether third-party or USB driver code was live in the process, and
    // a native driver is as much a device open as a vendor module is.
    ctx.deviceOpen = (rx().device_ != nullptr);
    // MODEL ONLY - sanitiseDevice strips the serial, exactly as the usage
    // report does. A report is a support artefact, not a hardware fingerprint.
    ctx.sdrModel = cascade::core::scrubModel(rx().deviceModel_);
    // The crystal correction and how it is applied - never a frequency.
    ctx.ppm = ppmDiagText();
    // THE PATCH PAGE'S RADIOS, by driver kind and nothing else: the part of the
    // node's device key before its '|' (a generator is "siggen", a recording is
    // "iqfile"), so the key's arguments - a serial, a path - are never read into
    // the block. A fault on a patch radio otherwise reads as a fault with no radio
    // at all (the 0.99.59 `sdrplay` report: `source: siggen`, `device-open: no`).
    // One entry per RUNNING radio (patchRadios_), not per node on the canvas.
    for (const auto& running : patchRadios_) {
        const cascade::core::patch::Node* node = patchGraph_.find(running.first);
        const std::string key = node != nullptr ? node->device : std::string();
        const std::string driver = cascade::core::patch::deviceDriver(key);
        ctx.patchRadioKinds.push_back(driver.empty() ? key.substr(0, key.find('|')) : driver);
    }
    std::sort(ctx.patchRadioKinds.begin(), ctx.patchRadioKinds.end());
    // The other software's DLLs in this process, by file name (0.99.69): what the watch has
    // seen at start and since. In the one builder, so a bundle and a fault report say the
    // same thing about it.
    ctx.foreignModules = foreignModules_.contextValue();
    // The Updates setting (field-early-warning), so a report from a beta copy is read against the beta copies' own rate. One of two words; the
    // context block says anything else is not recorded. The setting is the interface's half (core/config_halves.hpp): the engine holds the copy
    // the interface last sent, under the half's own mutex.
    {
        std::lock_guard<std::mutex> halfLock(interfaceHalfMutex_);
        ctx.updateChannel = interfaceCfg_.updateChannel;
    }
    // The sound path: the same facts the Sinks panel's chip and the rail's
    // volume, mute and squelch controls show, none of them a frequency.
    {
        cascade::sink::AudioOut& out = rx().pipeline_.audio();
        const bool opening = rx().audioOpen_.inFlight();
        cascade::core::DiagAudio& a = ctx.audio;
        a.known = true;
        a.opening = opening;
        if (!opening) {
            a.everOpened = out.everOpened();
            a.alive = a.everOpened && out.streamAlive();
            a.channels = out.channels();
            a.hostApi = out.openedHostApi();
        }
        a.restarts = rx().audioRecoveries_ > 0 ? static_cast<unsigned>(rx().audioRecoveries_) : 0u;
        a.volumePercent = static_cast<int>(std::lround(static_cast<double>(rx().volume_) * 100.0));
        a.mutedByUser = rx().userMuted_;
        a.mutedByPlugin = !muteSubjectText().empty();
        a.mutedByTransmit = transmitter_.transmitting() && !transmitMonitor_;
        a.squelchDb = static_cast<double>(rx().squelchDb_);
        a.squelchOpen = rx().pipeline_.squelchOpen();
        a.signalDb = static_cast<double>(rx().pipeline_.signalPowerDb());
    }
    std::size_t loaded = 0;
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (!p.loaded) { continue; }
        ++loaded;
        if (ctx.plugins.size() < 32) { ctx.plugins.push_back(p.name + " " + p.version); }
    }
    cascade::core::setDiagContext(ctx);

    // The module table only has to be rebuilt when something LOADED CODE.
    // Doing it every frame would mean walking the loader's module list 60
    // times a second for a table that changes a handful of times a session.
    // This covers the plugins; the OTHER thing that maps code into this
    // process after start-up is a device open, and that has its own refresh
    // where the open completes (pollSourceAsync) - a device open changes no
    // plugin count, so this test cannot see it.
    if (loaded != diagPluginCount_) {
        diagPluginCount_ = loaded;
        cascade::core::refreshModuleTable();
    }
}

// What the diagnostics context is made of, as one hash (the bytes of the same fields refreshDiagContext reads). No allocation.
std::uint64_t Engine::diagContextInputs() {
    std::uint64_t h = 1469598103934665603ull;
    const auto bytes = [&h](const void* p, std::size_t len) {
        const auto* b = static_cast<const unsigned char*>(p);
        for (std::size_t i = 0; i < len; ++i) {
            h ^= b[i];
            h *= 1099511628211ull;
        }
    };
    const auto text = [&](const std::string& s) {
        bytes(s.data(), s.size());
        const unsigned char end = 0xFF;
        bytes(&end, 1);
    };
    bytes(&rx().modeIndex_, sizeof(rx().modeIndex_));
    text(rx().sourceKind_);
    const double rate = rx().pipeline_.activeSource().sampleRateHz();
    bytes(&rate, sizeof(rate));
    const bool open = (rx().device_ != nullptr);
    bytes(&open, sizeof(open));
    text(rx().deviceModel_);
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (!p.loaded) { continue; }
        text(p.name);
        text(p.version);
    }
    for (const auto& running : patchRadios_) { bytes(&running.first, sizeof(running.first)); }
    {
        const std::uint64_t foreign = foreignModules_.contextHash();
        bytes(&foreign, sizeof(foreign));
    }
    // The crystal correction's line in the block (ppmDiagText), from the members it is built from: no string is made here.
    bytes(&ppmCorrectionOn_, sizeof(ppmCorrectionOn_));
    bytes(&ppmRadioApplied_, sizeof(ppmRadioApplied_));
    text(ppmError_);
    for (const auto& kv : ppmValues_) {
        text(kv.first);
        bytes(&kv.second, sizeof(kv.second));
    }
    // The sound path's facts move with the volume, the mutes, the squelch and the sink's life (the level and the squelch lamp are
    // measurements: rounded to the whole decibel the block prints, and the lamp itself).
    {
        const bool alive = rx().audioOpen_.inFlight() ? false : rx().pipeline_.audio().streamAlive();
        bytes(&alive, sizeof(alive));
        const bool opening = rx().audioOpen_.inFlight();
        bytes(&opening, sizeof(opening));
        const int vol = static_cast<int>(std::lround(static_cast<double>(rx().volume_) * 100.0));
        bytes(&vol, sizeof(vol));
        bytes(&rx().userMuted_, sizeof(rx().userMuted_));
        const bool pluginMuted = !muteSubjectText().empty();
        bytes(&pluginMuted, sizeof(pluginMuted));
        const bool txMuted = transmitter_.transmitting() && !transmitMonitor_;
        bytes(&txMuted, sizeof(txMuted));
        const int sq = static_cast<int>(std::lround(static_cast<double>(rx().squelchDb_)));
        bytes(&sq, sizeof(sq));
        const bool sqOpen = rx().pipeline_.squelchOpen();
        bytes(&sqOpen, sizeof(sqOpen));
        const int sig = static_cast<int>(std::lround(static_cast<double>(rx().pipeline_.signalPowerDb())));
        bytes(&sig, sizeof(sig));
        bytes(&rx().audioRecoveries_, sizeof(rx().audioRecoveries_));
    }
    return h;
}

void Engine::pumpDiagContext() {
    // The foreign-module watch starts with the first pass (idempotent) and writes a line for each module that arrives afterwards.
    foreignModules_.start();
    foreignModules_.poll();
    const auto now = std::chrono::steady_clock::now();
    if (diagContextHave_ && now - diagContextAt_ < std::chrono::seconds(1)) { return; }
    diagContextAt_ = now;
    const std::uint64_t inputs = diagContextInputs();
    if (diagContextHave_ && inputs == diagContextHash_) { return; }
    diagContextHave_ = true;
    diagContextHash_ = inputs;
    ++diagContextRenders_;
    refreshDiagContext();
}

// THE RADIO'S SHARE OF ITS OWN RATE, for the audio minute that is closing (0.99.121, lane SB1). Field group 25B7DE on 0.99.120: a Pluto at
// 30.72 MS/s delivered 2-7% of its rate, an RX888 at 8 MS/s 37%, the DSP thread idle - the sound starved because the radio's samples were not
// coming, and the buffer was raised and "this computer fell behind" said anyway. Returns delivered / (rate x elapsed), or -1 when the minute
// cannot be judged: the receiver was not running at both ends, it was stopped or its plugins rescanned (the restart is the application's own
// pause), the rate was changed or the source switched, the minute is short or far too long (a PC that slept), or the source is not a radio
// (source::RateSupply::NotARadio: a replay, a generator, a stream another program paces). The marks are advanced every time, judged or not.
double Engine::audioMinuteSourceShare(double elapsedS) {
    const bool runningNow = rx().pipeline_.running();
    const std::uint64_t readNow = rx().pipeline_.sourceSamplesRead();
    const std::uint64_t read = readNow >= rx().audioReadAtLogStart_ ? readNow - rx().audioReadAtLogStart_ : 0;
    const unsigned events = cascade::core::minuteEventsSince(minuteEventCounts(), rx().audioEventMark_);
    const bool wasRunning = rx().audioRunningAtLogStart_;
    const bool stopped = rx().receiverStops_ != rx().audioStopsAtLogStart_;
    const bool rescanned = pluginScans_ != rx().audioRescansAtLogStart_;
    rx().audioReadAtLogStart_ = readNow;
    rx().audioRunningAtLogStart_ = runningNow;
    if (!runningNow || !wasRunning || stopped || rescanned || elapsedS < 45.0 || elapsedS > 65.0 ||
        (events & (cascade::core::kMinuteEventRate | cascade::core::kMinuteEventSwitch)) != 0u ||
        rx().pipeline_.activeSource().rateSupply() == cascade::source::RateSupply::NotARadio) {
        return -1.0;
    }
    const double sourceRate = rx().pipeline_.activeSource().sampleRateHz();
    const double rateHz = sourceRate > 0.0 ? sourceRate : rx().pipeline_.inputRateHz();
    if (!(rateHz > 0.0)) { return -1.0; }
    return static_cast<double>(read) / (rateHz * elapsedS);
}

void Engine::closeAudioMinute(std::size_t ringFramesNow, double sourceShare) {
    cascade::sink::AudioOut& out = rx().pipeline_.audio();
    const std::uint64_t underrunsNow = out.underruns();
    const std::uint64_t primingNow = out.primingCallbacks();
    // The minute's starved callbacks. The counter is monotonic; the guard is for
    // a sink that was replaced under an engine that kept its mark.
    const std::uint64_t starved =
        underrunsNow >= rx().audioUnderrunsAtLogStart_ ? underrunsNow - rx().audioUnderrunsAtLogStart_ : 0;
    if (starved > 0) {
        const double rateHz = cascade::core::Pipeline::kAudioRateHz;
        const double lowWaterMs = 1000.0 * static_cast<double>(rx().audioRingLowWaterFrames_) / rateHz;
        const double capacityMs = 1000.0 * static_cast<double>(out.ringCapacityFrames()) / rateHz;
        cascade::core::diagLogf(
            "audio: %llu starved callbacks in the last minute (%llu priming), "
            "ring low water %.0f ms of %.0f ms",
            static_cast<unsigned long long>(starved),
            static_cast<unsigned long long>(primingNow - rx().audioPrimingAtLogStart_), lowWaterMs,
            capacityMs);
    }
    // A RADIO THAT SENT TOO LITTLE: under 0.6 of its rate, or under 0.85 for a USB radio whose unit is shown (sink::sourceShareShort).
    const bool radioShort = cascade::sink::sourceShareShort(
        sourceShare, rx().pipeline_.activeSource().rateSupply() == cascade::source::RateSupply::UsbRadio ? cascade::sink::kSourceShareShortBelowUsb
                                                                                                         : cascade::sink::kSourceShareShortBelow);
    // THE DEVICE'S OWN CALLBACK for the minute (AudioOut::takeCallbackStats; taken every minute so a bad minute's figures are its own), said
    // beside the digest when something starved: how many callbacks came, the longest wait between two, the largest request and how often
    // PortAudio itself flagged an underflow. In ten of the fourteen 0.99.120 reports of group 25B7DE every thread of ours was healthy and
    // the sink still starved; these four numbers say whether the device's callbacks were late (gap far above the buffer's length), came in
    // huge requests, or were flagged by the host. Numbers only.
    {
        const cascade::sink::AudioOut::CallbackStats cb = out.takeCallbackStats();
        if (starved > 0 || radioShort) {
            char share[40];
            if (sourceShare >= 0.0) { std::snprintf(share, sizeof(share), "%ld%%", std::lround(sourceShare * 100.0)); }
            else { std::snprintf(share, sizeof(share), "not judged"); }
            cascade::core::diagLogf(
                "audio: device callbacks %llu in the minute, longest gap %.1f ms, largest request %llu frames, "
                "host flagged underflow %llu times; radio delivered %s of its samples",
                static_cast<unsigned long long>(cb.callbacks), static_cast<double>(cb.longestGapUs) / 1000.0,
                static_cast<unsigned long long>(cb.largestRequestFrames), static_cast<unsigned long long>(cb.deviceUnderflows), share);
        }
    }
    rx().audioUnderrunsAtLogStart_ = underrunsNow;
    rx().audioPrimingAtLogStart_ = primingNow;
    rx().audioRingLowWaterFrames_ = ringFramesNow;  // next minute's mark starts here

    // A MINUTE THAT RELOADED PLUGINS IS NOT JUDGED (2026-10-29 field report: a
    // user installing plugins from the store, nine rescans in 55 s, each a
    // deliberate ~300 ms stall of the thread that reloads - and 27 starved
    // callbacks read as "this computer fell behind", raising the buffer to
    // 960 ms, a second of added latency the next quarter hour then had to earn
    // back down; master 0.99.102, 8c0a4f41). The stall is application-paced
    // work, not the machine's pace, so such a minute neither raises the lead
    // nor counts toward - nor against - the quiet run: the marks above are
    // taken as always, and the judgment resumes with the next minute's own
    // figures. A machine that is genuinely behind is still caught: its
    // starvation continues into minutes that reloaded nothing. pluginScans_
    // counts every rescanPlugins(), before any work, early return included.
    const bool pluginsReloadedThisMinute = pluginScans_ != rx().audioRescansAtLogStart_;
    rx().audioRescansAtLogStart_ = pluginScans_;

    // ...AND NEITHER IS THE USER'S OWN STOP (the same field day; master
    // 0.99.102, bde914f6): each stop of a running receiver starves the sink's
    // last callback once, and three STOP presses in one minute met the raise
    // threshold by themselves. One starved callback per stop is discounted from
    // the RAISE decision only - never below zero, so starvation beyond the stops
    // counts in full. The quiet run is untouched: a stop leaves the sink
    // unprimed, which already keeps such a minute from counting as quiet, and a
    // starved callback still resets the run exactly as the step-down policy
    // argues it should.
    const std::uint64_t stopsThisMinute =
        rx().receiverStops_ >= rx().audioStopsAtLogStart_ ? rx().receiverStops_ - rx().audioStopsAtLogStart_ : 0;
    rx().audioStopsAtLogStart_ = rx().receiverStops_;
    // ...AND NEITHER IS A RE-OPENED OUTPUT (field report 25B7DE2F, 0.99.109): one more discounted callback per successful open of the sink in
    // the minute (a device switch, the watchdog's reopen, a layout fallback), added to the stops and, like them, never taking the count below
    // zero. A sink replaced under the engine can show a smaller count than the mark: that reads as no opens.
    const std::uint64_t opensNow = out.opens();
    const std::uint64_t opensThisMinute =
        opensNow >= rx().audioOpensAtLogStart_ ? opensNow - rx().audioOpensAtLogStart_ : 0;
    rx().audioOpensAtLogStart_ = opensNow;
    const std::uint64_t discounted = stopsThisMinute + opensThisMinute;
    // IN A SHORT MINUTE (radioShort, above) the starved callbacks are the radio's, so they are no reason to deepen the buffer - it raises
    // nothing, files nothing, and the Sinks panel says so. The count is still the digest's and still ends a quiet run.
    const std::uint64_t starvedBeyondStops = radioShort ? 0u : (starved > discounted ? starved - discounted : 0);

    // THE BUFFER THAT DEEPENS ITSELF (0.99.73) AND EASES BACK (0.99.83). The
    // 12CF report - 110 to 126 starved callbacks every minute at a fixed 120 ms
    // - is the case: when a minute closes with three or more, the lead steps up
    // one rung (sink::nextAudioLead, which is also where the ceiling and "a
    // fixed setting never steps" live); a quarter hour of played, starvation-free
    // minutes steps it back down one (sink::audioLeadAfterQuietMinutes, where
    // the asymmetry is argued). Either step is one relaxed store the audio
    // callback reads at its next re-prime; this is the engine's thread and the
    // callback is never involved. A raise is counted once a session as
    // `recovered.audiolead`, so the effect of the release can be measured; the
    // way back down is not a recovery and counts nothing.
    // WHETHER THE RAISE IS A FAULT REPORT (sink::audioLeadRaiseWorthAReport): the first rung alone is not, unless the radio's ring lost a hearable
    // share since the DSP minute's mark (the same floor as the `ringdrop` report). The usage count is every raise either way.
    const bool ringLoss = [&] {
        const std::uint64_t droppedNow = rx().pipeline_.ringDroppedSamples();
        const std::uint64_t readNow = rx().pipeline_.sourceSamplesRead();
        return cascade::core::ringDropWorthAReport(droppedNow >= rx().dspDroppedAtMinute_ ? droppedNow - rx().dspDroppedAtMinute_ : 0,
                                                   readNow >= rx().dspReadAtMinute_ ? readNow - rx().dspReadAtMinute_ : 0);
    }();
    const auto sayRaised = [](int toMs, std::uint64_t starvedCount, const char* who, bool ringLossNow) {
        const int shown = static_cast<int>(std::min<std::uint64_t>(starvedCount, 1000000u));
        cascade::core::diagLogf("audio: buffer raised to %d ms after %d starved callbacks in a minute%s",
                                toMs, shown, who);
        // ONE raise site for the word (tests/test_health_paths pins where each recovered event may be raised): the condition only chooses whether the
        // event also files its issue report or is counted for the usage token alone.
        const auto word = cascade::core::health::Recovered::AudioLead;
        if (cascade::sink::audioLeadRaiseWorthAReport(toMs, ringLossNow)) { cascade::core::health::noteRecovered(word); }
        else { cascade::core::health::noteRecoveredCountOnly(word); }
        return shown;
    };
    const int leadMs = cascade::sink::audioLeadMs(out.leadFrames());
    if (radioShort) {
        const long percent = std::lround(sourceShare * 100.0);
        cascade::core::diagLogf(
            "audio: buffer kept at %d ms - the radio delivered only %ld%% of its samples in the minute, so a deeper buffer cannot help "
            "(%llu starved callbacks)",
            leadMs, percent, static_cast<unsigned long long>(starved));
        // The sentence for the person, in the place the watchdog's notes go; never over one of the watchdog's (a stopped or refused output
        // matters more). It says the sound breaks up only when it did (a starved callback that no stop or re-opened output explains).
        if (rx().audioHealthNote_.empty() || rx().audioHealthNote_ == rx().audioShortfallNote_) {
            std::string buf;
            cascade::core::formatUtf8(buf,
                                      starved > discounted
                                          ? tr("The radio is sending only about %d%% of the samples it should, so the sound breaks up. A bigger sound buffer cannot fix that: choose a lower sample rate for this radio.")
                                          : tr("The radio is sending only about %d%% of the samples it should. Choose a lower sample rate for this radio."),
                                      static_cast<int>(percent));
            rx().audioHealthNote_ = buf;
            rx().audioShortfallNote_ = buf;
            rx().audioShortfallSwitches_ = rx().pipeline_.sourceSwitches();
        }
    } else if (sourceShare >= 0.0) {
        // The radio is whole again.
        dropShortfallNote();
    }
    if (pluginsReloadedThisMinute) {
        // Say why nothing steps, but only when there is something not to step
        // on: a reloading minute that starved nobody has no news.
        if (starved > 0) {
            cascade::core::diagLogf(
                "audio: buffer kept at %d ms - the starved callbacks came in a minute that "
                "reloaded plugins",
                leadMs);
        }
    } else {
        const int nextMs = cascade::sink::nextAudioLead(starvedBeyondStops, leadMs, audioBufferMs_);
        if (nextMs == leadMs && starvedBeyondStops < starved && !radioShort &&
            starved >= static_cast<std::uint64_t>(cascade::sink::kAudioLeadStarvedPerMinute)) {
            // The discount is why nothing steps; say so, or the digest above
            // reads as a raise the code forgot. NOT in a minute the radio's shortfall emptied (round 3, 0.99.121): there the count was zeroed
            // by the shortfall rule, not by stops, and the line that says so is "the radio delivered only P%" above; this one would read
            // "116 of the 116 starved callbacks came with receiver stops" for a receiver nobody stopped (a real-radio run, USB 2 B200).
            if (opensThisMinute == 0) {
                cascade::core::diagLogf(
                    "audio: buffer kept at %d ms - %llu of the %llu starved callbacks came with "
                    "receiver stops",
                    leadMs, static_cast<unsigned long long>(starved - starvedBeyondStops),
                    static_cast<unsigned long long>(starved));
            } else {
                cascade::core::diagLogf(
                    "audio: buffer kept at %d ms - %llu of the %llu starved callbacks came with "
                    "receiver stops or output opens",
                    leadMs, static_cast<unsigned long long>(starved - starvedBeyondStops),
                    static_cast<unsigned long long>(starved));
            }
        }
        if (nextMs > leadMs) {
            out.setLeadFrames(cascade::sink::audioLeadFrames(nextMs));
            rx().audioLeadNote_ = AudioLeadNote::kRaised;
            rx().audioLeadNoteMs_ = nextMs;
            rx().audioLeadNoteCount_ = sayRaised(nextMs, starvedBeyondStops, "", ringLoss);
            rx().audioLeadQuietMinutes_ = 0;   // whatever run there was ended in a raise
            // REMEMBERED FOR THE NEXT LAUNCH: a computer that fell behind this often is slow every time,
            // and starting at 120 ms again costs the same bad minutes at every start. Only the
            // receiver's own raise is kept (the patch speakers are seeded from it when they are made),
            // and only in AUTOMATIC - nextAudioLead never raises a fixed setting. Saved by the normal
            // config save, as audioBufferAutoMs; audioBufferMs itself stays 0, because a raise is the
            // session's and not a choice.
            rx().audioBufferAutoMs_ = nextMs;
        } else {
            // THE WAY BACK DOWN (0.99.83). A quiet minute is one the sink PLAYED
            // through (primed at its close - an idle sink proves nothing; stopping
            // the radio starves the last callback, which resets the run anyway) and
            // starved nobody. A quarter hour of them in a row lowers the lead one
            // rung, and the remembered depth with it - at the 120 ms floor there is
            // nothing left to remember, so the memory is 0 again. Why a lead comes
            // back down at all, against the old "a machine that fell behind once
            // will again": sink/audio_out.hpp, the policy comment.
            rx().audioLeadQuietMinutes_ =
                starved == 0 && out.primed()
                    ? std::min(rx().audioLeadQuietMinutes_ + 1,
                               cascade::sink::kAudioLeadQuietMinutesToStepDown)
                    : 0;
            const int downMs = cascade::sink::audioLeadAfterQuietMinutes(rx().audioLeadQuietMinutes_,
                                                                         leadMs, audioBufferMs_);
            if (downMs < leadMs) {
                out.setLeadFrames(cascade::sink::audioLeadFrames(downMs));
                cascade::core::diagLogf("audio: buffer lowered to %d ms after %d quiet minutes",
                                        downMs, rx().audioLeadQuietMinutes_);
                rx().audioLeadNote_ = AudioLeadNote::kLowered;
                rx().audioLeadNoteMs_ = downMs;
                rx().audioLeadNoteCount_ = rx().audioLeadQuietMinutes_;
                rx().audioLeadQuietMinutes_ = 0;   // the next rung needs a quarter hour of its own
                rx().audioBufferAutoMs_ = downMs == 120 ? 0 : downMs;
            }
        }
    }

    // EACH PATCH SPEAKER THAT IS A SOUND DEVICE has a sink of its own, a matcher of
    // its own and so a count of its own: the same rule on its minute. A speaker
    // seen for the first time only sets its baseline - what it starved before the
    // engine looked is not this minute's. Files have no buffer (leadMs() is 0).
    std::set<cascade::core::patch::NodeId> speakers;
    for (const auto& [node, dest] : patchDests_) {
        if (!dest || dest->leadMs() <= 0) { continue; }
        speakers.insert(node);
        const std::uint64_t total = dest->starvedCallbacks();
        const auto was = patchStarvedAtMinute_.find(node);
        const std::uint64_t before = was == patchStarvedAtMinute_.end() ? total : was->second;
        const std::uint64_t minute = total >= before ? total - before : 0;
        patchStarvedAtMinute_[node] = total;
        // The reloading minute sits out here too, after the mark above is
        // taken - or next minute would inherit this one's starvation.
        if (pluginsReloadedThisMinute) { continue; }
        const int speakerMs = dest->leadMs();
        const int speakerNext = cascade::sink::nextAudioLead(minute, speakerMs, audioBufferMs_);
        if (speakerNext > speakerMs) {
            dest->setLeadMs(speakerNext);
            (void)sayRaised(speakerNext, minute, " (patch speaker)", false);
            patchQuietMinutes_[node] = 0;
        } else {
            // The same way back down, on the speaker's own run. A dest cannot
            // say whether it played (no primed() crosses the AudioDest seam),
            // so its quiet minute is only "starved nobody" - a cheaper test is
            // acceptable here because nothing about a speaker is persisted and
            // a wrong step costs one bad minute on that speaker alone.
            int& quiet = patchQuietMinutes_[node];
            quiet = minute == 0
                        ? std::min(quiet + 1, cascade::sink::kAudioLeadQuietMinutesToStepDown)
                        : 0;
            const int speakerDown =
                cascade::sink::audioLeadAfterQuietMinutes(quiet, speakerMs, audioBufferMs_);
            if (speakerDown < speakerMs) {
                dest->setLeadMs(speakerDown);
                cascade::core::diagLogf(
                    "audio: buffer lowered to %d ms after %d quiet minutes (patch speaker)",
                    speakerDown, quiet);
                quiet = 0;
            }
        }
    }
    for (auto it = patchStarvedAtMinute_.begin(); it != patchStarvedAtMinute_.end();) {
        it = speakers.count(it->first) != 0 ? std::next(it) : patchStarvedAtMinute_.erase(it);
    }
    for (auto it = patchQuietMinutes_.begin(); it != patchQuietMinutes_.end();) {
        it = speakers.count(it->first) != 0 ? std::next(it) : patchQuietMinutes_.erase(it);
    }
}

cascade::core::MinuteEventCounts Engine::minuteEventCounts() {
    cascade::core::MinuteEventCounts c;
    c.rate = rx().pipeline_.rateChanges();
    c.source = rx().pipeline_.sourceSwitches();
    c.plugins = pluginScans_ + pluginLifeEvents_;
    c.audio = rx().pipeline_.audio().opens();
    return c;
}

void Engine::pollDspMinute() {
    // The bundle's copy of the counters (core::setRingCounters) and of the ring itself (core::setRingFigures): every pass, two loads and two
    // stores for the counters - drop count first - and the figures beside them.
    {
        const std::uint64_t droppedNow = rx().pipeline_.ringDroppedSamples();
        const std::uint64_t readNow = rx().pipeline_.sourceSamplesRead();
        // THE BUNDLE'S COUNTERS ARE THE FIRST RADIO'S (one set, process-wide); an added radio keeps its own in its Receiver and says so in its minute line.
        if (scopedSlot() == 0u) {
            cascade::core::setRingCounters(droppedNow, readNow);
            publishRingFigures();
        }
    }
    // EVERY ABSENT DISCARD IS SAID, whether or not the minute clock has armed (review of 70d16f00, finding 1).
    reportAbsentDiscards();
    pollDropWarnChange();   // a rate change, a source switch or a stop ends the on-screen warning at once, armed or not
    const double now = clockS();
    pollDspBaseline(now);
    if (!rx().dspMinuteArmed_) {
        // THE FIRST MINUTE STARTS WITH THE STREAM: nothing is judged before the DSP thread has read the ring (or ten seconds after the receiver
        // was started, whichever is first), and the marks are taken HERE. What follows is a full minute, judged like any other: there is no
        // grace that excuses loss.
        if (!digestClockStarted(now)) { return; }
        rx().dspMinuteArmed_ = true;
        armDropWarn();
        rx().dspMinuteBeganS_ = now;
        rx().lastDspLogSec_ = now;
        rx().dspDroppedAtMinute_ = rx().pipeline_.ringDroppedSamples();
        rx().dspReadAtMinute_ = rx().pipeline_.sourceSamplesRead();
        rx().dspCutAtMinute_ = rx().pipeline_.ringCutWrites();
        rx().dspAbsentAtMinute_ = rx().pipeline_.ringDroppedAbsent();
        rx().dspBusyAtMinute_ = rx().pipeline_.dspBusyNs();
        rx().dspCpuAtMinute_ = rx().pipeline_.dspCpuNs();
        rx().dspBlocksAtMinute_ = rx().pipeline_.dspBlocks();
        rx().genResyncsAtMinute_ = rx().pipeline_.genResyncs();
        rx().genSkippedAtMinute_ = rx().pipeline_.genSkippedNs();
        rx().pipeline_.dspPhaseTotalsNs(rx().dspPhaseAtMinute_);
        {
            unsigned long long faults = 0, ws = 0;
            if (cascade::core::processMemoryNow(&faults, &ws)) { rx().pageFaultsAtMinute_ = faults; }
        }
        (void)rx().pipeline_.takeDspGapLongest(nullptr);
        (void)rx().pipeline_.takeSrcGapLongestNs();
        rx().dspEventMark_ = minuteEventCounts();
        rx().dspRunningAtMinute_ = rx().pipeline_.running();
        // (the minute's two maxima are taken into the session's, so the bundle keeps what the set-up window held)
        rx().dspRingHighWaterSession_ = std::max(rx().dspRingHighWaterSession_, rx().pipeline_.takeRingHighWaterSamples());
        rx().dspBlockLongestNsSession_ = std::max(rx().dspBlockLongestNsSession_, rx().pipeline_.takeDspBlockLongestNs());
        return;
    }
    if (now - rx().lastDspLogSec_ >= 60.0) {
        rx().lastDspLogSec_ = now;
        closeDspMinute();
    }
}

// THE PLAIN NOTICE for a computer whose chain alone cannot keep up (0.99.118). A tr() key: the catalogues carry it, and dspTooHeavyNotice() is what
// is written to sourceError_ and what is compared with later.
static std::string dspTooHeavyNotice() {
    return tr("This computer cannot keep up with the sample rate in use, so the sound will break up. If you can, choose a lower sample rate.");
}

// THE BASELINE (2026-11-23, core/dsp_baseline.hpp, docs/DIAGNOSTICS.md "Where the time goes"): once per session, 15 s after the first drain, and again
// 15 s after the input rate changes, one line saying how much margin this machine has at this rate - the mean time a block took over the last
// 5 s against the time the block lasts, and where it went - whether or not the session ever drops. The marks are taken at 10 s, so the figures
// are the 5 s between. Nothing is written when the DSP thread did no block in the window (the receiver was stopped): the window is taken again.
void Engine::pollDspBaseline(double now) {
    if (rx().firstDrainSeenS_ < 0.0) { return; }
    constexpr double kMarkAfterS = 10.0;
    constexpr double kSayAfterS = 15.0;
    const double rate = rx().pipeline_.inputRateHz();
    if (rx().baselineStage_ == 0) {
        rx().baselineRate_ = rate;
        rx().baselineStage_ = 1;
        rx().baselineMarkAtS_ = rx().firstDrainSeenS_ + kMarkAfterS;
        rx().baselineDueS_ = rx().firstDrainSeenS_ + kSayAfterS;
    } else if (std::fabs(rate - rx().baselineRate_) > 0.5) {
        rx().baselineRate_ = rate;
        rx().baselineStage_ = 1;
        rx().baselineMarkAtS_ = now + kMarkAfterS;
        rx().baselineDueS_ = now + kSayAfterS;
        // THE NOTICE BELOW WAS ABOUT THE OLD RATE: the next baseline judges this one, and says it again if it is still too much.
        if (rx().sourceError_ == dspTooHeavyNotice()) { rx().sourceError_.clear(); }
    }
    if (rx().baselineStage_ == 1 && now >= rx().baselineMarkAtS_) {
        rx().baselineBusyMark_ = rx().pipeline_.dspBusyNs();
        rx().baselineBlocksMark_ = rx().pipeline_.dspBlocks();
        rx().pipeline_.dspPhaseTotalsNs(rx().baselinePhaseMark_);
        rx().baselineStage_ = 2;
        return;
    }
    if (rx().baselineStage_ != 2 || now < rx().baselineDueS_) { return; }
    const std::uint64_t busyNow = rx().pipeline_.dspBusyNs();
    const std::uint64_t blocksNow = rx().pipeline_.dspBlocks();
    std::uint64_t phaseNow[cascade::core::Pipeline::kDspPhases];
    rx().pipeline_.dspPhaseTotalsNs(phaseNow);
    const std::uint64_t blocks = blocksNow >= rx().baselineBlocksMark_ ? blocksNow - rx().baselineBlocksMark_ : 0;
    if (blocks == 0) {   // no block ran in the window: try again over the next five seconds
        rx().baselineMarkAtS_ = now;
        rx().baselineDueS_ = now + (kSayAfterS - kMarkAfterS);
        rx().baselineStage_ = 1;
        return;
    }
    const std::uint64_t busy = busyNow >= rx().baselineBusyMark_ ? busyNow - rx().baselineBusyMark_ : 0;
    std::uint64_t phaseNs[cascade::core::Pipeline::kDspPhases];
    const char* names[cascade::core::Pipeline::kDspPhases];
    for (unsigned i = 0; i < cascade::core::Pipeline::kDspPhases; ++i) {
        phaseNs[i] = phaseNow[i] >= rx().baselinePhaseMark_[i] ? phaseNow[i] - rx().baselinePhaseMark_[i] : 0;
        names[i] = cascade::core::Pipeline::dspPhaseName(i);
    }
    rx().baselineStage_ = 3;
    if (rx().firstBaselineCostUs_ <= 0.0 && busy > 0) { rx().firstBaselineCostUs_ = static_cast<double>(busy) / 1000.0 / static_cast<double>(blocks); }
    const std::string radioTag = receiverCount() > 1u ? " [radio " + std::to_string(scopedSlot() + 1u) + "]" : std::string();
    const std::string text = cascade::core::dspBaselineText(rate, rx().pipeline_.dspBlockSamples(), blocks, busy,
                                                           cascade::core::dspTopPhasesText(phaseNs, names, cascade::core::Pipeline::kDspPhases));
    cascade::core::diagLogf("%s%s", text.c_str(), radioTag.c_str());
    // THE BASELINE ACTED ON (core/dsp_baseline.hpp dspChainTooHeavy): the chain alone is more than a block's duration. Said in the log, and on the
    // device panel's line when nothing else is on it (a device error is the more urgent line and stays; the next rate change clears this one).
    std::uint64_t pluginNs = 0;
    for (unsigned i = 1; i < cascade::core::Pipeline::kDspPhases; ++i) {
        if (std::strcmp(names[i], "plugin-iq") == 0) { pluginNs = phaseNs[i]; }
    }
    if (cascade::core::dspChainTooHeavy(rate, rx().pipeline_.dspBlockSamples(), blocks, busy, pluginNs)) {
        cascade::core::diagLogf("dsp: this computer cannot keep up with %.3f MS/s: the chain alone costs more than a block lasts, so samples will be dropped%s", rate / 1.0e6,
                                radioTag.c_str());
        // ONLY FOR A SOURCE THAT HAS A RATE TO CHOOSE (a radio: self-paced). The built-in generator's rate is fixed and a recording's is its own, so "choose a
        // lower sample rate" would be advice with nothing to act on (the 2026-11-23 review of the removed "not keeping up" note); they are only logged.
        if (rx().sourceError_.empty() && rx().pipeline_.activeSource().selfPaced()) { rx().sourceError_ = dspTooHeavyNotice(); }
    }
}

bool Engine::digestClockStarted(double now) {
    if (rx().firstDrainSeenS_ >= 0.0) { return true; }
    const bool drained = rx().pipeline_.dspHasDrained();
    // THE DIGESTS ALWAYS ARM (review of 70d16f00, finding 1): a DSP thread that never reaches its loop used to keep both digests silent for ever.
    const bool timedOut = !drained && rx().pipeline_.running() &&
                          rx().pipeline_.msSinceStart() >= static_cast<std::uint64_t>(kDigestStartTimeoutS * 1000.0);
    if (!drained && !timedOut) { return false; }
    rx().firstDrainSeenS_ = now;
    const std::string radioTag = receiverCount() > 1u ? " [radio " + std::to_string(scopedSlot() + 1u) + "]" : std::string();
    if (drained) {
        // ONCE: how long the program had been running when the stream first reached the DSP thread (no radio, no frequency, no path).
        cascade::core::diagLogf("dsp: first drain %llu ms after the program started; digest minutes start now%s",
                                static_cast<unsigned long long>(rx().pipeline_.processMsAtFirstDrain()), radioTag.c_str());
    } else {
        cascade::core::diagLogf("dsp: the DSP thread had not read the ring %.0f s after the receiver started; digest minutes start now%s",
                                kDigestStartTimeoutS, radioTag.c_str());
    }
    // AND THE MACHINE, ONCE AT START (core/machine_state.hpp): power, throttling, timer, window and display, thread priorities.
    cascade::core::logMachineStateIfChanged(rx().pipeline_.dspThreadPriority(), rx().pipeline_.sourceThreadPriority(), true);
    return true;
}

void Engine::reportAbsentDiscards() {
    const std::uint64_t total = rx().pipeline_.ringDroppedAbsent();
    if (total <= rx().dspAbsentLogged_) { return; }
    if (rx().pipeline_.dspAbsentActive()) { return; }   // the episode is still running (at most Pipeline::kDspAbsentMaxMs): said when it ends
    const std::uint64_t count = total - rx().dspAbsentLogged_;
    rx().dspAbsentLogged_ = total;
    const std::string radioTag = receiverCount() > 1u ? " [radio " + std::to_string(scopedSlot() + 1u) + "]" : std::string();
    cascade::core::diagLogf("dsp: %llu samples discarded while the DSP thread was absent (began with: %s; excused for at most %d ms)%s",
                            static_cast<unsigned long long>(count), rx().pipeline_.dspAbsentCauseWord(), cascade::core::Pipeline::kDspAbsentMaxMs,
                            radioTag.c_str());
}

// THE RING ITSELF, FOR THE BUNDLE'S dsp-ring LINE (GitHub issue 6, the 0.99.90 report; master 0.99.101, d776bc58, where the window read these
// from the pipeline when it built a bundle - here the pipeline is the engine's, so the pass publishes them like the counters beside them):
// the ring's depth in samples and in milliseconds of the source's rate, the fullest it has been this session, and the longest the DSP thread
// spent on one block - the maxima of the minutes closed so far and of the minute still open. Sizes and times, nothing about the signal.
void Engine::publishRingFigures() {
    if (scopedSlot() != 0u) { return; }   // the bundle's figures are the first radio's
    cascade::core::RingFigures f;
    f.capacitySamples = rx().pipeline_.ringCapacity();
    const double sourceRate = rx().pipeline_.activeSource().sampleRateHz();
    const double ringRate = sourceRate > 0.0 ? sourceRate : rx().pipeline_.inputRateHz();
    f.capacityMs = ringRate > 0.0 ? 1000.0 * static_cast<double>(f.capacitySamples) / ringRate : 0.0;
    f.highWaterSamples = std::max<std::uint64_t>(rx().dspRingHighWaterSession_, rx().pipeline_.ringHighWaterSamples());
    f.dspBlockLongestNs = std::max(rx().dspBlockLongestNsSession_, rx().pipeline_.dspBlockLongestNs());
    cascade::core::setRingFigures(f);
}

void Engine::armDropWarn() {
    // THE MINUTE CLOCK HAS ARMED: what built the stream (the source's install, the first rate, a start) is behind it; nothing is skipped or remembered from before.
    rx().dropWarn_.onArm();
    rx().dropWarnChanges_ = rx().pipeline_.rateChanges() + rx().pipeline_.sourceSwitches() + rx().receiverStops_;
    rx().dropWarnChangesTaken_ = true;
}

// Takes down the shortfall sentence, and only that: a note the watchdog wrote over it stays.
void Engine::dropShortfallNote() {
    if (rx().audioShortfallNote_.empty()) { return; }
    if (rx().audioHealthNote_ == rx().audioShortfallNote_) { rx().audioHealthNote_.clear(); }
    rx().audioShortfallNote_.clear();
}

void Engine::pollDropWarnChange() {
    // The sound's "sending only N%" sentence is about one radio: another source takes it down at once.
    if (!rx().audioShortfallNote_.empty() && rx().pipeline_.sourceSwitches() != rx().audioShortfallSwitches_) { dropShortfallNote(); }
    // A RADIO THAT STOPPED BY ITSELF (a fault, a pulled cable) counts no receiver stop: its "not all arriving" warning goes with it.
    if (rx().dropWarn_.active() && rx().dropWarn_.fromLink() && !rx().pipeline_.running() && rx().dropWarn_.onChange()) {
        cascade::core::diagLogf("%s", cascade::core::dropwarn::clearedLogText(true));
    }
    const std::uint64_t changes = rx().pipeline_.rateChanges() + rx().pipeline_.sourceSwitches() + rx().receiverStops_;
    if (!rx().dropWarnChangesTaken_) {   // the first look only takes the mark: the changes that built the stream are not the person's
        rx().dropWarnChangesTaken_ = true;
        rx().dropWarnChanges_ = changes;
        return;
    }
    if (changes == rx().dropWarnChanges_) { return; }
    rx().dropWarnChanges_ = changes;
    if (rx().dropWarn_.onChange()) {
        const std::string radioTag = receiverCount() > 1u ? " [radio " + std::to_string(scopedSlot() + 1u) + "]" : std::string();
        cascade::core::diagLogf("%s%s", cascade::core::dropwarn::clearedLogText(true), radioTag.c_str());
    }
}

void Engine::judgeDropWarning(std::uint64_t dropped, std::uint64_t read, std::uint64_t busyNs, std::uint64_t lenMs, bool linkShort) {
    cascade::core::dropwarn::Minute m;
    m.linkShort = linkShort;
    m.dropped = dropped;
    m.read = read;
    m.busyNs = busyNs;
    m.lenMs = lenMs;
    const cascade::core::AdviceFacts machine = cascade::core::machineAdviceFacts();
    m.batterySaver = machine.batterySaver;
    m.clockPercent = machine.clockPercent;
    m.signalGenerator = rx().sourceKind_ == "siggen";
    const cascade::core::dropwarn::Result r = rx().dropWarn_.onMinute(m);
    if (!r.raised && !r.cleared) { return; }
    const std::string radioTag = receiverCount() > 1u ? " [radio " + std::to_string(scopedSlot() + 1u) + "]" : std::string();
    if (r.raised) { cascade::core::diagLogf("%s%s", cascade::core::dropwarn::raisedLogText(rx().dropWarn_).c_str(), radioTag.c_str()); }
    if (r.cleared) { cascade::core::diagLogf("%s%s", cascade::core::dropwarn::clearedLogText(false), radioTag.c_str()); }
}

void Engine::closeDspMinute() {
    // THE DROP COUNT FIRST. The source thread adds a read to its count before the
    // write that may drop part of it, so reading in this order never finds a drop
    // whose read is not yet counted. Both counters are monotonic and the pipeline
    // lives as long as the engine; the guards are for marks that ever got ahead.
    const std::uint64_t droppedNow = rx().pipeline_.ringDroppedSamples();
    const std::uint64_t readNow = rx().pipeline_.sourceSamplesRead();
    const std::uint64_t cutNow = rx().pipeline_.ringCutWrites();
    const std::uint64_t dropped = droppedNow >= rx().dspDroppedAtMinute_ ? droppedNow - rx().dspDroppedAtMinute_ : 0;
    const std::uint64_t read = readNow >= rx().dspReadAtMinute_ ? readNow - rx().dspReadAtMinute_ : 0;
    const std::uint64_t cut = cutNow >= rx().dspCutAtMinute_ ? cutNow - rx().dspCutAtMinute_ : 0;
    rx().dspDroppedAtMinute_ = droppedNow;
    rx().dspReadAtMinute_ = readNow;
    rx().dspCutAtMinute_ = cutNow;
    // THE MINUTE'S TWO MARKS, taken whether or not anything was lost, so a bad
    // minute's figures are its own and not the session's. The session keeps its
    // own maxima for the bundle's dsp-ring line.
    const std::size_t highWater = rx().pipeline_.takeRingHighWaterSamples();
    const std::uint64_t blockNs = rx().pipeline_.takeDspBlockLongestNs();
    rx().dspRingHighWaterSession_ = std::max(rx().dspRingHighWaterSession_, highWater);
    rx().dspBlockLongestNsSession_ = std::max(rx().dspBlockLongestNsSession_, blockNs);
    publishRingFigures();
    // THE SAMPLES DISCARDED WHILE THE DSP THREAD WAS ABSENT (a live rate change joins and respawns it; a thread start has a delay; a ring-resizing
    // source switch) - at most Pipeline::kDspAbsentMaxMs of each absence - are counted apart (Pipeline::ringDroppedAbsent) and are not in `dropped`:
    // the application's own pause is not a consumer that fell behind. They are SAID, in the log the moment each episode ends
    // (reportAbsentDiscards), in the minute's own line below, and in the radio journal's window.
    const std::uint64_t absentNow = rx().pipeline_.ringDroppedAbsent();
    const std::uint64_t absent = absentNow >= rx().dspAbsentAtMinute_ ? absentNow - rx().dspAbsentAtMinute_ : 0;
    rx().dspAbsentAtMinute_ = absentNow;
    // THE JOURNAL'S STREAM EVENT for this radio's minute (radio reports): the figures just taken, before the quiet-unless-lost return below.
    // Its window shares the figures' origin: the minute began where the marks were taken (arming, or the previous close).
    const double nowS = clockS();
    const double beganS = rx().dspMinuteBeganS_;
    journalStreamMinute(read, dropped, absent, highWater, beganS, readNow);
    rx().dspMinuteBeganS_ = nowS;
    // THE MINUTE'S APPLICATION EVENTS ARE NAMED, NEVER AN EXCUSE (review of 70d16f00, finding 3; core/minute_events.hpp): events= is context for
    // whoever reads the line. A minute that dropped a hearable share is filed whether or not it held a rate change, a source switch, a plugin wake
    // or an output open - the deliberate pause itself is already out of `dropped` (the absent count), and nothing else is deliberate.
    const unsigned events = cascade::core::minuteEventsSince(minuteEventCounts(), rx().dspEventMark_);
    const bool lossMinute = dropped > 0 && cascade::core::ringDropWorthAReport(dropped, read);
    // THE DSP THREAD'S OWN ACCOUNTING FOR THE MINUTE (2026-11-23, docs/DIAGNOSTICS.md "The DSP minute"): the sum of its blocks' wall time, its
    // own processor time, how many blocks, the longest gap between two ring reads and the phase it was in; the source thread's longest gap
    // between writes and (for the free-running generator) the "resync after a long stall" events. All taken every minute, whether or not
    // anything was lost, so a bad minute's figures are its own. Busy near the minute's length with CPU far below it is a thread that was
    // descheduled or waited on a lock; busy and CPU both near the minute's length is a chain too heavy for the machine; busy far below it beside
    // drops is a thread that was absent or asleep between blocks.
    const std::uint64_t busyNow = rx().pipeline_.dspBusyNs();
    const std::uint64_t cpuNow = rx().pipeline_.dspCpuNs();
    const std::uint64_t blocksNow = rx().pipeline_.dspBlocks();
    const std::uint64_t resyncsNow = rx().pipeline_.genResyncs();
    const std::uint64_t skippedNow = rx().pipeline_.genSkippedNs();
    const std::uint64_t busyNs = busyNow >= rx().dspBusyAtMinute_ ? busyNow - rx().dspBusyAtMinute_ : 0;
    const std::uint64_t cpuNs = cpuNow >= rx().dspCpuAtMinute_ ? cpuNow - rx().dspCpuAtMinute_ : 0;
    const std::uint64_t blocks = blocksNow >= rx().dspBlocksAtMinute_ ? blocksNow - rx().dspBlocksAtMinute_ : 0;
    const std::uint64_t resyncs = resyncsNow >= rx().genResyncsAtMinute_ ? resyncsNow - rx().genResyncsAtMinute_ : 0;
    const std::uint64_t skippedNs = skippedNow >= rx().genSkippedAtMinute_ ? skippedNow - rx().genSkippedAtMinute_ : 0;
    rx().dspBusyAtMinute_ = busyNow;
    rx().dspCpuAtMinute_ = cpuNow;
    rx().dspBlocksAtMinute_ = blocksNow;
    rx().genResyncsAtMinute_ = resyncsNow;
    rx().genSkippedAtMinute_ = skippedNow;
    const char* gapPhase = "ring";
    const std::uint64_t gapNs = rx().pipeline_.takeDspGapLongest(&gapPhase);
    const std::uint64_t srcGapNs = rx().pipeline_.takeSrcGapLongestNs();
    // WHERE THE MINUTE'S TIME WENT, per phase (the totals are cumulative: a difference).
    constexpr unsigned kPhases = cascade::core::Pipeline::kDspPhases;
    std::uint64_t phaseNow[kPhases];
    std::uint64_t phaseNs[kPhases];
    const char* phaseNames[kPhases];
    rx().pipeline_.dspPhaseTotalsNs(phaseNow);
    for (unsigned i = 0; i < kPhases; ++i) {
        phaseNs[i] = phaseNow[i] >= rx().dspPhaseAtMinute_[i] ? phaseNow[i] - rx().dspPhaseAtMinute_[i] : 0;
        rx().dspPhaseAtMinute_[i] = phaseNow[i];
        phaseNames[i] = cascade::core::Pipeline::dspPhaseName(i);
    }
    // THE I/Q DECODERS' TIME (0.99.118): which plugins the DSP thread spent the minute's `plugin-iq` phase in, by id and milliseconds, the three
    // largest. Taken every minute, whether or not anything was lost, so a bad minute's figures are its own (the runner's totals start again here).
    const std::string pluginCostText = runner().takeIqCostText(3);
    // THE PROCESS'S PAGE FAULTS THIS MINUTE (a difference) for the loss minute's memory line below; the mark moves every minute.
    unsigned long long faultsMinute = 0, workingSetMb = 0;
    bool memoryKnown = false;
    {
        unsigned long long faultsNow = 0;
        if (cascade::core::processMemoryNow(&faultsNow, &workingSetMb)) {
            memoryKnown = true;
            faultsMinute = faultsNow >= rx().pageFaultsAtMinute_ ? faultsNow - rx().pageFaultsAtMinute_ : 0ull;
            rx().pageFaultsAtMinute_ = faultsNow;
        }
    }
    // QUIET UNLESS SOMETHING WAS LOST, like the audio digest beside it - and now also when the audio minute beside it starved a raise's worth
    // of callbacks (that digest closes after this one, so its numbers are read as they stand): the lines below are what an audiolead report
    // needs to carry. The text of every line fits the log's line with its 18-character stamp and level in front (DiagLog::kLineBytes: a cut
    // line is masked whole by the scrub); tests/test_ringdrop_measure.cpp section 6 holds each at its widest.
    cascade::sink::AudioOut& audioOut = rx().pipeline_.audio();
    const std::uint64_t underrunsNow = audioOut.underruns();
    const std::uint64_t audioStarved = underrunsNow >= rx().audioUnderrunsAtLogStart_ ? underrunsNow - rx().audioUnderrunsAtLogStart_ : 0;
    // THE ON-SCREEN WARNING IS JUDGED HERE, before the quiet-unless-lost return below: a clean minute counts towards clearing it (core/drop_warning.hpp). It takes the minute's own figures;
    // nothing about it is filed or sent (the ringdrop report below is unchanged: 0.99.114, design NL-11 option A).
    // THE RADIO'S LINK (0.99.122, lane SF2): samples that never arrived are no ring drop, and were never said on screen. A USB radio whose unit is
    // shown, running at both ends of a whole minute, has its shortfall added to the warning's figures (and to nothing that is logged or filed
    // as a drop). A stop, a rate change or a switch in the minute is the warning's own onChange, which skips it.
    const std::uint64_t lenMs = nowS > beganS ? static_cast<std::uint64_t>((nowS - beganS) * 1000.0) : 0u;
    const bool runningNow = rx().pipeline_.running();
    const bool ranThroughout = runningNow && rx().dspRunningAtMinute_;
    rx().dspRunningAtMinute_ = runningNow;
    std::uint64_t lost = 0;
    if (ranThroughout && rx().pipeline_.activeSource().rateSupply() == cascade::source::RateSupply::UsbRadio) {
        lost = cascade::core::dropwarn::linkLoss(read, rx().pipeline_.activeSource().sampleRateHz(), lenMs, cascade::sink::kSourceShareShortBelowUsb);
    }
    judgeDropWarning(dropped + lost, read + lost, busyNs, lenMs, lost > 0);
    if (dropped == 0 && absent == 0 && audioStarved < static_cast<std::uint64_t>(cascade::sink::kAudioLeadStarvedPerMinute)) { return; }
    char eventWords[48] = {};
    cascade::core::minuteEventsText(events, eventWords, sizeof(eventWords));
    const std::string share = cascade::core::droppedShareText(dropped, read);
    // WHICH RADIO, once there are several (the design: every receiver reports its own ring drops); the line of a lone radio is as it always was.
    const std::string radioTag = receiverCount() > 1u ? " [radio " + std::to_string(scopedSlot() + 1u) + "]" : std::string();
    const auto cap = [](std::uint64_t v) { return static_cast<unsigned long long>(std::min<std::uint64_t>(v, 9999999999ULL)); };
    if (dropped > 0) {
        cascade::core::diagLogf("dsp: %llu samples dropped between the source and the DSP in the last minute (%s)%s",
                                static_cast<unsigned long long>(dropped),
                                share.empty() ? "share unknown" : share.c_str(), radioTag.c_str());
    }
    // THE MINUTE'S THREE LINES, in a fixed key=value form (the words are the keys docs/DIAGNOSTICS.md names). len_ms is the minute's real
    // length, so busy_ms and cpu_ms can be read against it.
    const std::size_t capacity = rx().pipeline_.ringCapacity();
    const std::size_t pct = capacity == 0 ? 0 : std::min<std::size_t>(100, highWater * 100 / capacity);
    char dropPct[16] = "unknown";
    if (read > 0) { std::snprintf(dropPct, sizeof(dropPct), "%.2f", 100.0 * static_cast<double>(std::min(dropped, read)) / static_cast<double>(read)); }
    char cpuText[16] = "unknown";
    if (rx().pipeline_.dspCpuKnown()) { std::snprintf(cpuText, sizeof(cpuText), "%llu", cap(cpuNs / 1000000u)); }
    cascade::core::diagLogf("dsp minute: dropped=%llu pct=%s len_ms=%llu ring_high_pct=%llu events=%s%s", cap(dropped), dropPct, cap(lenMs),
                            static_cast<unsigned long long>(pct), eventWords, radioTag.c_str());
    cascade::core::diagLogf("dsp minute: busy_ms=%llu cpu_ms=%s blocks=%llu longest_gap_ms=%llu gap_phase=%s%s", cap(busyNs / 1000000u), cpuText,
                            cap(blocks), cap(gapNs / 1000000u), gapPhase, radioTag.c_str());
    cascade::core::diagLogf("dsp minute: src_longest_gap_ms=%llu gen_resyncs=%llu gen_skipped_ms=%llu absent_discards=%llu%s", cap(srcGapNs / 1000000u),
                            cap(resyncs), cap(skippedNs / 1000000u), cap(absent), radioTag.c_str());
    // AND WHERE THE BUSY TIME WENT: the phases over 1% of it, in milliseconds, the largest first (the minute's other lines say how long it was).
    {
        const std::string phases = cascade::core::dspPhaseMsText(phaseNs, phaseNames, kPhases,
                                                                 cascade::core::kDspLineTextBudget - 21u - cascade::core::kDspRadioTagBudget);
        cascade::core::diagLogf("dsp minute: phase_ms=%s%s", phases.empty() ? "none" : phases.c_str(), radioTag.c_str());
        // AND WHICH PLUGINS (plugin ids and milliseconds only): whether one heavy decoder or many light ones made `plugin-iq` the big phase. Cut at a comma
        // so the line fits the log's width like the one above.
        if (!pluginCostText.empty()) {
            std::string text = pluginCostText;
            const std::size_t room = cascade::core::kDspLineTextBudget - 23u - cascade::core::kDspRadioTagBudget;
            if (text.size() > room) {
                const std::size_t comma = text.rfind(',', room);
                text.resize(comma == std::string::npos ? room : comma);
            }
            cascade::core::diagLogf("dsp minute: plugin_ms=%s%s", text.c_str(), radioTag.c_str());
        }
    }
    // THE PROCESS'S MEMORY in the minute: page faults (a machine that is paging shows thousands), its working set in MB and the system's load.
    {
        char faultsText[24] = "unknown", wsText[24] = "unknown", loadText[16] = "unknown";
        if (memoryKnown) {
            std::snprintf(faultsText, sizeof(faultsText), "%llu", cap(faultsMinute));
            std::snprintf(wsText, sizeof(wsText), "%llu", cap(workingSetMb));
        }
        if (const int load = cascade::core::systemMemoryLoadPercent(); load >= 0) { std::snprintf(loadText, sizeof(loadText), "%d", load); }
        cascade::core::diagLogf("dsp minute: page_faults=%s working_set_mb=%s mem_load=%s%s", faultsText, wsText, loadText, radioTag.c_str());
    }
    // A MACHINE THAT DEGRADES DURING A SESSION: the first loss minute whose cost per block is more than double the first baseline's says the
    // baseline again, from the minute's own figures (once per session).
    if (!rx().baselineRelogged_ && rx().firstBaselineCostUs_ > 0.0 && blocks > 0 && busyNs > 0 &&
        static_cast<double>(busyNs) / 1000.0 / static_cast<double>(blocks) > 2.0 * rx().firstBaselineCostUs_) {
        rx().baselineRelogged_ = true;
        const char* topNames[kPhases];
        for (unsigned i = 0; i < kPhases; ++i) { topNames[i] = cascade::core::Pipeline::dspPhaseName(i); }
        const std::string text = cascade::core::dspBaselineText(rx().pipeline_.inputRateHz(), rx().pipeline_.dspBlockSamples(), blocks, busyNs,
                                                               cascade::core::dspTopPhasesText(phaseNs, topNames, kPhases),
                                                               cascade::core::kDspBaselineAgainLabel);
        cascade::core::diagLogf("%s%s", text.c_str(), radioTag.c_str());
    }
    // THE MACHINE, AGAIN WHEN IT CHANGED since the last time it was said (power source, throttling, window, display, priorities).
    cascade::core::logMachineStateIfChanged(rx().pipeline_.dspThreadPriority(), rx().pipeline_.sourceThreadPriority(), false);   // (the clock and memory line follows only when a value in it changed since it was said)
    if (dropped == 0) { return; }   // (only the application's own pause cost samples, or the audio minute beside this one is bad: said, never filed)
    // AND WHAT THE LOSS LOOKED LIKE (GitHub issue 6, the 0.99.90 report): in how
    // many writes, how full the ring got, and the longest one block took on the
    // DSP thread. A long block is a stall on the DSP side; a short one beside
    // drops is a run of samples arriving late from the source and all at once.
    // The high water is 100% in any minute that lost something - its value is in
    // the bundle, for the minutes that did not. 112 characters at the widest.
    cascade::core::diagLogf("dsp: ring high water %llu%% of %llu samples, %llu writes cut, longest DSP block %llu ms%s",
                            static_cast<unsigned long long>(pct),
                            static_cast<unsigned long long>(capacity),
                            static_cast<unsigned long long>(cut),
                            static_cast<unsigned long long>(blockNs / 1000000u), radioTag.c_str());
    // THE FEED ROW, behind the severity floor (core/diag_report.hpp,
    // ringDropWorthAReport): a minute that lost a hearable share files the
    // `ringdrop` issue report, once a session; a start-of-stream blip does
    // not. The ledger still counts every drop (RecoveryWatch) - a count is
    // not a row. (Master 0.99.102, bde914f6: AppWindow::closeDspMinute there; the
    // pass thread here, a healthy thread, so the report may lock.)
    // FILED LAST (2026-11-23, the ringdrop diagnosis): the report keeps the log's tail as it is at the moment it is written, and
    // it used to be written BEFORE the lines above, so 259 of 262 field reports lacked the very lines that describe their own
    // minute (high water, cut writes, longest block). Everything this minute has to say is logged first.
    // NOTHING ELSE DECIDES IT: no event, no run of minutes, no start-up grace (review of 70d16f00).
    if (lossMinute) {
        cascade::core::issue::fileIssueReportOffThread(cascade::core::health::Recovered::RingDrop);   // (the write is a worker's: freeze FA0B39E3)
    }
}

void Engine::setAudioBufferMs(int ms) {
    if (!cascade::sink::validAudioBufferSetting(ms)) { ms = 0; }
    const bool changed = ms != audioBufferMs_;
    audioBufferMs_ = ms;
    cascade::sink::AudioOut& out = rx().pipeline_.audio();
    // A fixed value is the lead from now on (and applying it again is harmless:
    // a restore from the saved file does it before the first prime). AUTOMATIC
    // starts again from the default - but only when it is a CHANGE to automatic: a
    // restore that names automatic for an engine that is already automatic must not
    // undo what the session has had to do.
    int toMs = 0;
    if (ms != 0) {
        toMs = ms;
    } else if (changed) {
        toMs = cascade::sink::audioLeadMs(cascade::sink::AudioOut::kPrimeFrames);
        // CHOOSING AUTOMATIC (from a fixed value) IS A FRESH START, and forgets the depth it had
        // remembered across launches: the person asking for it is asking not to be held at what an
        // earlier session had to do. Picking a fixed value does NOT forget it (it is kept, and
        // ignored while the fixed value is in force).
        rx().audioBufferAutoMs_ = 0;
    }
    if (toMs != 0) {
        out.setLeadFrames(cascade::sink::audioLeadFrames(toMs));
        rx().audioLeadNote_ = AudioLeadNote::kNone;   // the notice was about automatic mode's last step
        rx().audioLeadNoteMs_ = 0;
        rx().audioLeadNoteCount_ = 0;
        rx().audioLeadQuietMinutes_ = 0;              // a chosen lead starts a quiet run of its own
        patchQuietMinutes_.clear();
        for (const auto& entry : patchDests_) {
            if (entry.second && entry.second->leadMs() > 0) { entry.second->setLeadMs(toMs); }
        }
    }
}

int Engine::audioLeadNowMs() {
    return cascade::sink::audioLeadMs(rx().pipeline_.audio().leadFrames());
}

std::string Engine::audioLeadNoteFact() const {
    const char* kind = nullptr;
    switch (rx().audioLeadNote_) {
        case AudioLeadNote::kNone: return std::string();
        case AudioLeadNote::kRaised: kind = "raised"; break;
        case AudioLeadNote::kRestored: kind = "restored"; break;
        case AudioLeadNote::kLowered: kind = "lowered"; break;
    }
    return std::string(kind) + " " + std::to_string(rx().audioLeadNoteMs_) + " " + std::to_string(rx().audioLeadNoteCount_);
}

void Engine::pollAudioHealth() {
    cascade::sink::AudioOut& out = rx().pipeline_.audio();
    // Never opened means there is no device on this machine (or audio is
    // configured off). That is a steady state, not a fault, and retrying it
    // once a second forever would be noise.
    if (!out.everOpened()) { return; }

    // Ring low-water sampling happens EVERY frame — not gated behind the 1 Hz
    // probe below. At 48 kHz a ring can dip toward empty and refill well
    // inside a second, and a mark that was only ever read once a second would
    // miss most of what it exists to catch.
    const std::size_t ringFrames = out.ringFrames();
    if (ringFrames < rx().audioRingLowWaterFrames_) { rx().audioRingLowWaterFrames_ = ringFrames; }

    const double now = clockS();

    // Once-a-minute starvation digest. Silent unless something actually
    // starved in the window just closed — same "quiet unless it has news"
    // posture as the recorder's own status lines, and the only way a number
    // nobody watches (this goes to the log, not the screen) stays worth
    // reading when it does fire.
    // THE FIRST MINUTE STARTS WITH THE STREAM (2026-11-23, see pollDspMinute): no minute closes before the DSP thread has read the ring (or ten
    // seconds after the receiver was started), and the marks are taken then; the first judged minute is a full minute, judged like any other.
    if (!rx().audioMinuteArmed_) {
        if (digestClockStarted(now)) {
            rx().audioMinuteArmed_ = true;
            rx().lastAudioLogSec_ = now;
            rx().audioUnderrunsAtLogStart_ = out.underruns();
            rx().audioPrimingAtLogStart_ = out.primingCallbacks();
            rx().audioRingLowWaterFrames_ = ringFrames;
            rx().audioRescansAtLogStart_ = pluginScans_;
            rx().audioStopsAtLogStart_ = rx().receiverStops_;
            rx().audioOpensAtLogStart_ = out.opens();
            rx().audioReadAtLogStart_ = rx().pipeline_.sourceSamplesRead();
            rx().audioRunningAtLogStart_ = rx().pipeline_.running();
            rx().audioEventMark_ = minuteEventCounts();
        }
    } else if (now - rx().lastAudioLogSec_ >= 60.0) {
        const double share = audioMinuteSourceShare(now - rx().lastAudioLogSec_);
        rx().lastAudioLogSec_ = now;
        closeAudioMinute(ringFrames, share);
    }

    // 1 Hz. Fast enough that a dropout is a hiccup rather than an outage,
    // slow enough that a genuinely absent device is not hammered with open
    // attempts. ImGui's clock is the frame clock, which is what "once per
    // second of running UI" should mean here.
    if (now - rx().lastAudioProbeSec_ < rx().audioProbeBackoff_.intervalS) { return; }
    rx().lastAudioProbeSec_ = now;

    // AN OPEN IN FLIGHT ALREADY OWNS THE SINK. Asking a sink that a worker is
    // inside open() on whether its stream is alive is a race, and acting on
    // the answer would start a SECOND concurrent device open — which is the
    // shape of fault this whole path was written to end, not to create. The
    // frame after the open completes asks the question again.
    if (rx().audioOpen_.inFlight()) { return; }

    if (out.streamAlive()) {
        rx().audioProbeBackoff_.onAlive();   // alive: the next death is noticed within a second again
        return;
    }
    // BACK OFF BETWEEN ATTEMPTS (2026-11-23, the ringdrop diagnosis, item 7): a device that keeps refusing was asked once a second for ever; each
    // failed attempt doubles the wait, to a ceiling of FIVE seconds (core/audio_probe_backoff.hpp; it was 30 s, which left a returned device silent for
    // up to 30 s). A re-open that SUCCEEDS puts it back to one second at once, in applyAudioOpenResult.
    rx().audioProbeBackoff_.onProbeDead();

    // The stream is dead. Re-enumerate before choosing a target: the device
    // list is how recoveryDeviceIndex() resolves the remembered NAME to a
    // current index, and the reason it is done by name is that this list can
    // renumber between the open and now.
    devices_ = out.listOutputDevices();
    const int target = cascade::sink::recoveryDeviceIndex(
        out.openedDeviceRequested(), out.openedDeviceName(), devices_);

    // OFF THIS THREAD. A dead stream is usually a device that has gone away,
    // and a device that has gone away is exactly the one whose open blocks —
    // so this is the LAST place in the application that may call a blocking
    // open on the frame loop, and it used to do it once a second for as long
    // as the condition lasted. requestAudioOpen answers false when the device
    // has not replied inside the bound; the result lands in pollAudioOpen when
    // it does, and this tick goes back to rendering.
    // (The watchdog's re-open does not WAIT for the answer at all, so the pass is never held for the 1.5 s bound: item 7.)
    (void)requestAudioOpen(target, true, /*wait=*/false);
}

// Which Windows interface listed an output, as the settings file says it (AudioDevice::windowsInterface).
static const char* audioInterfaceName(int windowsInterface) { return windowsInterface == 1 ? "mme" : windowsInterface == 2 ? "wasapi" : ""; }

bool Engine::requestAudioOpen(int deviceIndex, bool recovery, bool wait) {
    const int tag = recovery ? kAudioOpenByWatchdog : kAudioOpenByUser;
    const cascade::gui::AudioOpen::Outcome outcome = wait ? rx().audioOpen_.request(deviceIndex, tag) : rx().audioOpen_.requestNoWait(deviceIndex, tag);
    if (outcome != cascade::gui::AudioOpen::Outcome::Finished) {
        // Still inside the driver. Said in the panel rather than left to look
        // like nothing happened — "I picked the device and nothing changed" is
        // how a silent wait reads, and it is the reading that sends the next
        // report to the wrong end of the chain.
        // NOT for the watchdog's own no-wait re-open: it is retried every few seconds while a device is gone, and the row used to alternate between
        // this line and "could not be reopened" on every attempt (review of the ringdrop branch, section 5). The watchdog's note stays as its last
        // outcome set it.
        if (wait || !recovery) { rx().audioHealthNote_ = tr(kAudioBusyNote); }
        return false;
    }
    applyAudioOpenResult();
    return rx().audioOpen_.result().ok;
}

void Engine::pollAudioOpen() {
    if (!rx().audioOpen_.poll()) { return; }
    applyAudioOpenResult();
}

void Engine::pollMicOpen() {
    if (!micOpen_.poll()) { return; }
    // The "still opening" line goes; a refusal says so in its place.
    if (transmitError_ == kAudioBusyNote) { transmitError_.clear(); }
    if (!micOpen_.result().ok) { transmitError_ = cascade::core::kNoMicrophone; }
}

void Engine::applyAudioOpenResult() {
    const cascade::gui::AudioOpen::Result r = rx().audioOpen_.result();
    // THE DSP THREAD'S MIRROR, published here rather than by the worker: it
    // lives under Pipeline's audioMutex_ and belongs to the Pipeline, which an
    // abandoned worker may outlive. See Pipeline::audioOpener().
    rx().pipeline_.publishAudioChannels(r.ok);
    if (r.tag == kAudioOpenByAdd || r.tag == kAudioOpenByAddFallback) {
        applyAddedRadioOpen(r);
        return;
    }

    // Re-enumerate now that the sink is this thread's again: the list is how
    // the row below is resolved, and the reason a stream died is usually that
    // a device went away — so it can be SHORTER than the one deviceIndex_ was
    // chosen against.
    devices_ = rx().pipeline_.audio().listOutputDevices();

    // A PICK THE DEVICE REFUSED WHILE THE OLD OUTPUT PLAYED ON (0.99.119): nothing stopped, so nothing is restarted and no `audio` report follows.
    cascade::sink::AudioOut& sink = rx().pipeline_.audio();
    const bool keptOld = !r.ok && r.tag != kAudioOpenByWatchdog && sink.lastOpenRefused() && sink.running() && sink.streamAlive();

    if (!r.ok && !keptOld) {
        // Say so rather than failing silently — silent failure is the exact
        // bug this whole path exists to end. The next tick tries again.
        rx().audioHealthNote_ = tr(kAudioStoppedNote);
        // The Sinks combo subscripts deviceIndex_ guarded only by "not empty",
        // so leaving a stale row against a shorter list is an out-of-bounds
        // read on the very next frame.
        deviceIndex_ = cascade::sink::clampDeviceRow(deviceIndex_, devices_);
        return;
    }
    // THE RE-OPEN WORKED: the retry schedule starts over, so the next death is noticed within a second and not after a leftover long wait (it was
    // reset only inside the gated probe, which runs once per interval: after a long outage the next death waited up to 30 s).
    rx().audioProbeBackoff_.onAlive();

    // Keep the Sinks combo honest about what is actually open. Without this
    // the panel would name the old device while audio came out of another.
    // After a refused pick that is the output that was already playing.
    const int shownDevice = keptOld ? sink.openedDeviceRequested() : r.deviceIndex;
    const bool rowIsThisRadios = scopedSlot() == 0;   // the Sinks list picks radio 1's output: an added radio's re-open does not move its row
    for (int i = 0; rowIsThisRadios && i < static_cast<int>(devices_.size()); ++i) {
        if (devices_[static_cast<std::size_t>(i)].index == shownDevice) {
            deviceIndex_ = i;
            break;
        }
    }
    if (rowIsThisRadios && shownDevice < 0) {
        for (int i = 0; i < static_cast<int>(devices_.size()); ++i) {
            if (devices_[static_cast<std::size_t>(i)].isDefault) { deviceIndex_ = i; }
        }
    }
    // Neither loop above is guaranteed to assign: a target that opened but is
    // not in the list we just enumerated (it renumbered again between the two
    // calls) leaves the old row standing against the new list. Same
    // out-of-bounds, so the same clamp closes it here too.
    deviceIndex_ = cascade::sink::clampDeviceRow(deviceIndex_, devices_);

    if (keptOld) {
        cascade::core::diagLogf("%s", cascade::sink::audioRefusedPickLine(sink.lastRefusedApi(), sink.lastOpenErrorCode()).c_str());
        (void)sink.takeRefusedOpens();   // these were the pick's: a later watchdog line counts its own
        rx().audioHealthNote_ = tr(kAudioRefusedPickNote);
        return;
    }
    if (r.tag != kAudioOpenByWatchdog) {
        // The user picked this device themselves and can see the result. Only
        // the "still opening" or "would not start" line of a pick is taken down:
        // a recovery note from earlier in the session is the watchdog's, and
        // stays, because "audio stopped and came back on its own" is the thing
        // a user would otherwise report as a fault in their radio.
        if (rx().audioHealthNote_ == tr(kAudioBusyNote) || rx().audioHealthNote_ == tr(kAudioRefusedPickNote)) {
            rx().audioHealthNote_.clear();
        }
        return;
    }
    ++rx().audioRecoveries_;
    // WHICH KIND OF STOP IT WAS, in the log the `audio` report carries (0.99.118, fix week, cause 10): the report is a fixed sentence and the 64 field reports could
    // not be told apart - a device that was renumbered, a rate the device refused, no memory. The host API as a word of a closed list, how many opens were
    // refused before this one worked, and PortAudio's error number of the last refusal. Numbers and fixed words only; never a device name.
    {
        cascade::sink::AudioOut& out = rx().pipeline_.audio();
        cascade::core::diagLogf("%s", cascade::sink::audioRecoveryLine(out.openedHostApi(), out.takeRefusedOpens(), out.lastOpenErrorCode()).c_str());
    }
    // THE OUTPUT STOPPED AND CAME BACK ON ITS OWN: counted once a session (the watchdog checks once a second, so a device that flaps would
    // otherwise count every flap; audioRecoveries_ above is the number the Sinks panel shows).
    cascade::core::health::noteRecovered(cascade::core::health::Recovered::Audio);
    std::string buf;
    // Two whole sentences rather than an "s" glued on: a translation's plural
    // is not a suffix.
    cascade::core::formatUtf8(buf,
                  rx().audioRecoveries_ == 1
                      ? tr("output device stopped and was restarted (%d time)")
                      : tr("output device stopped and was restarted (%d times)"),
                  rx().audioRecoveries_);
    rx().audioHealthNote_ = buf;
}

void Engine::openAddedRadioAudio(int deviceIndex, int tag) {
    (void)rx().audioOpen_.requestNoWait(deviceIndex, tag);
    rx().audioHealthNote_ = tr(kAudioBusyNote);
}

// It follows radio 1's choice, so the Sinks row is not touched; and when that choice refuses it the radio plays on the system default, which is what it
// did when its pipeline opened the default where it was built.
void Engine::applyAddedRadioOpen(const cascade::gui::AudioOpen::Result& r) {
    if (r.ok) {
        rx().audioHealthNote_ = r.tag == kAudioOpenByAddFallback ? std::string(tr(kAudioRefusedPickNote)) : std::string();
        return;
    }
    cascade::sink::AudioOut& sink = rx().pipeline_.audio();
    if (r.deviceIndex >= 0) {
        cascade::core::diagLogf("audio: the chosen output was refused for an added radio (host API %s, error %d); opening the system default",
                                cascade::core::health::audioApiWord(sink.lastRefusedApi()), sink.lastOpenErrorCode());
        (void)sink.takeRefusedOpens();
        openAddedRadioAudio(-1, kAudioOpenByAddFallback);
        return;
    }
    // No sound for this radio. A machine on which radio 1 never had an output says nothing new about it.
    rx().audioHealthNote_ = receivers_[0]->pipeline_.audio().everOpened() ? std::string(tr(kAudioStoppedNote)) : std::string();
}

bool Engine::soapyScanGated() const {
    // THREE WAYS A RADIO IS OPEN, and the third is the one worth explaining.
    // device_ is the device installed in the pipeline; deviceOpenPending_ is
    // one being made on its worker right now, Device::make already inside the
    // driver stack. anyDeviceOpen() is the process-wide count, which by design
    // never comes down for a device the dead-device policy abandoned: the
    // module still owns that radio, and in the wedged case one of our own
    // threads is still executing inside it, and in the faulted case the
    // driver's own reader thread may be. A probe that resets that dongle from
    // outside faults a thread the guard cannot reach. So an abandoned radio
    // keeps the scan gated for the rest of the session, which is the same
    // bargain the user is given in words: restart FoxSDR to use it again. The
    // rows already scanned stay usable, and the automatic reopen
    // (pollSoapyRecovery) needs no scan at all - it has the args.
    //
    // A NATIVE RADIO DOES NOT GATE THE SOAPY SCAN, and this is the one line
    // of the rule that changed in 0.91.0. The gate exists because the vendor
    // probe opens and resets every dongle on the bus - including one this
    // process is streaming from - and that is as true of a dongle we are
    // holding natively as of one held through a module. So soapyView_ is NOT
    // what is asked here: device_ is, whatever kind it is. The three
    // conditions are unchanged in meaning; only the type of the first has
    // widened.
    //
    // AND THE PATCH PAGE'S RADIOS (2026-09-23). A patch runs up to five radios
    // of its own, natively or through SoapySDR, and a native patch dongle was
    // invisible to this gate: a whole-bus scan could have probed it
    // mid-stream exactly as the 0.90.0 report describes.
    return rx().device_ != nullptr || rx().deviceOpenPending_ ||
           cascade::source::SoapySource::anyDeviceOpen() || !patchRadios_.empty() ||
           !patchRadioPending_.empty();
}

cascade::gui::SoapyScanPlan Engine::soapyScanPlan() const {
    // Every radio this process has open: the receiver's and each patch radio's,
    // named by family the way both name them. A patch radio on the generator
    // is not a radio. See core/device_scan_plan.hpp for the rule.
    std::vector<cascade::gui::OpenRadio> open;
    int soapyListed = 0;
    if (rx().device_ != nullptr) {
        open.push_back({rx().sourceKind_, rx().deviceArgs_});
        if (rx().sourceKind_ == "soapy") { ++soapyListed; }
    }
    for (const auto& entry : patchRadios_) {
        const cascade::core::patch::Node* n = patchGraph_.find(entry.first);
        if (n == nullptr) {
            // A running radio whose node is gone: its family cannot be named,
            // so the plan defers - never a guess.
            open.push_back({"unknown", std::string()});
            continue;
        }
        // Neither the generator nor a recording (0.99.40) is on any bus.
        if (cascade::core::patch::isGeneratorKey(n->device) ||
            cascade::core::patch::isIqFileKey(n->device)) {
            continue;
        }
        const std::string kind = cascade::core::patch::deviceDriver(n->device);
        // A sound card is not on the bus a SoapySDR probe walks, so it has
        // nothing to protect from one (gui::scanMayProbe says the same).
        if (kind == "soundcard") { continue; }
        open.push_back({kind, cascade::core::patch::deviceArgs(n->device)});
        if (kind == "soapy") { ++soapyListed; }
    }
    const int unaccounted =
        std::max(0, cascade::source::SoapySource::openDeviceCount() - soapyListed);
    const bool opening = rx().deviceOpenPending_ || !patchRadioPending_.empty();
    return cascade::gui::planSoapyScan(open, unaccounted, opening);
}

std::string Engine::soapyScanGateDevice() const {
    // The MODEL, never the raw args: this string goes into the diagnostic
    // log, and the args carry the serial (see every other sanitiseDevice
    // site). deviceModel_ is that model for either family - a native row's
    // args are nothing BUT a serial, so sanitiseDevice would answer "".
    if (rx().device_ != nullptr && !rx().deviceModel_.empty()) { return rx().deviceModel_; }
    if (rx().deviceOpenPending_ && !rx().deviceBusyLabel_.empty()) { return rx().deviceBusyLabel_; }
    // A patch radio, by the name the user gave its part - never its args.
    for (const auto& entry : patchRadios_) {
        if (const cascade::core::patch::Node* n = patchGraph_.find(entry.first)) {
            return "the patch radio '" + n->name + "'";
        }
    }
    if (!patchRadioPending_.empty()) { return "a patch radio"; }
    return "a radio this session could not release";
}

void Engine::scanSoapy(bool userRefresh) {
    // Kick the enumeration onto a worker and return immediately - see the
    // header for why this may not run inline. One at a time: a second scan
    // while one is in flight would race the result into soapyDevices_.
    //
    // THREE ANSWERS since 2026-09-23 (core/device_scan_plan.hpp):
    //
    //  - nothing open: the whole-bus scan, exactly as before;
    //  - radios open, every one of a known family: a scan that leaves THEIR
    //    drivers out and asks every other driver on its own - so a B200 is
    //    found beside a streaming RTL-SDR, which the owner could not do;
    //  - anything it cannot vouch for (a radio still opening, a family it
    //    does not know, a SoapySDR device nobody accounts for): DEFERRED, as
    //    in 0.90.1 - gui::deviceScanAllowed has the field report. A deferral
    //    leaves soapyScanned_ FALSE, or the section would never scan once the
    //    radio closes, and says why ONCE, because the combo asks every frame.
    //
    // Either way the receiver's open SoapySDR device keeps a row, so a
    // session that has not scanned yet still shows it rather than a blank.
    const auto keepOpenRow = [this]() {
        // A NATIVE RADIO NEEDS NOTHING HERE: scanNative() is never deferred,
        // so nativeDevices_ always holds its row and sourceSel_ already
        // points at it. Only a Soapy device can be open with no scan behind
        // it (restored from the config, or opened before the gate closed).
        if (rx().soapyView_ == nullptr || rx().deviceArgs_.empty()) { return; }
        const auto isOpen = [this](const cascade::source::SoapyDeviceInfo& d) { return d.args == rx().deviceArgs_; };
        const bool listed = std::any_of(soapyDevices_.begin(), soapyDevices_.end(), isOpen) || std::any_of(soapyHidden_.begin(), soapyHidden_.end(), isOpen);
        if (!listed) {
            // The row a scan would have produced, from what the open
            // itself told us: the live name less its "SoapySDR: " prefix
            // is the label a vendor module gives its device, and the args
            // are the exact string that reopens it. A later real scan
            // replaces the whole list and re-finds the device by args.
            cascade::source::SoapyDeviceInfo row;
            row.label = rx().pipeline_.activeSource().name();
            const std::size_t colon = row.label.rfind(": ");
            if (colon != std::string::npos) { row.label = row.label.substr(colon + 2); }
            row.args = rx().deviceArgs_;
            soapyDevices_.push_back(std::move(row));
        }
        applyOneRadioRows();
        for (std::size_t i = 0; i < soapyDevices_.size(); ++i) {
            if (soapyDevices_[i].args == rx().deviceArgs_) { sourceSel_ = soapyRowBase() + static_cast<int>(i); }
        }
    };

    if (soapyScanPending_) { return; }
    const bool whole = cascade::gui::deviceScanAllowed(soapyScanGated(), soapyScanPending_,
                                                       rx().deviceOpenPending_);
    const cascade::gui::SoapyScanPlan plan = soapyScanPlan();
    if (!whole && plan.mode != cascade::gui::SoapyScanMode::SkipSome) {
        if (soapyScanGated() && !soapyScanDeferredLogged_) {
            soapyScanDeferredLogged_ = true;
            cascade::core::diagLogf(
                "soapy: device scan deferred while %s is open - the vendor probe opens "
                "and resets every dongle it finds (close the radio to look for other "
                "devices)",
                soapyScanGateDevice().c_str());
        }
        keepOpenRow();
        return;
    }
    std::vector<std::string> skip;
    if (!whole) {
        keepOpenRow();
        skip = plan.skipDrivers;
        std::string names;
        for (const std::string& d : skip) { names += (names.empty() ? "" : ", ") + d; }
        cascade::core::diagLogf(
            "soapy: scanning beside %s - every SoapySDR driver is asked except %s, whose "
            "probe would reset the open radio",
            soapyScanGateDevice().c_str(), names.c_str());
    }
    soapyScanned_ = true;  // claimed now so the combo does not re-request
    soapyScanPending_ = true;
    // SAID, so a log shows when the vendor probe ran and a test can show when
    // it did not (tests/test_main_view: never for the view opening itself).
    cascade::core::diagLogf("soapy: device scan started%s", whole ? "" : " beside open radios");
    soapyScanSkip_ = skip;
    soapyScanPartial_ = !whole;
    // UHD IS ASKED ONLY WHEN A USRP COULD BE HERE (F204602B5329B268, 0.99.35:
    // its probe killed the scan's child on a machine whose only radio was an
    // SDRplay). The Soapy args this session knows of - the file's, the last
    // Soapy radio's, the open one's and every patch radio's - say whether the
    // user has one; the USB listing, taken on the scan's own thread below
    // because SetupAPI is not free, says whether one is plugged in. See
    // gui::soapyDriversWithNoHardware.
    std::vector<std::string> namedSoapyArgs = {startupSoapyArgs_, cfgSoapyArgs_};
    if (rx().sourceKind_ == "soapy") { namedSoapyArgs.push_back(rx().deviceArgs_); }
    for (const cascade::core::patch::Node& n : patchGraph_.nodes()) {
        if (cascade::core::patch::deviceDriver(n.device) == "soapy") {
            namedSoapyArgs.push_back(cascade::core::patch::deviceArgs(n.device));
        }
    }
    const bool lookForNetworkUsrps = lookForNetworkUsrps_;
    soapyScanAbsent_ = std::make_shared<std::vector<std::string>>();
    soapyScanUhdNoImages_ = std::make_shared<bool>(false);
    soapyScanUsrpOnUsb_ = std::make_shared<bool>(false);
    soapyScanHelperMissing_ = std::make_shared<std::string>();
    const std::shared_ptr<std::vector<std::string>> absentOut = soapyScanAbsent_;
    const std::shared_ptr<bool> uhdNoImagesOut = soapyScanUhdNoImages_;
    const std::shared_ptr<bool> usrpOnUsbOut = soapyScanUsrpOnUsb_;
    const std::shared_ptr<std::string> helperMissingOut = soapyScanHelperMissing_;
    // enumerateIsolated() never throws and is simply empty on a machine with no
    // vendor modules; this is also the hot-plug refresh path. Called directly
    // rather than through SoapySource::enumerate() because that signature
    // promises a list and nothing more, and this caller also needs the scan's
    // uhdImagesMissing answer for the hint under the Source list.
    const auto scanHook = testHooks_.soapyScan;  // null in every build of the application
    lastSoapyScanUserRefreshForTest_ = userRefresh;
    soapyScanFuture_ = std::async(std::launch::async, [skip, namedSoapyArgs, lookForNetworkUsrps, userRefresh,
                                                       absentOut, uhdNoImagesOut, usrpOnUsbOut, helperMissingOut, scanHook] {
        // THE HEARTBEAT (core/thread_beats.hpp, 6.27): the scan is the thread's life; pumpWorkers collects it, and a scan that
        // never comes back is named here after the Open kind's budget.
        cascade::core::beats::Registration beat(cascade::core::beats::kThreadDeviceScan);
        beat.beat("scan");
        if (scanHook != nullptr) { return scanHook(); }
        std::vector<cascade::usb::UsbId> present;
        const bool listed = cascade::usb::presentUsbIds(present);
        std::vector<cascade::gui::UsbVidPid> ids;
        for (const cascade::usb::UsbId& id : present) { ids.push_back({id.vid, id.pid}); }
        // THE NETWORK DRIVERS TOO (drive fixes 3, item 1): a probe that opens a socket makes Windows ask the user about the helper, so none runs
        // unless network radios were asked for; and UHD, when it is asked, looks on the USB bus only.
        const std::vector<std::string> absent = cascade::gui::soapyDriversToLeaveOut(
            ids, listed, namedSoapyArgs, lookForNetworkUsrps);
        // Handed back for the hints under the Source list; the future being
        // ready is what makes them safe to read there.
        *absentOut = absent;
        *usrpOnUsbOut = cascade::gui::anyUsrpUsbId(ids);
        cascade::source::EnumOptions options;
        options.skipDrivers = skip;
        options.absentDrivers = absent;
        options.userRefresh = userRefresh;   // only the explicit Refresh asks a crashed driver again (soapy_enum_proc.hpp)
        if (cascade::gui::soapyUhdUsbOnly(absent, namedSoapyArgs, lookForNetworkUsrps)) { options.usbOnlyDrivers = {"uhd"}; }
        cascade::source::EnumResult r = cascade::source::enumerateIsolated(options);
        *uhdNoImagesOut = r.uhdImagesMissing;
        if (r.helperMissing) { *helperMissingOut = cascade::source::helperMissingSentence(cascade::source::enumerateHelperPath()); }
        return std::move(r.devices);
    });
}

void Engine::pollSourceAsync() {
    constexpr auto kNoWait = std::chrono::seconds(0);
    pollNetworkRadioSearch();   // lane F2: the start search, and the answer of the one in flight
    pumpSdrPlayListing();   // (CF3: the SDRplay half of a native listing, when it answers after the listing)
    pumpLateUsbWalk();      // (0.99.121: the same for a USB walk the listing gave up on)

    if (soapyScanPending_ && soapyScanFuture_.valid() &&
        soapyScanFuture_.wait_for(kNoWait) == std::future_status::ready) {
        auto found = soapyScanFuture_.get();
        // A SCAN BESIDE AN OPEN RADIO could not see that radio's family, so
        // the rows of the drivers it left out are KEPT from the old list - the
        // open radio's own row among them - and not silently dropped.
        std::vector<cascade::source::SoapyDeviceInfo> kept;
        for (const std::vector<cascade::source::SoapyDeviceInfo>* old : {&soapyDevices_, &soapyHidden_}) {
            for (const auto& d : *old) {
                if (cascade::gui::rowFromSkippedDriver(soapyScanSkip_, d.args)) { kept.push_back(d); }
            }
        }
        soapyDevices_.clear();
        soapyHidden_.clear();
        for (auto& d : found) {
            if (isAudioDriver(d.args)) { continue; }
            std::erase(soapyTwinned_, d.args);   // seen by this search: it is here, whatever the last one made of it
            soapyDevices_.push_back(std::move(d));
        }
        for (auto& d : kept) {
            const bool present = std::any_of(soapyDevices_.begin(), soapyDevices_.end(),
                                             [&](const cascade::source::SoapyDeviceInfo& x) {
                                                 return x.args == d.args;
                                             });
            if (!present) { soapyDevices_.push_back(std::move(d)); }
        }
        applyOneRadioRows();
        soapyScanSkip_.clear();
        soapyScanPending_ = false;
        // What THIS scan left out for having nothing to find - replacing the
        // last scan's, so the hint follows the list it sits under.
        soapyAbsentDrivers_ =
            soapyScanAbsent_ ? *soapyScanAbsent_ : std::vector<std::string>();
        soapyScanAbsent_.reset();
        // ...and whether UHD said it has no firmware images while a USRP sat
        // on the bus, for the hint under the Source list and the radio-setup
        // page's images finding (2026-10-21).
        soapyUhdNoImages_ = soapyScanUhdNoImages_ && *soapyScanUhdNoImages_;
        soapyUsrpOnUsb_ = soapyScanUsrpOnUsb_ && *soapyScanUsrpOnUsb_;
        soapyScanUhdNoImages_.reset();
        soapyScanUsrpOnUsb_.reset();
        // THE HELPER IS NOT THERE: said plainly on the error line (when nothing else is on it) and as a fact, instead of a scan that quietly listed nothing or walked the bus in this process
        soapySearchProblem_ = soapyScanHelperMissing_ ? *soapyScanHelperMissing_ : std::string();
        soapyScanHelperMissing_.reset();
        if (!soapySearchProblem_.empty() && rx().sourceError_.empty()) { rx().sourceError_ = soapySearchProblem_; }
        // THE DIAGNOSTICS THE SOURCE SECTION SAYS A LANDED SCAN WITH, taken here, once, and not asked of the
        // runtime by every frame that draws them (API 0.3 8.10). Only a WHOLE scan that found nothing is
        // evidence of "no radio hardware"; a scan beside an open radio left drivers out on purpose.
        takeScanDiagnostics(!soapyScanPartial_ && soapyDevices_.empty() && soapyHidden_.empty());
        // A SCAN THAT FOUND NO RADIO AT ALL, counted anonymously (0.99.64, core/health_events.hpp): the whole-bus scan, not one that left some
        // drivers out beside an open radio, and with the native list empty too. The ledger keeps one a session, so a Refresh that finds
        // nothing again is not a second.
        if (!soapyScanPartial_ && soapyDevices_.empty() && soapyHidden_.empty() && foundNativeRows(nativeDevices_) == 0) {
            cascade::core::health::noteScanNone();
        }
        // WHAT THE SOAPY SCAN LISTED is the journal's radio_found (radio reports), once per radio per scan.
        radioReportsScanLanded(/*native=*/false, /*soapy=*/true);
        if (sourceSel_ >= kNativeRowBase || sourceSel_ < 0) {
            // Re-find the open device by its args (labels can repeat); if it
            // vanished from the scan the device stays open and selected, and
            // the preview falls back to its live name via rowLabel(-1).
            //
            // A NATIVE row is re-found first and by the same rule: the Soapy
            // scan did not touch nativeDevices_, but the row INDEX moves when
            // the Soapy list changes length only for Soapy rows, so a native
            // selection is simply looked up again rather than assumed.
            sourceSel_ = -1;
            for (std::size_t i = 0; i < nativeDevices_.size(); ++i) {
                // BY DRIVER AND ARGS (0.99.36): an RSP's native Mirics row and
                // its SDRplay API row carry the same "serial=..." args.
                if (rx().device_ != nullptr && rx().soapyView_ == nullptr &&
                    nativeDevices_[i].driver == rx().sourceKind_ &&
                    nativeDevices_[i].args == rx().deviceArgs_) {
                    sourceSel_ = kNativeRowBase + static_cast<int>(i);
                }
            }
            for (std::size_t i = 0; i < soapyDevices_.size(); ++i) {
                if (rx().soapyView_ != nullptr && soapyDevices_[i].args == rx().deviceArgs_) {
                    sourceSel_ = soapyRowBase() + static_cast<int>(i);
                }
            }
        }
    }

    // THE RADIO'S OWN HALF - a finished device open - is pollDeviceOpen's: the added radios run it from their own pass (pumpExtraReceivers).
    pollDeviceOpen();
}

void Engine::pollDeviceOpen() {
    constexpr auto kNoWait = std::chrono::seconds(0);
    reapRetiredOpens();   // opens the user walked away from: drained when ready, never waited for
    if (rx().deviceOpenPending_ && rx().deviceOpenFuture_.valid() &&
        rx().deviceOpenFuture_.wait_for(kNoWait) == std::future_status::ready) {
        // THE MODULE TABLE, REBUILT BECAUSE THE OPEN LOADED CODE.
        //
        // SoapySDR::Device::make() maps the vendor module and everything it
        // pulls in - rtlsdrSupport.dll, rtlsdr.dll, libusb - into THIS
        // process, on the worker that has just finished. The table a report
        // resolves addresses against was last built at start-up, so until now
        // every one of those modules resolved to a bare address: a field
        // report whose radio was opened 102 s after launch named the fault in
        // hex, and the frame that identified it had to be recovered by hand.
        // diag_report.hpp has always said "after a device is opened"; this is
        // the call that makes that true.
        //
        // BEFORE finishDeviceOpen, not after, because that function returns
        // early on a failed open and on an open the user has moved on from -
        // and both of those loaded the vendor module just the same. Rebuilt
        // once per open, which is a user action, not per frame.
        cascade::core::refreshModuleTable();
        finishDeviceOpen(rx().deviceOpenFuture_.get());
        rx().deviceOpenPending_ = false;
        rx().deviceBusyLabel_.clear();
    }
}

// How long a pick waits for the cancelled network open worker to come back (it looks at the cancel flag every ~50 ms). Spent on the control pass when a person picks another radio, never on shutdown.
static constexpr std::chrono::milliseconds kNetworkCancelWait{400};

bool Engine::cancelPendingNetworkOpen() {
    if (!rx().deviceOpenPending_ || !rx().pendingOpenIsNetwork_ || !rx().openCancel_ || !rx().deviceOpenFuture_.valid()) { return false; }
    rx().openCancel_->store(true);
    // The worker checks the flag every ~50 ms of the connect and of the header wait; a name lookup in progress cannot be interrupted and
    // may outlast this, in which case the pick is refused as before and the next click finds the open finished.
    if (rx().deviceOpenFuture_.wait_for(kNetworkCancelWait) != std::future_status::ready) { return true; }
    pollDeviceOpen();
    return true;
}

void Engine::retirePendingOpen() {
    if (!rx().deviceOpenFuture_.valid()) {
        rx().deviceOpenPending_ = false;
        return;
    }
    // The worker returns within ~50 ms of its next look at the flag (a name lookup in progress cannot be interrupted); nobody waits for it here.
    if (rx().openCancel_) { rx().openCancel_->store(true); }
    rx().retiredOpens_.push_back({std::move(rx().deviceOpenFuture_), rx().pendingOpenKey_});
    rx().deviceOpenPending_ = false;
    rx().deviceBusyLabel_.clear();
    cascade::core::diagLogf("source: the pending open was set aside for a new one");
}

void Engine::reapRetiredOpens() {
    constexpr auto kNoWait = std::chrono::seconds(0);
    std::vector<Receiver::RetiredOpen>& v = rx().retiredOpens_;
    for (std::size_t i = 0; i < v.size();) {
        if (!v[i].open.valid()) {
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(i));
        } else if (v[i].open.wait_for(kNoWait) == std::future_status::ready) {
            drainDeviceOpen(v[i].open);   // destroys the result: a device the retired open managed to open is closed
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

void Engine::reapPendingDeviceOpen() {
    // THE OPENS SET ASIDE (retirePendingOpen) go first, whatever is pending now: each one that is finished is drained here, each one that is not goes
    // to a detached reaper like the pending open below - no wait for any of them, so quitting adds nothing to the shutdown budget.
    reapRetiredOpens();
    for (Receiver::RetiredOpen& f : rx().retiredOpens_) {
        std::thread([g = std::move(f.open)]() mutable { drainDeviceOpen(g); }).detach();
    }
    rx().retiredOpens_.clear();
    if (!rx().deviceOpenPending_ || !rx().deviceOpenFuture_.valid()) { return; }

    // WHY THIS EXISTS. std::future's destructor for a std::async(launch::async)
    // task BLOCKS until the worker returns, and deviceOpenFuture_ is a member,
    // so quitting while a device open was in flight parked the GUI thread
    // inside ~AppWindow for the whole of SoapySDR::Device::make() — seconds on
    // a healthy B200, and unbounded against a device that is wedged or has
    // been unplugged mid-open. The window is already gone by then, so it
    // presents as the application hanging after it closed.
    //
    // Grace period first: an open that is already finished (or a few
    // milliseconds from it) is reaped right here, which keeps the common case
    // free of an extra thread and of the process-exit race below. 250 ms is
    // short enough not to be felt and long enough to cover every open that was
    // not actually stuck.
    constexpr auto kQuitGrace = std::chrono::milliseconds(250);
    if (rx().openCancel_) { rx().openCancel_->store(true); }   // an rtl_tcp connect or header wait in flight returns within ~50 ms
    if (rx().deviceOpenFuture_.wait_for(kQuitGrace) == std::future_status::ready) {
        drainDeviceOpen(rx().deviceOpenFuture_);
        rx().deviceOpenPending_ = false;
        return;
    }

    // Still inside make(). THE CONSERVATIVE CHOICE, stated explicitly because
    // it is a trade and not a free win: the pending work is moved onto a
    // detached reaper so quit stays responsive, and the reaper's only job is
    // to take the result and DESTROY it — DeviceOpenResult owns the
    // SoapySource, whose destructor closes the device, so an open that
    // completes after quit still releases its handle rather than leaking it
    // for the lifetime of the process.
    //
    // What it does not promise: if the process exits before the reaper
    // finishes, Windows terminates that thread wherever it happens to be and
    // the handle is released by the operating system with the process instead.
    // That is the accepted cost — the alternative on offer is the hang above,
    // and no amount of waiting can bound a driver call that is not going to
    // return.
    std::thread([f = std::move(rx().deviceOpenFuture_)]() mutable {
        drainDeviceOpen(f);
    }).detach();
    rx().deviceOpenPending_ = false;
}

void Engine::reapPendingSoapyScan() {
    if (!soapyScanPending_ || !soapyScanFuture_.valid()) { return; }

    // THE SAME BLOCKING DESTRUCTOR AS reapPendingDeviceOpen, on the other
    // future. std::async(launch::async) futures block in ~future until the
    // worker returns, and soapyScanFuture_ is a member, so quitting while the
    // lazy scan was in flight parked the GUI thread inside ~AppWindow for the
    // whole of SoapySDR::Device::enumerate(). That call walks every registered
    // vendor module's discovery routine — it is multi-second on a healthy
    // machine with several drivers installed and unbounded against a wedged
    // one — and the window is already gone by then, so it presents as the
    // application hanging after it closed. The scan is started lazily the
    // first time the source combo is opened, which is a moment away from the
    // user deciding there is no radio here and quitting.
    //
    // Grace period first, for the same reason: a scan a few milliseconds from
    // finishing is reaped right here, keeping the common case free of an extra
    // thread and of the process-exit race below.
    constexpr auto kQuitGrace = std::chrono::milliseconds(250);
    if (soapyScanFuture_.wait_for(kQuitGrace) == std::future_status::ready) {
        drainSoapyScan(soapyScanFuture_);
        soapyScanPending_ = false;
        return;
    }

    // Still inside enumerate(). Moved onto a detached reaper so quit stays
    // responsive. WHERE THIS DIFFERS FROM THE OPEN REAPER, and it is worth
    // being explicit because the two look identical: the open reaper has a
    // real duty after quit — its result owns the device handle, and dropping
    // it is what closes the radio. A scan result is an enumeration list and
    // owns no handle at all, so this reaper releases nothing; it exists purely
    // so the wait happens off the GUI thread. If the process exits first the
    // thread is terminated wherever it stands and nothing is left behind that
    // the operating system would not have reclaimed anyway.
    std::thread([f = std::move(soapyScanFuture_)]() mutable {
        drainSoapyScan(f);
    }).detach();
    soapyScanPending_ = false;
}

// WHAT THE PERSON IS TOLD ABOUT A USB RADIO THAT DROPPED (pollUsbDropReopen), in the Source section's error line: both windows draw it, and each
// radio has its own.
namespace {
const char* const kUsbDropReopened = FOX_TR_NOOP("The radio dropped off USB and has been reopened.");
const char* const kUsbDropKeepsDropping =
    FOX_TR_NOOP("The radio keeps dropping off USB. Try another USB port, a shorter cable or a powered hub, then choose the radio again.");
const char* const kUsbDropNotReopened =
    FOX_TR_NOOP("The radio dropped off USB and could not be reopened. Unplug it and plug it in again, or choose it again in the Source section.");
// ...AND FOR ONE THAT STOPPED SENDING SAMPLES BUT NEVER LEFT THE BUS (0.99.120): Windows raises nothing for it, so these are the only words.
const char* const kUsbStallReopened = FOX_TR_NOOP("The radio stopped sending samples and has been reopened.");
const char* const kUsbStallKeepsStopping =
    FOX_TR_NOOP("The radio keeps stopping. Try another USB port, a shorter cable or a powered hub, then choose the radio again.");
const char* const kUsbStallNotReopened =
    FOX_TR_NOOP("The radio stopped sending samples and could not be reopened. Unplug it and plug it in again, or choose it again in the Source section.");
}  // namespace

void Engine::finishDeviceOpen(DeviceOpenResult r) {
    // A NATIVE OPEN THAT FAILED AND WAS SERVED BY SOAPYSDR instead (the E4000 / FC0012/13 route): the native failure is a radio that did not open, filed with its own sentence.
    {
        std::vector<FellBackNative> fell;
        {
            std::lock_guard<std::mutex> lk(g_fellBackMutex);
            fell.swap(g_fellBack);
        }
        for (const FellBackNative& f : fell) {
            noteNativeOpen(f.kind, f.args, false);
            if (f.startHeld) { journalOpenStart(f.kind, f.args, cascade::core::radioreport::Trigger::SavedRetry, f.requestRateHz); }
            reportFailedOpen(f.kind, f.args, f.error.empty() ? std::string("device open failed") : f.error,
                             f.recovery ? cascade::core::radioreport::Trigger::AutoReopen
                                        : (f.savedRetry ? cascade::core::radioreport::Trigger::SavedRetry : cascade::core::radioreport::Trigger::UserPick),
                             /*superseded=*/false, f.requestRateHz, f.openMs);
        }
    }
    // AN OPEN THE USER (or quitting) CANCELLED, rtl_tcp's connect or header wait: not a radio that failed, so nothing is reported or counted; the
    // generator that stood in for the radio is what is running. THE RADIO IT CLOSED IS STILL REMEMBERED (as a failed open remembers it, below): a
    // cancelled open that forgot it let the exit save write the generator over a radio that worked.
    if (r.cancelled && !r.dev) {
        cascade::core::diagLogf("source: the open of the rtl_tcp server was cancelled");
        rx().openError_ = cascade::core::hpsdrwords::kCancelled;
        ++rx().openSeq_;
        if (rx().device_ == nullptr && rx().sourceKind_ == "siggen") {
            if (!rx().restoreKeep_.valid()) {
                rx().restoreKeep_ = cascade::gui::rememberAfterFailedSwitch(rx().restoreKeep_, r.closedRadio);
                if (rx().restoreKeep_.valid()) { rx().restoreKeepLabel_ = r.closedLabel; }
            }
            if (sourceSel_ != 1 && sourceSel_ != kSoundCardRow) { sourceSel_ = rx().restoreKeep_.valid() ? -1 : 0; }
        }
        return;
    }
    // THE USER MAY HAVE MOVED ON. Opening a device takes seconds and the GUI
    // stays live throughout, so by the time this runs they may have selected
    // the generator, opened an IQ file, or done either from the web UI. Before
    // this check the finished open was applied regardless and the radio
    // changed itself several seconds after being told otherwise — including
    // installing a device over a file the user was already listening to.
    //
    // Dropping `r` here also closes the device: r.dev owns the SoapySource,
    // and its destructor is what releases the handle the worker acquired. The
    // error string is dropped with it on purpose — it describes a device the
    // user is no longer asking about, and showing it under the source they DID
    // choose would read as a fault in that source.
    if (!asyncOpenStillWanted(rx().deviceOpenReqGen_, rx().sourceGen_)) {
        // A FAILED OPEN THE USER HAD MOVED ON FROM IS STILL A FAILED OPEN (radio reports, D4): the radio did not open and the owner is told, with
        // `superseded` set so the report says nothing was shown to the person.
        if (r.startHeld) { journalOpenStart(r.kind, r.args, cascade::core::radioreport::Trigger::SavedRetry, r.requestRateHz); }   // there is a result to say
        if (!r.dev) {
            reportFailedOpen(r.kind, r.args, r.error.empty() ? std::string("device open failed") : r.error,
                             r.recovery ? cascade::core::radioreport::Trigger::AutoReopen
                                        : (r.savedRadioRetry ? cascade::core::radioreport::Trigger::SavedRetry : cascade::core::radioreport::Trigger::UserPick),
                             /*superseded=*/true, r.requestRateHz, r.openMs);
        } else {
            // an open that SUCCEEDED and was dropped because the user had moved on is not a fault of the radio: the journal says it opened and closed again
            journalOpenSuperseded(r.kind, r.args,
                                  r.recovery ? cascade::core::radioreport::Trigger::AutoReopen
                                             : (r.savedRadioRetry ? cascade::core::radioreport::Trigger::SavedRetry : cascade::core::radioreport::Trigger::UserPick),
                                  r.requestRateHz, r.openMs);
        }
        return;
    }

    // Failure: the reason lands in red under the control. The combo settles
    // on what is actually installed — since the close-first ordering in
    // selectSource, a failed device open leaves the GENERATOR running (the
    // old radio was closed before the attempt), so a selection still pointing
    // at a device row would be a readout disagreeing with the hardware.
    if (!r.dev) {
        const std::string why = r.error.empty() ? "device open failed" : r.error;
        rx().sourceError_ = why;
        // THE REASON CLASS, for the log line below and for the retry (0.99.92): read off the driver's own words here, before the sentence is
        // wrapped.
        const cascade::core::health::RadioReason whyReason = cascade::core::health::classifyRadioOpen(r.kind, why);
        const std::string whyClass = cascade::core::health::radioReasonWord(whyReason);
        // WHO HAS THE RADIO (lane KM1, 0.99.121, ledger row 12): a radio refused because another program holds it names that program when an ordinary user's program can tell
        // (core/radio_holder.hpp: VMware's placeholder, or a known SDR program seen running). SHOWN ON THE LINE ONLY: `why` - what the classifier, the report and the log read - is
        // untouched, so no program name reaches a report, a log line or a usage record.
        if (whyReason == cascade::core::health::RadioReason::Busy && cascade::usb::errorSaysInUse(why)) {
            const std::string holderLine = cascade::core::holder::holderSentence(cascade::core::holder::whoHoldsTheRadio(vmwareHold_.held()));
            if (!holderLine.empty()) { rx().sourceError_ = why + ". " + holderLine; }
        }
        // A TRY AT THE SAVED RADIO (pollSavedRadioRetry) THAT FAILED: busy again keeps the retries going on their schedule; anything else ends
        // them, and the ordinary message stands - waiting does not cure an unplugged dongle. It is the SAME incident as the start-up failure
        // already counted, so a busy-again try adds nothing to the anonymous count; a different reason is a new fact and is counted.
        const bool retryBusyAgain = r.savedRadioRetry && cascade::gui::savedRadioFailureWorthRetry(
            whyReason == cascade::core::health::RadioReason::Busy,
            cascade::gui::savedNetworkServerNotThere(r.kind, whyReason == cascade::core::health::RadioReason::Absent || whyReason == cascade::core::health::RadioReason::Timeout, why));
        if (r.savedRadioRetry) {
            rx().savedRadioRetryBusy_ = retryBusyAgain;
            rx().savedRadioRetryLastFailSec_ = retryClockS();
            if (retryBusyAgain && rx().savedRadioRetryAttempts_ >= 4) {
                if (r.kind == "rtltcp") {
                    // WHAT HAPPENED, for a network server: it was not busy, it did not answer.
                    cascade::core::diagWarnf(
                        "source: the saved rtl_tcp server at its saved address did not answer after 4 more tries - giving up; "
                        "pick it again when it is running");
                } else {
                    cascade::core::diagWarnf(
                        "source: the saved radio is still in use by another program after 4 more "
                        "tries - giving up");
                }
            }
        }
        // A RADIO THAT WOULD NOT OPEN, COUNTED ANONYMOUSLY (0.99.64,
        // core/health_events.hpp): the driver kind and one of eight reason
        // classes read off what the driver said - and nothing of what it said.
        // Not for a result the user had already moved on from (returned above).
        // (A saved radio that has just been plugged in and is busy is a new fact, not a try of the series: counted and reported, as the restore's is.)
        const bool seriesBusyAgain = retryBusyAgain && !r.savedArrival;
        if (!seriesBusyAgain) { cascade::core::health::noteRadioFail(r.kind, why); }
        // THE RADIO THAT WOULD NOT OPEN, AS ITS OWN REPORT (radio reports, D4): every failed open, whatever the Diagnostics switch says - EXCEPT a busy-again
        // try in the middle of the saved radio's retry series (FIELD FIX A3, 2026-11-19: one held dongle sent five reports in thirty seconds, from each of four
        // copies). The series' first failure was reported by the start-up restore, its last (the fourth retry, "giving up") is reported here, and a retry that
        // fails for another reason is a new fact and is reported at once; the tries between are counted in `attempt` and not sent - nor is their journal
        // start (startHeld): a start whose result never comes reads on the site as an open that never reported back.
        // A NETWORK SERVER'S SERIES NEVER REPORTS AGAIN: its start-up restore filed the one failure of the incident, and a series that
        // ends in giving up is the same incident (2026-11-23 review: reports per incident were 2 where they had been 1).
        // AN UNATTENDED SERIES (vehicle mode's watchdog, which never gives up) reports its first failure; the tries after it are counted, not sent.
        const bool midSeries = (seriesBusyAgain && (r.kind == "rtltcp" || rx().savedRadioRetryAttempts_ < 4)) || r.unattendedAttempt > 1;
        if (r.startHeld) {
            if (midSeries) {
                journalOpenCounted(r.kind, r.args);
            } else {
                journalOpenStart(r.kind, r.args, cascade::core::radioreport::Trigger::SavedRetry, r.requestRateHz);
            }
        }
        reportFailedOpen(r.kind, r.args, why,
                         r.recovery ? cascade::core::radioreport::Trigger::AutoReopen
                                    : (r.savedRadioRetry ? cascade::core::radioreport::Trigger::SavedRetry : cascade::core::radioreport::Trigger::UserPick),
                         /*superseded=*/false, r.requestRateHz, r.openMs, midSeries);
        // FIELD FIX A2: a radio the USER picked (not a try of the retry series, not the automatic reopen) that is busy: is the holder another FoxSDR window? (once per failed open)
        // (nor for a program's own try, nor at all in vehicle mode: that screen asks nothing)
        if (whyReason == cascade::core::health::RadioReason::Busy && (!r.savedRadioRetry || r.savedArrival) && !r.recovery && r.unattendedAttempt == 0 && !receiveOnly_) { offerHandoff(r.kind, r.args, r.requestRateHz, r.row); }
        if (r.recovery) { journalRecovery(r.kind, r.args, "gave-up", "reopen", why, r.openMs); }
        if (r.recovery) {
            // THE ONE AUTOMATIC REOPEN DID NOT TAKE. The dead radio was
            // closed before the attempt, the generator is what is installed,
            // and the pipeline's own fault latch still shows "Device stopped"
            // with the driver's reason; nothing tries again
            // (pollSoapyRecovery has no device to reopen now), and the words
            // are the ones the dead-device policy has always used.
            if (r.usbDrop) {
                // The next time it comes back it gets one more, unless the count is used up; nothing here needs a restart.
                cascade::core::UsbDrop& d = rx().usbDrop_;
                const bool spent = d.history.exhausted(retryClockS());
                d.waiting = !spent;
                d.arrived = false;
                d.handledGen = rx().sourceGen_.load();
                rx().sourceError_ = tr(r.usbStalled ? (spent ? kUsbStallKeepsStopping : kUsbStallNotReopened) : (spent ? kUsbDropKeepsDropping : kUsbDropNotReopened));
                cascade::core::diagWarnf("source: the radio that dropped off USB did not open again (%s)", whyClass.c_str());
            } else {
                rx().sourceError_ = "the radio could not be reopened after its driver faulted (" +
                               rx().sourceError_ + ") - restart FoxSDR to use this radio again";
                cascade::core::diagWarnf(
                    "source: the reopen of %s failed (%s) - restart FoxSDR to use this "
                    "radio again",
                    cascade::core::sanitiseDevice(r.args).c_str(), r.error.c_str());
            }
        }
        // THE GENERATOR STOOD IN FOR A RADIO - SAY SO, AND KEEP THE RADIO THAT
        // WORKED (0.99.36). The receiver closed the radio it had before this
        // attempt (selectSource's close-first rule), so the generator is what
        // is running. Before 0.99.36 nothing was remembered here and the exit
        // save wrote "siggen": re-opening an RSP whose service had died - which
        // is what the screen then told the user to do - made every later
        // launch start on the generator too. Only when the generator is what
        // is installed: a user who was playing an I/Q file still is.
        if (rx().device_ == nullptr && rx().sourceKind_ == "siggen") {
            if (!rx().restoreKeep_.valid()) {
                rx().restoreKeep_ = cascade::gui::rememberAfterFailedSwitch(rx().restoreKeep_, r.closedRadio);
                if (rx().restoreKeep_.valid()) { rx().restoreKeepLabel_ = r.closedLabel; }
            }
            // The model, never the args, in the log (serial numbers): the
            // same rule as every other source line.
            std::string model = (r.kind == "soapy")
                                    ? cascade::core::sanitiseDevice(r.args)
                                    : modelFromNativeLabel(nativeLabelFor(r.kind, r.args));
            if (model.empty() || model == r.args) { model = r.kind; }
            if (!r.recovery) {
                // Which radio, why, and where the receiver is now - on the
                // screen, under the combo, where the reason already went.
                const std::string wanted = cascade::gui::notOpenedName(r.kind, rx().deviceBusyLabel_.empty() ? model : rx().deviceBusyLabel_);
                rx().sourceError_ = cascade::gui::radioNotOpenedSentence(wanted, why);
            }
            cascade::core::diagWarnf(
                "source: %s (%s) did not open (%s) - the receiver is on the signal generator%s",
                model.c_str(), r.kind.c_str(), whyClass.c_str(),
                rx().restoreKeep_.valid() ? "; the saved radio is kept for the next start" : "");
        }
        // ...and the combo settles on whatever IS installed - unless a saved
        // radio is still being remembered for the config, in which case -1
        // keeps the preview naming that radio instead of ticking a generator
        // nobody chose. Same rule as the restore's failure path.
        // A sound card chosen while this radio was opening keeps its row, as
        // the I/Q file's row does: it is a choice, not a stand-in.
        if (rx().device_ == nullptr && rx().sourceKind_ == "siggen" && sourceSel_ != 1 &&
            sourceSel_ != kSoundCardRow) {
            sourceSel_ = rx().restoreKeep_.valid() ? -1 : 0;
        }
        rx().openError_ = why;
        ++rx().openSeq_;
        noteNativeOpen(r.kind, r.args, false);
        applyOneRadioRowsAndFollow();   // the radio's SoapySDR row is offered now, if it has one
        return;
    }
    // THE SAVED RADIO IS OPEN AFTER ALL: the restore's "did not open" sentence is no longer true (an added radio's refusal says the same).
    if (r.savedRadioRetry) {
        rx().sourceError_.clear();
        rx().refusal_.clear();
    }
    // A non-fatal rate refusal still carries its reason.
    if (!r.error.empty()) { rx().sourceError_ = r.error; }

    // Panel mirrors. The gains were written by the open's worker (writeOpenGains, 0.99.122): a driver's gain write has no limit on its time, and this is the
    // engine's pass. One shared function with the synchronous config restore, which used to keep its own copy of this and had already drifted from it.
    //
    // A RECOVERY REOPEN DOES NOT PUT THE REMEMBERED AUTO GAIN BACK (the last
    // argument): it is the same radio to the user, whose own state a moment ago
    // (r.recoveryAgc) is applied below, after the gains, exactly as before.
    adoptDeviceMirrors(*r.dev, r.kind, r.args, r.requestRateHz, !r.recovery, r.gains.has_value() ? &*r.gains : nullptr);
    // (A recovery reopen's gains and automatic gain were put back by writeOpenGains; the memory is told that automatic gain was on, 0.99.73.)
    if (r.gains.has_value() && r.gains->recoveryAgcOn) { rememberAutoGain(*r.dev, r.args, true); }
    // The antenna is settled by adoptDeviceMirrors above, on the same rule it
    // always used: apply the saved port if this device has one by that name,
    // then report what the driver actually chose.

    rx().device_ = r.dev.get();
    // ...AND THE SAME OBJECT AS A SoapySource WHEN IT IS ONE. dynamic_cast
    // rather than trusting r.kind: this pointer is what the vendor-fault
    // recovery and the module diagnostics dereference, and a kind string that
    // ever disagreed with the object would make that a wild pointer rather
    // than a wrong caption.
    rx().soapyView_ = dynamic_cast<cascade::source::SoapySource*>(rx().device_);
    rx().deviceArgs_ = r.args;
    rx().deviceModel_ = (r.kind == "soapy") ? cascade::core::sanitiseDevice(r.args)
                                       : modelFromNativeLabel(nativeLabelFor(r.kind, r.args));
    if (r.kind == "soapy") {
        cfgSoapyArgs_ = r.args;
    } else {
        cfgNativeArgs_ = r.args;
    }
    // A RADIO IS OPEN, so there is nothing to remember on its behalf: whatever
    // the startup restore failed to open has just been superseded by a device
    // the user actually has. (A failed open clears nothing - the attempt did
    // not take, and the saved radio is still the best thing to try next time.)
    rx().restoreKeep_ = cascade::gui::RememberedSource{};
    rx().restoreKeepLabel_.clear();
    if (r.savedRadioRetry && !r.savedArrival) {
        // THE SAVED RADIO CAME FREE (0.99.92): said once, with the model and never the args, like every other source line.
        cascade::core::diagLogf("source: the saved radio came free - %s opened on attempt %d",
                                (r.kind == "soapy"
                                     ? cascade::core::sanitiseDevice(r.args)
                                     : modelFromNativeLabel(nativeLabelFor(r.kind, r.args)))
                                    .c_str(),
                                rx().savedRadioRetryAttempts_);
    }
    rx().savedRadioRetryBusy_ = false;
    ++rx().sourceGen_;  // this install is itself a source change
    installSource(std::move(r.dev));
    rx().sourceKind_ = r.kind;
    // "Choose the radio again", which is what an HPSDR fault's sentence says, has to be enough: a faulted receiver is started on the radio just opened.
    if (r.kind == "hpsdr1" && rx().pipeline_.faulted()) { startReceiver(); }
    rx().openedSamples_ = rx().pipeline_.sourceSamplesRead();
    rx().openError_.clear();
    ++rx().openSeq_;
    adoptKiwiRadio();   // (a KiwiSDR receiver: RAW demodulator, the mode becomes the receiver's, offset 0)
    // A RADIO OPENED - the denominator of the failures above - and the watch for
    // its samples to arrive (0.99.64, core/health_events.hpp).
    if (r.kind != "siggen" && r.kind != "file") {
        cascade::core::health::noteRadioOpen(r.kind);
        healthWatchSamples(r.kind);
    }
    // (Master also counted the radio for the beta-tester usage record here. That record is the WINDOW's - a headless engine must never be able to send a tester report -
    // so the window reads the kind of the source in use from the DEVICES list instead: AppWindow::testerNoteFacts, stub campaign B15.)
    // A dongle the native driver refused, opened through SoapySDR instead, is
    // still the radio the user chose: its converter comes with it.
    if (!r.fellBackFromKey.empty()) {
        noteConverterFallback(r.fellBackFromKey, cascade::core::converterRadioKey(r.kind, r.args));
    }
    // THIS radio's converter, before the carry-across below tunes it: the air
    // frequency the user was on is sent through the converter in front of the
    // radio now open, not the one in front of the radio just closed.
    applyConverterForSource();
    sourceSel_ = r.row;
    noteNativeOpen(r.kind, r.args, true);
    applyOneRadioRowsAndFollow();
    // SERIAL STRIPPED, exactly as everywhere else this string is recorded.
    // "which radio, at what rate" is the single most useful line in the run-up
    // to a fault, because vendor SDR modules are third-party code running
    // in-process and the rate decides whether the chain keeps up. WHICH
    // DRIVER opened it is on the line too now, because there are two ways to
    // reach the same dongle and a report has to say which one was taken.
    cascade::core::diagLogf("source: opened %s (%s) at %.0f S/s", rx().deviceModel_.c_str(),
                            r.kind.c_str(), rx().pipeline_.activeSource().sampleRateHz());

    // CARRY THE FREQUENCY ACROSS, which is the whole difference between
    // changing radio and losing what you were listening to.
    //
    // A freshly opened device sits at its driver's default - an RTL-SDR comes
    // up at 100 MHz - so before this, switching from a B200 tuned to 97 MHz
    // put the receiver on 100 MHz without saying so. The spectrum went empty,
    // the level fell to the noise floor, the squelch stayed shut, and the
    // audio stopped: it reads as "changing device breaks the sound" rather
    // than "your radio is now tuned somewhere else".
    //
    // WHETHER there is a frequency is its own question (keepCenterHz has a
    // value), never a sign: the AIR centre may sit below 0 Hz through an
    // up-converter and still be an ordinary tune for this radio.
    if (r.keepCenterHz.has_value()) {
        const double keepHz = *r.keepCenterHz;
        const rre::SettingFromScope fromRestore(rre::SettingFrom::Restore);
        // A tune the coalescer was still holding was aimed at the OLD source;
        // the carry-across below supersedes it. Applied unpaced, because the
        // readback two lines down must be valid on return. A frequency THIS
        // radio's converter cannot deliver is refused by the pipeline's view
        // without reaching the radio, and noteTuneRefused says why.
        rx().retuneCoalescer_.clearPending();
        applyRetuneNow(keepHz);
        // Not every radio covers every band, so say so rather than leaving
        // the user on a frequency they did not choose. The readback is the
        // authority - a device may clamp to its range or land on a nearby
        // tuning step. (An unreachable one has the converter's sentence.)
        const double landed = askedCentreHz();  // (an SDRplay radio still answering has not missed it: noteTuneRefused says so if it then does)
        if (cascade::core::airReachable(rx().pipeline_.converter(), keepHz) &&
            std::fabs(landed - keepHz) > 1000.0) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "this radio could not tune %.6f MHz; it is on %.6f MHz",
                          keepHz / 1e6, landed / 1e6);
            rx().sourceError_ = buf;
        }
    }

    followInputRate();  // DSP chain follows the device's actual readback

    // THE JOURNAL: this radio is open (and how it was asked for), what was applied to it, and - when it was the automatic reopen - that the recovery worked.
    if (r.kind != "siggen" && r.kind != "file") {
        if (r.startHeld) { journalOpenStart(r.kind, r.args, cascade::core::radioreport::Trigger::SavedRetry, r.requestRateHz); }
        journalOpenOk(r.kind, r.args,
                      r.recovery ? cascade::core::radioreport::Trigger::AutoReopen
                                 : (r.savedRadioRetry ? cascade::core::radioreport::Trigger::SavedRetry : cascade::core::radioreport::Trigger::UserPick),
                      r.requestRateHz, r.openMs);
        journalSettingsAtOpen(r.kind, r.args);
        if (r.recovery) { journalRecovery(r.kind, r.args, "ok", "reopen", "", r.openMs); }
    }

    if (r.recovery) {
        // THE RECEIVER GOES BACK TO WHAT IT WAS DOING. It was running when the
        // driver faulted (or the pipeline noticed the fault, which only its
        // running source thread can) - so it runs again; Pipeline::start
        // clears the fault latch the source thread raised, which is what
        // takes "Device stopped" and the FAIL lamp off the deck. A receiver
        // that was stopped stays stopped: the reopen is a repair, not a
        // Play press.
        if (r.recoveryRestart) { startReceiver(); }
        if (r.usbDrop && rx().sourceError_.empty()) { rx().sourceError_ = tr(r.usbStalled ? kUsbStallReopened : kUsbDropReopened); }   // (a frequency it could not tune keeps its own line)
        cascade::core::diagLogf("source: reopened %s at %.0f S/s after %s%s",
                                rx().deviceModel_.c_str(),
                                rx().pipeline_.activeSource().sampleRateHz(),
                                r.usbStalled ? "it stopped sending samples" : r.usbDrop ? "it dropped off USB" : "the driver fault",
                                r.recoveryRestart ? "; receiver restarted" : "");
    }
}

void Engine::launchDeviceOpen(DeviceOpenResult r, const std::string& busyLabel) {
    // A SECOND OPEN WHILE ONE IS STILL ON ITS WORKER (the user pressed Open twice: a wrong port, a correction) NEVER WAITS FOR THE FIRST. Assigning a new
    // std::async future over a pending one blocks until the first worker returns - up to the whole patient wait, on the control thread, past the 5 s
    // watchdog. So the first is cancelled and set aside (retirePendingOpen), and the radio it had closed stays the one to remember if this one fails too.
    if (rx().deviceOpenFuture_.valid()) {
        if (!r.closedRadio.valid()) {
            r.closedRadio = rx().pendingClosedRadio_;
            r.closedLabel = rx().pendingClosedLabel_;
        }
        retirePendingOpen();
    }
    rx().pendingClosedRadio_ = r.closedRadio;
    rx().pendingClosedLabel_ = r.closedLabel;
    rx().pendingKeepCenterHz_ = r.keepCenterHz;
    if (unattendedAttempt_ > 0) { r.unattendedAttempt = unattendedAttempt_; }
    // THE OPEN BEGINS (the journal): written to disk BEFORE the driver is called, so an open that hangs or takes the process down leaves a start and no
    // result. An automatic reopen after a driver fault is a recovery that starts, not a new open. A try whose busy-again failure would not be sent
    // writes its start later, with its result (startHeld; finishDeviceOpen).
    // ANY OPEN BUT THE SAVED RADIO'S OWN ends the wait for it: something else was asked for (an address typed and opened does not go through selectSource's cancel).
    if (!r.savedRadioRetry) { rx().savedRadioAwaited_ = false; }
    if (!r.recovery) { rx().usbDrop_.waiting = false; }   // (and a dropped radio is no longer what is waited for)
    if (r.recovery) {
        journalRecovery(r.kind, r.args, "start", "reopen", "", -1);
    } else if (!r.startHeld) {
        journalOpenStart(r.kind, r.args, r.savedRadioRetry ? cascade::core::radioreport::Trigger::SavedRetry : cascade::core::radioreport::Trigger::UserPick, r.requestRateHz);
    }
    rx().deviceBusyLabel_ = busyLabel;
    rx().deviceOpenPending_ = true;
    beginSlowOpenClock(r.kind);
    rx().openArgs_ = r.args;
    // THE RADIO THIS OPEN IS OPENING, on the ledger's books from now (set AFTER the first open was set aside above, which kept the key it had): until it lands, nothing
    // else may open the same radio beside it (rebuildDeviceLedger, radio holder fix 0.99.114).
    rx().pendingOpenKey_ = cascade::core::patch::makeDeviceKey(r.kind, r.args);
    // THE FLAG THAT ABANDONS THIS OPEN (an rtl_tcp connect or header wait looks at it); raised by selectSource and at quit.
    r.openCancel = std::make_shared<std::atomic<bool>>(false);
    rx().openCancel_ = r.openCancel;
    rx().pendingOpenIsNetwork_ = (r.kind == "rtltcp");
    // Stamp the request with the selection it belongs to. Nothing is installed
    // yet, so the counter is NOT bumped here — only the answer's right to be
    // applied is recorded.
    rx().deviceOpenReqGen_ = rx().sourceGen_;
    // The RSP pre-Init tune (see the worker below) is a RADIO frequency, so
    // it is converted here, on the GUI thread that owns the converter table,
    // for the radio this request names. Only a frequency the radio can be
    // told (above 0 Hz, and deliverable through its converter) is written.
    r.preTuneRadioHz.reset();
    if (r.kind == "sdrplay" && r.keepCenterHz.has_value()) {
        const cascade::core::ConverterSetting conv =
            converterForKey(cascade::core::converterRadioKey(r.kind, r.args));
        if (cascade::core::airReachable(conv, *r.keepCenterHz)) {
            const double radioHz = cascade::core::radioFromAir(conv, *r.keepCenterHz);
            // ...and through its crystal correction (0.99.56): an RSP corrects
            // by retuning (SdrPlaySource drives no correction of its own), so
            // it is told the corrected frequency here and the later tune finds
            // it already there (ppmPreTellHz).
            if (radioHz > 0.0) {
                r.preTuneRadioHz = ppmPreTellHz(r.kind, r.args, false, radioHz);
            }
        }
    }
    // The gain memories travel with the request: the worker writes the gains (writeOpenGains).
    r.gains.reset();
    r.gainRequest = openGainRequest(!r.recovery);
    if (r.recovery) {
        r.gainRequest.recoveryNames = r.recoveryGainNames;
        r.gainRequest.recoveryGainsDb = r.recoveryGainsDb;
        r.gainRequest.recoveryAgc = r.recoveryAgc;
    }
    // An Airspy's own memory travels with the request (see airspyAtOpen).
    r.airspyAtOpen.reset();
    if (r.kind == "airspy" || r.kind == "hydrasdr") {
        const auto mem = airspyMemory_.find(cascade::core::airspyRadioKey(r.args, r.kind));
        if (mem != airspyMemory_.end()) { r.airspyAtOpen = mem->second; }
    }
    // The open runs on a worker: Device::make() is the multi-second, USB-bus
    // -walking call that used to freeze the GUI here. The request travels
    // into the worker and comes back as the answer, with the device (or the
    // reason) filled in.
    rx().deviceOpenFuture_ = std::async(std::launch::async, [r = std::move(r)]() mutable {
        // HOW LONG THE OPEN TOOK, for the report of a failure and the journal's `openMs`: the worker's own clock, from here to the answer.
        const auto openBegan = std::chrono::steady_clock::now();
        auto openBody = [&r]() -> DeviceOpenResult {
        // WHAT AN OPEN APPLIES IS A REMEMBERED OR CARRIED-OVER SETTING PUT BACK (radio reports, 3.4 `from` = restore). This is the open's worker thread: its own scope.
        const rre::SettingFromScope fromRestore(rre::SettingFrom::Restore);
        // THE HEARTBEAT (6.27): the open is the thread's life, and "opening radio" for ever is what a wedged driver looks like.
        cascade::core::beats::Registration beat(cascade::core::beats::kThreadDeviceOpen);
        beat.beat("open");
        std::unique_ptr<cascade::source::DeviceSource> dev = makeDeviceSource(r.kind);
        if (!dev) {
            r.error = "\"" + r.kind + "\" is not a source kind this build can open";
            return std::move(r);
        }
        // AN rtl_tcp SERVER, on this worker, is PATIENT whoever asked: the long header wait (a real server was measured sending its header 3.6 s after
        // accept, and each abandoned try makes the next one slower). Only the user's own pick also retries a REFUSAL (the real server refuses for a few
        // seconds while it lets go of its previous client); a try of the saved-radio series or an automatic reopen does not - the series is that
        // patience. Cancellable either way. (The start-up restore, on the window's thread, is the short one: openDeviceSync.)
        if (auto* tcp = dynamic_cast<cascade::source::RtlTcpSource*>(dev.get())) {
            tcp->setPatient(true);
            tcp->setRefusalRetry(!r.savedRadioRetry && !r.recovery);
            tcp->setCancelFlag(r.openCancel);
        }
        // A DRIVER IS TOLD THERE IS ANOTHER ROUTE before it opens: the native RTL-SDR driver leaves an E4000, which it has not proved on hardware, to the
        // SoapySDR the person chose (DeviceSource::setHasFallbackRoute).
        dev->setHasFallbackRoute(!r.fallbackSoapyArgs.empty());
        (void)cascade::usb::takeOpenedPlace();   // nothing left over from an earlier open on this thread (usb_host_place.hpp)
        if (!dev->open(r.args)) {
            r.cancelled = r.openCancel && r.openCancel->load();
            r.error = dev->lastError();
            // THE ONE FALLBACK, and it is a real dongle rather than a
            // hypothetical: a tuner the native RTL-SDR driver cannot identify,
            // or an E4000 it leaves to this route; it says so in as many words
            // (gui::nativeOpenShouldFallBack matches that sentence). A user
            // on one of those was reaching their radio perfectly well through
            // SoapySDR before this release, and the prefer-native rule must
            // not be what takes it away from them. So the Soapy args the
            // decision was made FROM are carried along and opened instead.
            if (!r.fallbackSoapyArgs.empty() &&
                cascade::gui::nativeOpenShouldFallBack(r.error)) {
                cascade::core::diagWarnf(
                    "source: the native %s driver refused this radio (%s); opening it "
                    "through SoapySDR instead",
                    r.kind.c_str(), r.error.c_str());
                cascade::core::radioreport::noteRecovery(r.kind, r.args, "start", "routefallback", r.error);   // (global(): safe from this worker)
                // Through makeDeviceSource like every other construction, so
                // "soapy" means one thing everywhere (and the test seam's
                // fake stands in here too).
                std::unique_ptr<cascade::source::DeviceSource> soapy = makeDeviceSource("soapy");
                if (soapy && soapy->open(r.fallbackSoapyArgs)) {
                    // The radio the user chose, under its native key, so its
                    // converter follows it onto the Soapy one.
                    r.fellBackFromKey = cascade::core::converterRadioKey(r.kind, r.args);
                    cascade::core::radioreport::noteRecovery("soapy", r.fallbackSoapyArgs, "ok", "routefallback");
                    {
                        // the native driver's own failure, with its sentence, for the GUI thread to file (finishDeviceOpen)
                        std::lock_guard<std::mutex> lk(g_fellBackMutex);
                        if (g_fellBack.size() < 16) { g_fellBack.push_back(FellBackNative{r.kind, r.args, r.error, r.requestRateHz, r.recovery, r.savedRadioRetry, r.openMs, r.startHeld}); }
                    }
                    r.startHeld = false;   // the held start was the native radio's, and goes with the native radio's failure above
                    r.kind = "soapy";
                    r.args = r.fallbackSoapyArgs;
                    r.error.clear();
                    dev = std::move(soapy);
                } else {
                    // Both refused it. The NATIVE reason is the one kept: it
                    // is the specific one ("this dongle's tuner is not one
                    // this driver supports yet"), and the Soapy failure that
                    // followed is a second symptom of the same radio.
                    return std::move(r);
                }
            } else {
                return std::move(r);  // r.dev stays null: the GUI thread reports it
            }
        }
        // which USB controller this radio hangs from, for its report row (after a fallback to SoapySDR it is still the same radio on the same port)
        dev->setUsbHostTicket(cascade::usb::takeOpenedPlace());
        // AN AIRSPY's REMEMBERED STATE FIRST (0.99.41): its decimation decides
        // which rates the request below is matched against.
        if (r.airspyAtOpen.has_value()) {
            if (cascade::source::AirspySource* air = cascade::gui::asAirspy(dev.get())) {
                cascade::gui::airspyApplySetting(*r.airspyAtOpen, *air);
            }
        }
        // A rate refusal is not fatal (the panel shows the actual readback
        // either way) but is surfaced - and so is a rate the driver coerced
        // on a call that succeeded.
        // a default nobody chose becomes a rate this radio has, before it is asked (no refusal to report, no coercion line)
        if (r.rateUnchosen) { r.requestRateHz = cascade::gui::rateWhenNobodyChose(r.kind, r.requestRateHz, dev->supportedSampleRatesHz()); }
        r.error = cascade::gui::applySourceRate(*dev, r.requestRateHz, r.error, /*explicitRequest=*/false, "open").sourceError;
        // AN RSP IS TUNED BEFORE ITS STREAM STARTS (0.99.36). The carry-across
        // tune below in finishDeviceOpen runs after setSource has started the
        // radio, so on an RSP it was a live sdrplay_api_Update milliseconds
        // after sdrplay_api_Init - and three field logs (0.95.0 and 0.96.2
        // RSP1A, 0.99.27 RSP1) show the service never answering exactly that
        // Update. Written here, while nothing streams, it is only the
        // parameter block and reaches the radio through Init; the later tune
        // then finds it already there and sends nothing (SdrPlaySource::
        // setCenterFrequencyHz). Why the service does not answer that early is
        // not known - there is no RSP on the bench - so this removes the call
        // rather than claiming to have explained it. The same order the
        // startup restore and the patch radios already use.
        // THROUGH THE CONVERTER (0.99.37): keepCenterHz is an AIR frequency;
        // launchDeviceOpen converted it for this radio as preTuneRadioHz.
        if (r.kind == "sdrplay" && r.preTuneRadioHz.has_value()) {
            (void) dev->setCenterFrequencyHz(*r.preTuneRadioHz);
        }
        // THE GAINS, HERE AND NOT ON THE ENGINE'S PASS (0.99.122): nothing else holds this radio yet, and a driver that takes seconds over one write holds only this
        // worker, under the same "slow radio" clock as the open.
        r.gains = writeOpenGains(*dev, r.kind, r.args, r.gainRequest);
        r.dev = std::move(dev);
        return std::move(r);
        };
        DeviceOpenResult done = openBody();
        done.openMs = static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - openBegan).count());
        return done;
    });
}

void Engine::pollSoapyRecovery() {
    // Cheap on every frame that matters: no device, or a live one, and this
    // is two loads. Every bounded --frames run takes the first return.
    //
    // SOAPY ONLY, THROUGH soapyView_, and deliberately so. What this repairs
    // is a VENDOR call that faulted on our own call frame and was absorbed by
    // the structured-exception guard, which SoapySource::deadReason() can
    // distinguish from a driver left wedged with one of our threads inside
    // it. A native driver has neither: its faults are returned, not raised,
    // and a native radio that has gone dead has done so for a reason its own
    // lastError() already states. Reopening one on a timer would be guessing.
    if (rx().soapyView_ == nullptr || !rx().soapyView_->deviceDead()) { return; }
    using DeadReason = cascade::source::SoapySource::DeadReason;
    const DeadReason reason = rx().soapyView_->deadReason();
    const double now = clockS();
    if (!cascade::gui::autoReopenDue(reason == DeadReason::VendorFault,
                                     reason == DeadReason::Abandoned, rx().deviceOpenPending_,
                                     soapyScanPending_, now, rx().soapyReopenAttemptSec_)) {
        return;
    }
    // Stamped BEFORE anything can fail, so a reopen that faults again (which
    // condemns its own device the same way) is held off for the minute
    // rather than tried again on the next frame.
    rx().soapyReopenAttemptSec_ = now;
    reopenAfterDriverFault();
}

// --- A USB RADIO THAT DROPPED AND CAME BACK --------------------------------------------------------------------------------------------------
//
void Engine::pollUsbDropReopen() {
    cascade::core::UsbDrop& d = rx().usbDrop_;
    // THE DROP, once for each source change: the installed radio of one of our USB drivers says its transport is gone.
    if (rx().device_ != nullptr && !rx().deviceOpenPending_ && d.handledGen != rx().sourceGen_.load() &&
        cascade::core::usbDropReopenKind(rx().sourceKind_) && rx().device_->deviceDead()) {
        noteUsbDrop();
    }
    if (!d.waiting) { return; }
    if (rx().deviceOpenPending_ || soapyScanPending_ || savedRadioHeldOff()) { return; }
    // STILL WAITING ON IT: the dead radio is still installed, or the generator stands in after an attempt that failed. Anything else was chosen.
    const bool onDeadRadio = rx().device_ != nullptr && rx().device_->deviceDead();
    const bool onStandIn = rx().device_ == nullptr && rx().sourceKind_ == "siggen";
    if (d.handledGen != rx().sourceGen_.load() || (!onDeadRadio && !onStandIn)) {
        d.waiting = false;
        return;
    }
    if (!d.arrived) { return; }
    bool listed = false;
    for (const cascade::source::NativeDeviceInfo& n : nativeDevices_) {
        if (n.driver == d.kind && n.args == d.args) { listed = true; }
    }
    if (!listed) { return; }
    const double now = retryClockS();
    if (d.history.heldOff(now)) { return; }   // waited out: the arrival stays marked
    d.arrived = false;                        // one attempt for each return
    d.history.note(now);
    launchUsbDropReopen();
}

void Engine::noteUsbDrop() {
    cascade::core::UsbDrop& d = rx().usbDrop_;
    const std::string who = rx().sourceKind_ + "|" + rx().deviceArgs_;
    if (d.historyFor != who) {
        d.history.clear();
        d.historyFor = who;
    }
    d.handledGen = rx().sourceGen_.load();
    d.waiting = false;
    d.arrived = false;
    // A RADIO THAT STOPPED SENDING SAMPLES AND IS STILL ON THE BUS (0.99.120, lane SH1). Its driver gave the stream up and latched it dead, but nothing came or
    // went on the bus, so Windows raises no arrival and the wait below would never end: the person had to pull the plug. One look at the bus tells the two
    // apart (scanNative never opens a device, usb_device.hpp rule 1): listed means it is opened again now, under the same hold-off and cap as a return.
    // The RTL-SDR driver has its own reopen with its own bound and it runs first; its dead radio is left to the arrival it has always waited for UNLESS the driver's
    // recovery ended on the stream (rtlSdrOwnRecoveryEnded): the radio may then still be listed, no arrival would come, and the look at the bus decides (0.99.121, UB1).
    d.stalled = false;
    if (rx().sourceKind_ != "rtlsdr" || cascade::core::rtlSdrOwnRecoveryEnded(rx().device_->faultedWhile())) {
        scanNative();
        for (const cascade::source::NativeDeviceInfo& n : nativeDevices_) {
            if (n.driver == rx().sourceKind_ && n.args == rx().deviceArgs_) { d.stalled = true; }
        }
    }
    if (d.history.exhausted(retryClockS())) {
        rx().sourceError_ = tr(d.stalled ? kUsbStallKeepsStopping : kUsbDropKeepsDropping);
        cascade::core::diagWarnf("source: the radio %s again after %d reopens inside %d minutes - it is left closed",
                                 d.stalled ? "stopped sending samples" : "dropped off USB", cascade::core::kUsbDropMaxReopens,
                                 static_cast<int>(cascade::core::kUsbDropWindowSec / 60.0));
        return;
    }
    snapshotUsbDrop();
    d.waiting = true;
    d.arrived = d.stalled;   // (it is listed: nothing more is to arrive; pollUsbDropReopen's hold-off and cap decide when)
}

void Engine::snapshotUsbDrop() {
    cascade::core::UsbDrop& d = rx().usbDrop_;
    d.kind = rx().sourceKind_;
    d.args = rx().deviceArgs_;
    d.label = rx().deviceModel_;
    d.row = sourceSel_;
    const double confirmedRateHz = rx().device_->sampleRateHz();
    d.rateHz = confirmedRateHz > 0.0 ? confirmedRateHz : kSoapyRateHz[kSoapyRateDefaultIndex];
    d.centreHz = carriedAirCentre();
    d.gainNames = rx().deviceGainNames_;
    d.gainsDb = rx().deviceGainsDb_;
    d.agc = rx().deviceAgc_;
    d.antenna = rx().deviceAntenna_;
    d.restart = (rx().pipeline_.running() || rx().pipeline_.faulted()) && !d.stopped;
}

void Engine::launchUsbDropReopen() {
    cascade::core::UsbDrop& d = rx().usbDrop_;
    // The dead radio still installed is read again first (the person may have pressed Stop since), then closed before it is opened: two device
    // lifetimes never overlap, as everywhere else. A recording is not carried across the gap.
    const bool closing = rx().device_ != nullptr;
    if (closing) { snapshotUsbDrop(); }
    DeviceOpenResult r;
    r.kind = d.kind;
    r.args = d.args;
    r.row = d.row;
    r.requestRateHz = d.rateHz;
    r.keepCenterHz = d.centreHz;
    r.recovery = true;
    r.usbDrop = true;
    r.usbStalled = d.stalled;
    r.recoveryGainNames = d.gainNames;
    r.recoveryGainsDb = d.gainsDb;
    r.recoveryAgc = d.agc;
    r.recoveryRestart = d.restart;
    r.closedRadio = cascade::gui::rememberedSourceAfterFailedOpen(d.kind, cfgSoapyArgs_, d.args, "", d.rateHz);
    r.closedLabel = d.label;
    if (closing) {
        endTakes(true, true, "the radio faulted", true);
        rx().device_ = nullptr;
        rx().soapyView_ = nullptr;
        rx().deviceArgs_.clear();
        rx().deviceModel_.clear();
        ++rx().sourceGen_;
        installSource(nullptr);
        rx().sourceKind_ = "siggen";
        applyConverterForSource();
        followInputRate();
    }
    rx().deviceAntenna_ = d.antenna;
    rx().sourceError_.clear();
    d.handledGen = rx().sourceGen_.load();
    cascade::core::diagLogf("source: the radio is back on USB - opening it again at %.0f S/s", d.rateHz);
    launchDeviceOpen(std::move(r), d.label);
}

void Engine::armSavedRadioArrival(cascade::core::health::RadioReason why) {
    // NOT THERE: "absent", or the "bind" sentence of a driver that cannot tell the two apart ("no HackRF found (is it plugged in, and bound to
    // WinUSB?)"). A radio that is there on the wrong driver is not among the usable rows, so an arrival opens nothing for it.
    if (why != cascade::core::health::RadioReason::Absent && why != cascade::core::health::RadioReason::Bind) { return; }
    // A RADIO THAT PLUGS IN: not an I/Q file or a sound card, and not a network address (its row is always listed; rtl_tcp has the timed tries).
    const std::string& kind = rx().restoreKeep_.kind;
    if (kind != "soapy" && !isNativeSourceKind(kind)) { return; }
    if (kind == kPlutoDriverKey || kind == kRtlTcpDriverKey) { return; }
    if (savedRadioListed()) { return; }   // it IS there: what failed is not an absence
    rx().savedRadioAwaited_ = true;
    rx().savedRadioArrived_ = false;
    cascade::core::diagLogf("source: the saved radio will be opened when it is plugged in");
}

bool Engine::savedRadioListed(bool acceptWaiting) const {
    const cascade::gui::RememberedSource& keep = rx().restoreKeep_;
    if (keep.kind == "soapy") {
        // The restore's own rule first: a dongle this product drives itself, by the saved serial. Then the SoapySDR row: the same arguments, or the
        // same driver and the same serial.
        if (cascade::gui::preferNativeFor("soapy", keep.soapyArgs, nativeDevices_)) { return true; }
        const std::string driver = cascade::source::argValue(keep.soapyArgs, "driver");
        const std::string serial = cascade::source::argValue(keep.soapyArgs, "serial");
        for (const cascade::source::SoapyDeviceInfo& d : soapyDevices_) {
            if (d.args == keep.soapyArgs) { return true; }
            if (!serial.empty() && cascade::source::argValue(d.args, "serial") == serial && cascade::source::argValue(d.args, "driver") == driver) { return true; }
        }
        return false;
    }
    int waiting = 0;
    for (const cascade::source::NativeDeviceInfo& d : nativeDevices_) {
        if (d.driver == keep.kind && d.args == keep.nativeArgs) { return true; }
        if (d.driver == "rx888" && d.label.rfind(cascade::source::kRx888WaitingLabel, 0) == 0) { ++waiting; }
    }
    // AN RX888 JUST PLUGGED IN IS A BOOTLOADER: its row has Cypress's serial, and the saved one is the running firmware's. Exactly one waiting radio stands
    // for a saved RX888; the driver sends the firmware and then accepts only the saved serial (source/rx888_source.cpp, resolveDevice).
    return acceptWaiting && keep.kind == "rx888" && waiting == 1 && !cascade::source::argValue(keep.nativeArgs, "serial").empty();
}

bool Engine::savedRadioHeldOff() const {
    return patchRunning_ || patchHandBackWaits_ || patchMainKeep_.valid || !patchRadios_.empty() || !patchRadioPending_.empty() ||
           airbandListening_ || airbandStartPending_;
}

void Engine::pollSavedRadioRetry() {
    pollUsbDropReopen();   // a radio that dropped during the session (each radio's pass comes through here)
    // A SAVED RADIO THAT WAS NOT PLUGGED IN, and a USB device has arrived since: opened once, when the lists show it (armSavedRadioArrival).
    if (rx().savedRadioAwaited_ && rx().savedRadioArrived_ && rx().device_ == nullptr && rx().sourceKind_ == "siggen" && !rx().deviceOpenPending_ &&
        !soapyScanPending_ && !savedRadioHeldOff() && savedRadioListed(/*acceptWaiting=*/true)) {
        rx().savedRadioAwaited_ = false;     // once a session
        rx().savedRadioRetryAttempts_ = 0;   // a radio that then answers "busy" is waited out from the beginning
        cascade::core::diagLogf("source: the saved radio has been plugged in - opening it");
        launchSavedRadioOpen(/*arrival=*/true, /*startHeld=*/false);
        return;
    }
    // Two loads on every pass that matters: nothing armed (every bounded run, and every session whose saved radio opened or failed any way
    // but BUSY) takes the first return.
    if (!rx().savedRadioRetryBusy_) { return; }
    // A RADIO KIND ONLY: the remembered source can also be an I/Q file or a sound card, which are not what this waits for.
    if (!rx().restoreKeep_.valid() || rx().restoreKeep_.kind == "file" || rx().restoreKeep_.kind == "soundcard" || rx().restoreKeep_.kind == "siggen") { return; }
    if (savedRadioHeldOff()) { return; }   // the series waits: a Patch or the Airband monitor has the radios
    const double now = retryClockS();
    if (!cascade::gui::savedRadioRetryDue(rx().restoreKeep_.valid(), rx().savedRadioRetryBusy_, rx().savedRadioRetryAttempts_, rx().device_ != nullptr,
                                          rx().deviceOpenPending_, soapyScanPending_, now, rx().savedRadioRetryLastFailSec_)) {
        return;
    }
    // Stamped BEFORE anything can fail, as pollSoapyRecovery does: the delay is counted from this try, and a try that never reaches the worker
    // is not repeated on the next pass.
    ++rx().savedRadioRetryAttempts_;
    rx().savedRadioRetryLastFailSec_ = now;
    cascade::core::diagLogf("source: trying the saved radio again (attempt %d of 4)", rx().savedRadioRetryAttempts_);
    // THE JOURNAL'S START WAITS FOR THE ANSWER when a busy-again answer would not be sent (finishDeviceOpen's midSeries rule: every try of an
    // rtl_tcp series, and the first three of a radio's).
    launchSavedRadioOpen(/*arrival=*/false, /*startHeld=*/rx().restoreKeep_.kind == "rtltcp" || rx().savedRadioRetryAttempts_ < 4);
}

void Engine::launchSavedRadioOpen(bool arrival, bool startHeld) {
    // THE REQUEST THE SOURCE LIST WOULD HAVE MADE for this radio (selectSource), and the restore's own prefer-native rule: a config that says
    // SoapySDR for a dongle this product drives itself opens natively, falling back to the Soapy args only if the native driver refuses the tuner.
    DeviceOpenResult req;
    req.kind = rx().restoreKeep_.kind;
    req.args = (req.kind == "soapy") ? rx().restoreKeep_.soapyArgs : rx().restoreKeep_.nativeArgs;
    if (req.kind == "soapy") {
        if (const std::optional<cascade::source::NativeDeviceInfo> nat = cascade::gui::preferNativeFor("soapy", req.args, nativeDevices_)) {
            req.fallbackSoapyArgs = req.args;
            req.kind = nat->driver;
            req.args = nat->args;
        }
    }
    req.requestRateHz = rx().restoreKeep_.sampleRateHz > 0.0 ? rx().restoreKeep_.sampleRateHz : kSoapyRateHz[kSoapyRateDefaultIndex];
    req.rateUnchosen = !(rx().restoreKeep_.sampleRateHz > 0.0);
    // The combo row of this radio when this machine still lists it, as the restore finds it; -1 otherwise (the preview then names the live source).
    req.row = -1;
    if (req.kind != "soapy") {
        for (std::size_t i = 0; i < nativeDevices_.size(); ++i) {
            if (nativeDevices_[i].args == req.args) { req.row = kNativeRowBase + static_cast<int>(i); }
        }
    } else {
        for (std::size_t i = 0; i < soapyDevices_.size(); ++i) {
            if (soapyDevices_[i].args == req.args) { req.row = soapyRowBase() + static_cast<int>(i); }
        }
    }
    // The generator has been running since start-up and carries the saved frequency (applyConfig set it), so it is what the radio is told.
    req.keepCenterHz = carriedAirCentre();
    req.savedRadioRetry = true;
    req.savedArrival = arrival;
    req.startHeld = startHeld;
    // AN ADDED RADIO'S CLAIM ON THE DEVICE went when its restore failed (pumpExtraReceivers); it is on the ledger's books again from this open.
    if (scopedSlot() != 0u) { rx().claimedKey_ = cascade::core::patch::makeDeviceKey(req.kind, req.args); }
    launchDeviceOpen(std::move(req), rx().restoreKeepLabel_);
}

void Engine::reopenAfterDriverFault() {
    // What pollSoapyRecovery decided is due. Everything below reads the dead
    // radio through device_ - the same object as soapyView_ whenever that
    // gate let it through - so the reopen itself is DeviceSource work and a
    // test can drive it with a device of its own (AppWindowTestAccess).
    if (rx().device_ == nullptr) { return; }
    // THE DRIVER FAULTED AND THE RADIO IS BEING REOPENED BY ITSELF: counted, once
    // a session (at most once a minute, by itself, for as long as the driver keeps
    // faulting). Nothing of the fault - the driver's words, the radio - is kept.
    cascade::core::health::noteRecovered(cascade::core::health::Recovered::Reopen);

    // EVERYTHING THE REOPEN NEEDS IS READ FROM THE DEAD SOURCE FIRST. Its
    // mirrors survive the fault on purpose (a rate or a retune that faulted
    // leaves the last CONFIRMED readback in place, never the request), and
    // the close below is what clears them.
    DeviceOpenResult r;
    r.kind = "soapy";
    r.args = rx().deviceArgs_;
    r.row = sourceSel_;
    const double confirmedRateHz = rx().device_->sampleRateHz();
    r.requestRateHz = confirmedRateHz > 0.0 ? confirmedRateHz
                                            : kSoapyRateHz[kSoapyRateDefaultIndex];
    // Through the pipeline, not the Soapy object: the device IS the active
    // source here, and only the pipeline's view speaks the AIR frequency the
    // reopen carries across (the same one it will be sent through again) -
    // which may be below 0 Hz on the air and is still a frequency.
    r.keepCenterHz = carriedAirCentre();
    r.recovery = true;
    r.recoveryGainNames = rx().deviceGainNames_;
    r.recoveryGainsDb = rx().deviceGainsDb_;
    r.recoveryAgc = rx().deviceAgc_;
    // Running, or faulted - the pipeline's latch is raised only by its own
    // source thread, which exists only while the receiver runs, so a latched
    // fault is proof it was running when the driver went.
    r.recoveryRestart = rx().pipeline_.running() || rx().pipeline_.faulted();
    std::string what = rx().device_->faultedWhile();
    if (what.empty()) { what = "a driver call"; }
    std::string label = rx().pipeline_.activeSource().name();
    const std::size_t colon = label.rfind(": ");
    if (colon != std::string::npos) { label = label.substr(colon + 2); }
    cascade::core::diagLogf("source: the driver faulted while %s; reopening %s at %.0f S/s",
                            what.c_str(), cascade::core::sanitiseDevice(r.args).c_str(),
                            r.requestRateHz);
    // Remembered if the reopen fails (0.99.36), so the exit save does not
    // write the generator over a radio that only needed a restart.
    r.closedRadio = cascade::gui::rememberedSourceAfterFailedOpen(
        rx().sourceKind_, cfgSoapyArgs_, cfgNativeArgs_, "", r.requestRateHz);
    r.closedLabel = rx().deviceModel_;

    // CLOSE THE DEAD RADIO BEFORE OPENING IT AGAIN - the same order as
    // selectSource (adjudicated fix #3 for the 0.62.0 field crashes: two
    // device lifetimes must not overlap in one process's libusb). The close
    // makes no driver call at all - the dead-device policy drops a faulted
    // handle without closeStream or unmake - so what this costs is the
    // generator running until the open resolves, exactly as a device switch
    // costs it. WHAT THE REOPEN THEN REACHES: SoapySDR's factory keeps every
    // made device in a table keyed by its enumerated args and hands the SAME
    // object back for the same args (lib/Factory.cpp, getDeviceFromTable),
    // and the abandoned device was never unmade, so Device::make answers
    // from the table without running the vendor's find at all - no probe, no
    // dongle reset, and the driver's own object is asked to set up a fresh
    // stream. Whether it can is the driver's answer to give: it is made
    // under the same guard as every open, and a fault or a refusal there is
    // the ordinary failed open, reported the ordinary way.
    //
    // BOTH TAKES END FIRST. The reopen restarts the receiver on its own, and
    // a recording carried across it would splice the stretch before the
    // fault onto whatever the reopened radio hears, with a gap in between
    // that the file cannot show. endTakesOnFault has usually done this
    // already, on the frame the pipeline's latch rose; this is for a radio
    // declared dead without the pipeline's source thread raising it.
    endTakes(true, true, "the radio faulted", true);
    rx().device_ = nullptr;
    rx().soapyView_ = nullptr;
    rx().deviceArgs_.clear();
    rx().deviceModel_.clear();
    ++rx().sourceGen_;
    installSource(nullptr);
    rx().sourceKind_ = "siggen";
    applyConverterForSource();
    followInputRate();
    launchDeviceOpen(std::move(r), label);
}

void Engine::openPlutoFromBox() {
    // The row's args are re-derived from the box here rather than read out
    // of nativeDevices_, because the user may have typed since the list was
    // built. What the Open key submits (SELECT_SOURCE "open-pluto:<args>");
    // kept as a member so the converter test can press it.
    openPlutoAt(std::string("uri=") + plutoUri_);
}

void Engine::openPlutoAt(const std::string& args) {
    rx().sourceError_.clear();
    // Through the SAME worker-thread open every other radio uses, so a board
    // that is not there spends its connect bound off the GUI thread and the
    // window keeps drawing.
    const std::string uri = (args.rfind("uri=", 0) == 0) ? args.substr(4) : args;
    // REMEMBERED HERE (engine/stage3b-pre fields-to-commands round 2): the
    // window used to write plutoUri_ in place, keystroke by keystroke; now it
    // edits a draft of its own and this is where the attempted address
    // becomes the persisted one - exactly what the direct write achieved,
    // just moved to the one moment that matters (an attempt), not every
    // keystroke. openPlutoFromBox() (the converter test's own call) already
    // built `args` FROM plutoUri_, so this is a harmless self-assignment
    // there.
    cascade::core::formatUtf8(plutoUri_, sizeof(plutoUri_), "%s", uri.c_str());
    // The frequency to carry, read BEFORE the close below: after it the
    // generator is what answers.
    const std::optional<double> keepCenterHz = carriedAirCentre();
    DeviceOpenResult req;
    if (rx().device_ != nullptr) {
        // Carried with the request, as selectSource does (0.99.36).
        req.closedRadio = cascade::gui::rememberedSourceAfterFailedOpen(
            rx().sourceKind_, cfgSoapyArgs_, cfgNativeArgs_, "",
            rx().pipeline_.activeSource().sampleRateHz());
        req.closedLabel = rx().deviceModel_;
        cascade::core::diagLogf("source: closing %s before opening the ADALM-Pluto",
                                rx().deviceModel_.c_str());
        rx().device_ = nullptr;
        rx().soapyView_ = nullptr;
        rx().deviceArgs_.clear();
        rx().deviceModel_.clear();
        ++rx().sourceGen_;
        installSource(nullptr);
        rx().sourceKind_ = "siggen";
        applyConverterForSource();
        followInputRate();
    }
    req.kind = kPlutoDriverKey;
    req.args = args;
    req.row = sourceSel_;
    req.requestRateHz = kSoapyRateHz[kSoapyRateDefaultIndex];
    req.rateUnchosen = true;
    req.keepCenterHz = keepCenterHz;
    launchDeviceOpen(std::move(req), "ADALM-Pluto at " + uri);
}

void Engine::openRtlTcpFromBox() { openRtlTcpAt(std::string("rtltcp=") + rtlTcpAddr_); }

void Engine::openRtlTcpAt(const std::string& args) {
    rx().sourceError_.clear();
    // The Pluto's recipe, step for step (see openPlutoAt): the args name the address typed, the air frequency is read before the close, and
    // the open runs on the worker so a server that is not there spends its connect bound off the thread that must not wait.
    const std::string addr = (args.rfind("rtltcp=", 0) == 0) ? args.substr(7) : args;
    // PRESSING OPEN AGAIN WHILE AN OPEN IS PENDING (a wrong port, then the correction) is the natural thing to do, and it must not stop the engine's
    // control thread: launchDeviceOpen below cancels the first open and sets it aside without waiting for its worker (retirePendingOpen).
    cascade::core::formatUtf8(rtlTcpAddr_, sizeof(rtlTcpAddr_), "%s", addr.c_str());
    const std::optional<double> keepCenterHz = carriedAirCentre();
    DeviceOpenResult req;
    if (rx().device_ != nullptr) {
        req.closedRadio = cascade::gui::rememberedSourceAfterFailedOpen(
            rx().sourceKind_, cfgSoapyArgs_, cfgNativeArgs_, "",
            rx().pipeline_.activeSource().sampleRateHz());
        req.closedLabel = rx().deviceModel_;
        // The model, never the address: this line goes in the report.
        cascade::core::diagLogf("source: closing %s before opening the rtl_tcp server",
                                rx().deviceModel_.c_str());
        rx().device_ = nullptr;
        rx().soapyView_ = nullptr;
        rx().deviceArgs_.clear();
        rx().deviceModel_.clear();
        ++rx().sourceGen_;
        installSource(nullptr);
        rx().sourceKind_ = "siggen";
        applyConverterForSource();
        followInputRate();
    }
    req.kind = kRtlTcpDriverKey;
    req.args = std::string("rtltcp=") + addr;
    req.row = sourceSel_;
    req.requestRateHz = kSoapyRateHz[kSoapyRateDefaultIndex];
    req.rateUnchosen = true;
    req.keepCenterHz = keepCenterHz;
    launchDeviceOpen(std::move(req), "rtl_tcp server at " + addr);
}

// A KiwiSDR receiver as this radio's source (SELECT_SOURCE "open-kiwisdr:<host>[:<port>]"; the address is validated HERE, before anything is closed, so a typo can never
// take a live radio away). The rtl_tcp recipe: the open blocks (connect, the opening commands, the receiver's first word) and runs on the worker.
void Engine::openKiwiAt(const std::string& args) {
    rx().sourceError_.clear();
    const std::string addr = (args.rfind("kiwisdr=", 0) == 0) ? args.substr(8) : args;
    cascade::source::KiwiSdrSource::Address parsed;
    std::string why;
    if (!cascade::source::KiwiSdrSource::parseArgs(addr, parsed, why)) {
        rx().sourceError_ = why;
        return;
    }
    const std::optional<double> keepCenterHz = carriedAirCentre();
    DeviceOpenResult req;
    if (rx().device_ != nullptr) {
        req.closedRadio = cascade::gui::rememberedSourceAfterFailedOpen(
            rx().sourceKind_, cfgSoapyArgs_, cfgNativeArgs_, "",
            rx().pipeline_.activeSource().sampleRateHz());
        req.closedLabel = rx().deviceModel_;
        // The model, never the address: this line goes in the report.
        cascade::core::diagLogf("source: closing %s before opening the KiwiSDR receiver", rx().deviceModel_.c_str());
        rx().device_ = nullptr;
        rx().soapyView_ = nullptr;
        rx().deviceArgs_.clear();
        rx().deviceModel_.clear();
        ++rx().sourceGen_;
        installSource(nullptr);
        rx().sourceKind_ = "siggen";
        applyConverterForSource();
        followInputRate();
    }
    req.kind = kKiwiSdrDriverKey;
    req.args = std::string("kiwisdr=") + parsed.host + ":" + std::to_string(parsed.port);
    req.row = sourceSel_;
    req.requestRateHz = 12000.0;
    req.keepCenterHz = keepCenterHz;
    launchDeviceOpen(std::move(req), "KiwiSDR receiver at " + parsed.host);
}

// THE KIWISDR'S OWN RULES FOR A RADIO (kiwisdr_source.hpp): its demodulator stays RAW (the receiver sends audio), the mode the user picks is the receiver's,
// the VFO offset is 0 (the receiver tunes itself), and the local channel filter is left fully open (the receiver applies the passband).
bool Engine::radioIsKiwi() const { return rx().sourceKind_ == kKiwiSdrDriverKey && dynamic_cast<cascade::source::KiwiSdrSource*>(rx().device_) != nullptr; }

void Engine::applyChannelBandwidth() {
    // 24 kHz is far above the audio's 6 kHz: the pipeline clamps it to 0.9 of the channel rate, which passes all of it.
    rx().pipeline_.setVfoBandwidthHz(radioIsKiwi() ? 24000.0 : rx().vfoBandwidthHz_);
}

void Engine::adoptKiwiRadio() {
    if (!radioIsKiwi()) { return; }
    int idx = rx().modeIndex_;
    if (idx < 0 || idx >= 8 || cascade::source::KiwiSdrSource::serverModeFor(static_cast<int>(kModeMap[idx])).word[0] == '\0') { idx = 2; }   // a mode the receiver has no word for: AM
    commitModeIndex(idx);
    rx().pipeline_.setVfoOffsetHz(0.0);
    applyChannelBandwidth();
}

void Engine::selectSource(int idx, std::optional<double> carryAirHz) {
    // RE-CLICK ON THE CURRENT ROW: a no-op - unless the radio installed there
    // has DIED (unplugged, or a driver fault the receiver latched), when the
    // screen says "Reconnect it and pick the source again" and picking it
    // must do exactly that: close the dead radio and open it again (0.99.36,
    // the 0c59853 review; gui::pickOpensRow). Every family, not only an RSP.
    // A SOUND CARD that has stopped is the same promise, on its own row (it
    // is never device_): the row picked again opens the card again.
    const bool installedCardDead = installedSoundCardDead();
    // A source that has LATCHED A FAULT counts as dead whether or not the pipeline was running to notice it (a stop that landed inside a re-open leaves a
    // radio faulted with nothing polling it): picking its row again opens it afresh, for every family.
    const bool installedDead =
        (rx().device_ != nullptr && (rx().pipeline_.faulted() || rx().device_->deviceDead() || rx().device_->faulted())) || installedCardDead;
    if (!cascade::gui::pickOpensRow(idx, sourceSel_, installedDead)) { return; }

    // BUSY CHECK ON EVERY ROW, not just the device rows (adjudicated fix #4
    // for the 0.62.0 field crashes: selectSource(0) and the web route lacked
    // the check the idx>=2 path had). While a device open is resolving on its
    // worker, no source switch of any kind is accepted — switching to the
    // generator mid-open used to strand the resolving device for a stale-drop
    // teardown, and the combo's busy label already tells the user why the
    // click did nothing.
    if (rx().deviceOpenPending_) {
        // A PENDING NETWORK OPEN IS CANCELLED, NOT WAITED FOR (rtl_tcp): its connect and header waits look at the flag every ~50 ms, so the
        // worker is back within a fraction of a second and the pick goes ahead. A mistyped server address no longer locks the source list.
        if (!cancelPendingNetworkOpen()) { return; }
        if (rx().deviceOpenPending_) { return; }
    }
    rx().sourceError_.clear();
    // THE USER CHOSE A SOURCE, so a saved radio that was only busy is no longer what the session is waiting for (0.99.92). restoreKeep_ stays
    // for the exit save; a failed pick must not be followed by a retry of the radio they left.
    cancelSavedRadioRetry();

    if (idx == 0) {
        // A DELIBERATE CHOICE OF THE GENERATOR STILL OVERWRITES THE SAVED
        // RADIO. The remembered-source rule holds a radio a RESTORE could not
        // open; a user picking this row is saying they want the generator, and
        // the config has to be able to say so too. Cleared here rather than in
        // sourceToSave because only this side knows the difference between
        // "the generator stood in" and "the generator was chosen".
        rx().restoreKeep_ = cascade::gui::RememberedSource{};
        rx().restoreKeepLabel_.clear();

        // Built-in generator: null restores it, and it cannot fail.
        rx().device_ = nullptr;  // before setSource destroys a live device
        rx().soapyView_ = nullptr;
        rx().deviceArgs_.clear();
        rx().deviceModel_.clear();
        ++rx().sourceGen_;  // a device open still in flight is now stale
        installSource(nullptr);
        rx().sourceKind_ = "siggen";
        applyConverterForSource();
        sourceSel_ = 0;
        followInputRate();  // back to the generator's fixed 2 MS/s
        cascade::core::diagLogf("source: switched to the built-in generator");
        return;
    }
    if (idx == 1) {
        // Show the path controls only; the switch happens on a successful
        // Open (see drawSourceSection) so a typo can never kill a live source.
        sourceSel_ = 1;
        return;
    }
    if (idx == kSoundCardRow) {
        // The same for the sound card: its controls, and the list of inputs
        // asked for on a worker the first time. Nothing opens until Open -
        // EXCEPT the installed card when it has died: picking its row again
        // reopens it exactly as it was running (soundCardLive_), the same
        // as picking a dead radio's row (gui::pickOpensRow). A card that
        // was taken by another program, or stalled, can come back this way;
        // one that was unplugged usually cannot until FoxSDR restarts
        // (PortAudio lists inputs once per session - the card's own fault
        // sentence says so), and the open's failure is then said as any
        // other. The dead card is released first (launchSoundCardOpen, same
        // card) and not waited for, and tried once (its settings are the
        // ones it ran with). ON LINUX it is not reopened at all: an ALSA
        // entry opens by card number, which another card plugged in since
        // may now have, so launchSoundCardOpen refuses with the restart
        // sentence instead (gui::soundCardDeadReopenNeedsRestart).
        sourceSel_ = kSoundCardRow;
        if (installedCardDead) {
            cascade::core::diagLogf("source: reopening the sound card (%s), which had stopped",
                                    cascade::source::loggableSoundCardDescription(soundCardLive_).c_str());
            soundCard_ = soundCardLive_;
            launchSoundCardOpen(false, soundCardLive_);
            return;
        }
        if (!soundCardListed_) { scanSoundCards(); }
        return;
    }

    // WHICH FAMILY THE ROW BELONGS TO. Native rows come first (see rowLabel);
    // anything past them is a SoapySDR device.
    std::string kind;
    std::string args;
    std::string label;
    std::string fallbackSoapyArgs;
    if (idx < soapyRowBase()) {
        const std::size_t n = static_cast<std::size_t>(idx - kNativeRowBase);
        if (n >= nativeDevices_.size()) { return; }  // stale row; next frame redraws
        kind = nativeDevices_[n].driver;
        args = nativeDevices_[n].args;
        label = nativeDevices_[n].label;
        // THE PLUTO ROW SELECTS AND DOES NOT CONNECT, exactly as the IQ file
        // row selects and does not open. Every other row in this list is a
        // radio that was FOUND, so choosing it can only succeed or fail
        // quickly; this one is an address that has never been contacted, and
        // opening it on selection would spend the driver's connect bound in
        // front of a user who was only reading the list. The address box and
        // the Open key appear instead (see drawSourceSection), and the
        // pipeline keeps whatever is installed until Open succeeds.
        if (kind == kPlutoDriverKey || kind == kRtlTcpDriverKey) {
            sourceSel_ = idx;
            return;
        }
    } else {
        const std::size_t d = static_cast<std::size_t>(idx - soapyRowBase());
        if (d >= soapyDevices_.size()) { return; }  // stale row; next frame redraws
        if (soapyScanPending_) { return; }  // one at a time (open is checked above)
        kind = "soapy";
        args = soapyDevices_[d].args;
        label = soapyDevices_[d].label;
        // PICKING THE SOAPY ROW FOR A DONGLE WE DRIVE OURSELVES OPENS IT
        // NATIVELY. Two rows can name one physical radio - SoapyRTLSDR's and
        // ours - and choosing a radio should not also be choosing which of
        // two code paths reaches it. The user gets the one this product can
        // be held responsible for, and the log says the swap happened.
        if (const std::optional<cascade::source::NativeDeviceInfo> nat =
                cascade::gui::preferNativeFor("soapy", args, nativeDevices_)) {
            cascade::core::diagLogf(
                "source: opening %s natively (was SoapySDR %s)",
                modelFromNativeLabel(nat->label).c_str(),
                cascade::core::sanitiseDevice(args).c_str());
            fallbackSoapyArgs = args;
            kind = nat->driver;
            args = nat->args;
            label = nat->label + " (native)";
        }
    }
    // The open runs on a worker: Device::make() is the multi-second, USB-bus
    // -walking call that used to freeze the GUI here, and a native open is a
    // full demodulator and tuner initialisation. sourceSel_ is left alone
    // until it resolves; on failure finishDeviceOpen settles the combo on
    // whatever is actually installed.
    const double rate = kSoapyRateHz[kSoapyRateDefaultIndex];
    // Read the tuned frequency NOW: the old source is closed below. A device
    // that has never been tuned has nothing to carry (carriedAirCentre); a
    // caller that knows better - the patch page handing a radio back - says
    // what to carry instead.
    const std::optional<double> keepCenterHz =
        carryAirHz.has_value() ? carryAirHz : carriedAirCentre();

    // CLOSE THE OLD RADIO BEFORE OPENING THE NEW ONE (adjudicated fix #3 for
    // the 0.62.0 field crashes). The previous flow opened the new device on
    // the worker while the old one was still open and streaming, then unmade
    // the old one afterwards — two device lifetimes overlapping in one
    // process's libusb, which is the lifecycle overlap fingerprinted as the
    // corrupting event. Now: quiesce and destroy the old device HERE, on this
    // thread, with the source thread joined (setSource does both), and only
    // then let the worker call Device::make. The cost is honest: if the new
    // device fails to open, the receiver is on the generator with the reason
    // shown, not silently back on a radio it had to close to try.
    //
    // ...AND THE CLOSED RADIO IS CARRIED WITH THE REQUEST (0.99.36), exactly
    // as the exit save would have named it, so a failed open leaves the
    // config naming the radio that worked instead of the generator.
    cascade::gui::RememberedSource closedRadio;
    std::string closedLabel;
    if (rx().device_ != nullptr) {
        closedRadio = cascade::gui::rememberedSourceAfterFailedOpen(
            rx().sourceKind_, cfgSoapyArgs_, cfgNativeArgs_, "", rx().pipeline_.activeSource().sampleRateHz());
        closedLabel = rx().deviceModel_;
        cascade::core::diagLogf("source: closing %s before opening another device",
                                rx().deviceModel_.c_str());
        rx().device_ = nullptr;
        rx().soapyView_ = nullptr;
        rx().deviceArgs_.clear();
        rx().deviceModel_.clear();
        ++rx().sourceGen_;
        installSource(nullptr);
        rx().sourceKind_ = "siggen";
        applyConverterForSource();
        // The DSP chain must follow the source that is actually installed —
        // if the open below fails, the generator would otherwise keep running
        // at the closed radio's rate.
        followInputRate();
    }
    DeviceOpenResult req;
    req.kind = kind;
    req.args = args;
    req.fallbackSoapyArgs = fallbackSoapyArgs;
    req.row = idx;
    req.requestRateHz = rate;
    req.rateUnchosen = true;   // a pick from the list names no rate
    req.keepCenterHz = keepCenterHz;
    req.closedRadio = std::move(closedRadio);
    req.closedLabel = std::move(closedLabel);
    launchDeviceOpen(std::move(req), label);
}

std::unique_ptr<cascade::source::DeviceSource> Engine::makeDeviceSource(
    const std::string& kind) {
    // ONE PLACE DECIDES WHAT A KIND NAME MEANS. The worker thread, the
    // synchronous config restore and the prefer-native fallback all construct
    // drivers, and three copies of this switch would be three chances for
    // "rtlsdr" to mean something different in one of them.
    if (testHooks_.makeDevice != nullptr) { return testHooks_.makeDevice(kind); }
    if (kind == "rtlsdr") { return std::make_unique<cascade::source::RtlSdrSource>(); }
    // Reached only from the patch page's radios: the Source section opens a
    // sound card through its own worker (app_window_soundcard.cpp).
    if (kind == "soundcard") { return std::make_unique<cascade::source::SoundCardSource>(); }
    if (kind == "hackrf") { return std::make_unique<cascade::source::HackRfSource>(); }
    if (kind == "airspy") { return std::make_unique<cascade::source::AirspySource>(); }
    if (kind == "hydrasdr") { return std::make_unique<cascade::source::HydraSdrSource>(); }
    if (kind == "airspyhf") { return std::make_unique<cascade::source::AirspyHfSource>(); }
    if (kind == "sdrplay") { return std::make_unique<cascade::source::SdrPlaySource>(); }
    if (kind == "mirisdr") { return std::make_unique<cascade::source::MiriSdrSource>(); }
    if (kind == "rx888") { return std::make_unique<cascade::source::Rx888Source>(); }
    if (kind == "aor") { return std::make_unique<cascade::source::AorSource>(); }
    if (kind == kPlutoDriverKey) { return std::make_unique<cascade::source::PlutoSource>(); }
    if (kind == kRtlTcpDriverKey) { return std::make_unique<cascade::source::RtlTcpSource>(); }
    if (kind == kKiwiSdrDriverKey) { return std::make_unique<cascade::source::KiwiSdrSource>(); }
    if (kind == kRawIqDriverKey) { return std::make_unique<cascade::source::RawIqNetSource>(); }
    // wire-b begin: the lane's source table (wire_b_sources.cpp)
    if (const wireb::SourceKind* wb = wireb::findSourceByKey(kind)) { return wb->make(); }
    // wire-b end
    if (kind == "soapy") { return std::make_unique<cascade::source::SoapySource>(); }
    return nullptr;
}

namespace {

// AN SDRPLAY RSP IS NEVER "PLUGGED IN BUT NOT BOUND TO WINUSB" (0.99.119). Three RSP ids are also in the Mirics driver's table, so the walk found an RSP on SDRplay's
// own driver "not on WinUSB", and the sentence both windows build from that list told its owner to replace the driver with Zadig - which takes the radio away from the
// SDRplay API and from every program that uses it. The radio setup check says what to do for these ids (install the SDRplay API) and so does the Source section's
// SDRplay note; its table says which ids they are. 1df7:2500 is also the Mirics reference design and the id cannot tell the two apart, so it is left out too.
std::vector<cascade::usb::UsbDeviceInfo> withoutSdrPlayRadios(std::vector<cascade::usb::UsbDeviceInfo> unbound) {
    namespace rs = cascade::core::radiosetup;
    std::erase_if(unbound, [](const cascade::usb::UsbDeviceInfo& u) {
        const rs::KnownDevice* d = rs::findKnownDevice(u.vid, u.pid);
        return d != nullptr && std::string_view(d->family) == rs::kFamilySdrPlay;
    });
    return unbound;
}

}  // namespace

void Engine::scanNative(bool waitForSdrPlay) {
    // SAID, once per walk, so a log shows when the native radios were listed -
    // and tests/test_main_view that showing the patch view lists none.
    cascade::core::diagLogf("source: listing native radios");
    // NO GATE, and that is the whole point of having our own transport. All
    // seven USB enumerations read SetupAPI device properties and
    // never open a device, never send a transfer, never reset anything -
    // usb_device.hpp rule 1, which exists precisely because the SoapySDR
    // vendor probe breaks it and killed a running capture doing so (the
    // 0.90.0 field report behind gui::deviceScanAllowed). So this runs on the
    // GUI thread, inline, whenever the list might be stale, including while a
    // radio of ours is streaming.
    //
    // ...AND THE SELECTION FOLLOWS THE RADIO, NOT THE INDEX (0.99.36). The
    // combo's selection is a row number, and this rebuilds the rows; one
    // that appears or vanishes moves every row after it. Keyed now, found
    // again at the end.
    const std::vector<cascade::gui::SourceRowKey> rowsBefore = sourceRowKeys();
    if (testHooks_.nativeScanDetail != nullptr) {
        // The test's whole walk (API 0.3 8.10): the rows AND what a real walk leaves beside them - the unbound
        // dongles, the SDRplay API's advice and where it looked, whether an API row was found - so the sentences
        // the Source section builds from them are reachable with no USB walk and no SDRplay install. No Pluto row
        // is added: the test lists one when it wants one.
        NativeScanResult walk;
        testHooks_.nativeScanDetail(walk);
        nativeDevices_ = std::move(walk.devices);
        appendNetworkRadioRows();   // lane F2
        nativeRowLabels_.clear();
        for (const cascade::source::NativeDeviceInfo& d : nativeDevices_) {
            nativeRowLabels_.push_back(d.label);
        }
        nativeUnbound_ = withoutSdrPlayRadios(std::move(walk.unbound));
        scanVmwareHold(/*real=*/false);
        sdrPlayAdvice_ = std::move(walk.sdrPlayAdvice);
        sdrPlayApiDetail_ = std::move(walk.sdrPlayApiDetail);
        sdrPlayRowsFound_ = walk.sdrPlayRowsFound;
        applyOneRadioRows();
        followSourceRowAfterRescan(rowsBefore);
        radioReportsScanLanded(/*native=*/true, /*soapy=*/false);
        return;
    }
    if (testHooks_.nativeScan != nullptr) {
        // The test's list stands in for the USB walk (see testHooks_): no
        // enumeration of any kind runs, and nothing is reported unbound. The
        // selection is followed exactly as after a real scan, so a test can
        // move rows under it.
        nativeDevices_ = testHooks_.nativeScan();
        if (testHooks_.sdrPlayList != nullptr) {
            for (cascade::source::NativeDeviceInfo& d : sdrPlayRowsForScan(waitForSdrPlay)) { nativeDevices_.push_back(std::move(d)); }
        }
        // Published like a real scan's, so a test that drives the Soapy
        // Mirics rule through the window sees the rows it listed.
        cascade::source::sdrPlayPublishNativeRows(nativeDevices_);
        appendNetworkRadioRows();   // lane F2
        nativeRowLabels_.clear();
        for (const cascade::source::NativeDeviceInfo& d : nativeDevices_) {
            nativeRowLabels_.push_back(d.label);
        }
        nativeUnbound_.clear();
        scanVmwareHold(/*real=*/false);
        dropRefusedMiricsSoapyRows();
        applyOneRadioRows();
        followSourceRowAfterRescan(rowsBefore);
        radioReportsScanLanded(/*native=*/true, /*soapy=*/false);
        return;
    }
    // THE SEVEN USB WALKS BELOW AND THE UNBOUND ONE FURTHER DOWN ARE LOOKED AT THROUGH A BOUND (usb/bounded_enumeration.hpp, kScanUsbWait): a walk Windows does not answer in time
    // is given up on, the rows are built from what the last look found, and pumpLateUsbWalk lists again when it answers. (0.99.120 field reports: this thread 5 s inside SetupAPI.)
    cascade::usb::EnumerationBound usbBound(scanUsbWait_);
    struct LateNote {
        const cascade::usb::EnumerationBound& b;
        ~LateNote() {
            if (b.late()) {
                cascade::core::diagWarnf("source: the USB listing did not answer in time (Windows may be busy with a device); showing the radios the last look found until it does");
            }
        }
    } lateNote{usbBound};
    nativeDevices_ = cascade::source::enumerateRtlSdr();
    for (cascade::source::NativeDeviceInfo& d : cascade::source::enumerateHackRf()) {
        nativeDevices_.push_back(std::move(d));
    }
    for (cascade::source::NativeDeviceInfo& d : cascade::source::enumerateAirspy()) {
        nativeDevices_.push_back(std::move(d));
    }
    for (cascade::source::NativeDeviceInfo& d : cascade::source::enumerateHydraSdr()) {
        nativeDevices_.push_back(std::move(d));
    }
    for (cascade::source::NativeDeviceInfo& d : cascade::source::enumerateAirspyHf()) {
        nativeDevices_.push_back(std::move(d));
    }
    for (cascade::source::NativeDeviceInfo& d : cascade::source::enumerateMiriSdr()) {
        nativeDevices_.push_back(std::move(d));
    }
    // BOTH RX888 IDENTITIES, and the bootloader is listed rather than hidden.
    // Out of a power cycle an RX888 has no firmware and is a Cypress
    // bootloader with no bulk endpoint at all; its row says so ("needs
    // firmware, will load on open") and opening it uploads the image. Hiding
    // it would leave a plugged-in radio missing from the list with nothing
    // anywhere saying why - the same failure the unbound-device sentence
    // below exists to stop.
    for (cascade::source::NativeDeviceInfo& d : cascade::source::enumerateRx888()) {
        nativeDevices_.push_back(std::move(d));
    }
    // AOR DIGITAL-I/Q INTERFACES (08D0:A001). Listed from the bus alone, like
    // every row above: the control serial port is paired - by asking the
    // receiver VR - only when the row is OPENED, never here (rule 1, and a
    // scan that wrote to serial ports would be writing to whatever else is on
    // an FTDI cable).
    for (cascade::source::NativeDeviceInfo& d : cascade::source::enumerateAor()) {
        nativeDevices_.push_back(std::move(d));
    }
    // THE ONE ENUMERATION THAT IS NOT A USB WALK AND IS STILL SAFE HERE.
    // sdrplay_api_GetDevices asks the SDRplay SERVICE for a list it maintains
    // anyway; it never touches the bus, so rule 1's reason does not apply to
    // it and it can run while a radio of ours is streaming, exactly like the
    // others. On a machine with no SDRplay install it costs one failed
    // LoadLibrary, cached for the life of the process.
    const std::size_t beforeSdrPlay = nativeDevices_.size();
    for (cascade::source::NativeDeviceInfo& d : sdrPlayRowsForScan(waitForSdrPlay)) {
        sdrPlaySeenLabels_[d.args] = d.label;
        nativeDevices_.push_back(std::move(d));
    }
    // THE RSP THIS PROCESS HAS OPEN IS NOT IN THAT LIST (0.99.36). The API
    // lists the radios free to select, and a selected one is not free - the
    // reference module puts "the cached results for claimed handles" back
    // after every GetDevices for exactly this reason. Without it, opening the
    // Source combo while an RSP played dropped the RSP's row. Claimed here:
    // the receiver's radio and every patch radio opened through the API.
    {
        std::vector<cascade::source::NativeDeviceInfo> claimed;
        const auto claim = [&](const std::string& args, const std::string& fallbackName) {
            cascade::source::NativeDeviceInfo c;
            c.driver = "sdrplay";
            c.args = args;
            const auto seen = sdrPlaySeenLabels_.find(args);
            c.label = (seen != sdrPlaySeenLabels_.end()) ? seen->second : fallbackName;
            claimed.push_back(std::move(c));
        };
        if (rx().device_ != nullptr && rx().soapyView_ == nullptr && rx().sourceKind_ == "sdrplay" &&
            !rx().deviceArgs_.empty()) {
            claim(rx().deviceArgs_, rx().pipeline_.activeSourceName());
        }
        for (const auto& [id, as] : patchRadioOpenedAs_) {
            if (patchRadios_.find(id) == patchRadios_.end()) { continue; }
            const std::string key = as.substr(0, as.rfind('@'));
            if (cascade::core::patch::deviceDriver(key) != "sdrplay") { continue; }
            claim(cascade::core::patch::deviceArgs(key), "SDRplay");
        }
        nativeDevices_ = cascade::source::withClaimedSdrPlayRows(nativeDevices_, claimed);
    }
    sdrPlayRowsFound_ = nativeDevices_.size() > beforeSdrPlay;

    // ONE RADIO, ONE ROW (0.99.9, at the owner's word; revised 2026-09-28
    // twice). An RSP reachable both natively and through the SDRplay API was
    // offered TWICE, under two names, with nothing saying which to pick - and
    // picking the native one gets the less capable of the two at best, and
    // (the two RSP1A field reports on 0.99.42) a guaranteed-failing open at
    // worst, once the API is installed - ON WINDOWS. source/rsp_rows.hpp
    // holds the rule and the platform switch (kNativeMiricsOpenUnsafeWithApi):
    // on Windows, hidden whenever the API is present on this machine, full
    // stop, regardless of whether THIS scan's enumeration listed anything -
    // a service that is merely slow to answer looks identical to one that is
    // down, and the row must not flicker back into a state that can only
    // fail. On Linux, the original narrower rule (hidden only when the API
    // actually lists the same radio) still applies - usbfs does not enforce
    // the Windows-specific reason native access is unsafe there, so a Linux
    // user's native row may genuinely work while the daemon is stopped.
    // ONE CHIP, ONE ROUTE: the list AS IT STANDS BEFORE THE DUPLICATES GO is
    // the only record of which radios the SDRplay API manages, and a SoapySDR
    // open is made on a worker that cannot see this window's state. Handed to
    // source/ here so SoapySource::open can ask the same question the hiding
    // below answers (see source/rsp_rows.hpp).
    cascade::source::sdrPlayPublishNativeRows(nativeDevices_);
    const bool sdrPlayApiInstalled = cascade::source::sdrPlayApiPresent();
    const bool sdrPlayOrphaned = cascade::source::anyRspOrphanedByHiding(
        nativeDevices_, sdrPlayApiInstalled, cascade::source::kNativeMiricsOpenUnsafeWithApi);
    {
        const std::size_t before = nativeDevices_.size();
        // (lane RF2: a Mirics radio that is open or saved keeps its row, whatever the API lists beside it)
        std::vector<std::string> miricsInUse;
        for (const std::unique_ptr<Receiver>& r : receivers_) {
            if (!r) { continue; }
            if (r->sourceKind_ == "mirisdr") { miricsInUse.push_back(r->deviceArgs_); }
            if (r->restoreKeep_.valid() && r->restoreKeep_.kind == "mirisdr") { miricsInUse.push_back(r->restoreKeep_.nativeArgs); }
        }
        nativeDevices_ = cascade::source::withoutDuplicateRsps(
            nativeDevices_, sdrPlayApiInstalled, cascade::source::kNativeMiricsOpenUnsafeWithApi, miricsInUse);
        const std::size_t hidden = before - nativeDevices_.size();
        if (hidden > 0) {
            // LOGGED, because a row that vanishes without explanation is the
            // fault report this is trying to prevent, arriving from the other
            // direction.
            cascade::core::diagLogf(
                "source: %zu native SDRplay row(s) hidden - the SDRplay API is installed%s",
                hidden,
                sdrPlayOrphaned ? " but did not list at least one of them this scan" : "");
        }
    }
    // ...AND WHAT TO SAY WHERE A HIDDEN ROW WOULD HAVE BEEN, OR WHEN THERE IS
    // NO RSP ROW BECAUSE THERE IS NO API. Composed here rather than in the
    // draw, because the draw runs sixty times a second and this reads the
    // process's load result.
    //
    // THE PRIORITY ORDER IS sdrPlaySourceAdvice()'s, not repeated here: a lost
    // session, a held-off enumeration, or an API too old always wins; "did not
    // list this radio" only wins when the API answered cleanly and simply does
    // not have this exact radio. The sentence comes from the driver, which is
    // pure and pinned by a test: it is the only instruction an RSP owner gets.
    //
    // THROUGH THE ENUMERATION'S OWN REASON, because the two fields below
    // cannot describe an API THAT IS INSTALLED BUT TOO OLD. `version` is
    // written onto the table only by a session that got past the version
    // gate, so a 3.05 install leaves it at zero, and asking the load result
    // alone gave an RSP owner an empty Source section while the log carried
    // the sentence telling them to update. The enumeration a few lines up has
    // just recorded it; sdrPlayPanelAdvice prefers that and falls back to the
    // load result, which is what this used to do on its own.
    const cascade::source::sdrplay_abi::Api& sdrApi = cascade::source::processSdrPlayApi();
    const float sdrVersion = cascade::source::sdrPlayApiVersion(sdrApi);
    sdrPlayAdvice_ = cascade::source::sdrPlaySourceAdvice(
        sdrPlayOrphaned, sdrPlayRowsFound_, sdrApi.resolved, sdrVersion,
        cascade::source::sdrPlayLastEnumerationSkip());
    // THE SDRplay ADVICE IS FOR AN RSP'S OWNER (0.99.121, lane RK1; fault FR1): a profile with only an RTL-SDR and a B200 was told to install the SDRplay API, because "no RSP
    // row" is true on every PC that has no RSP. Shown only when an SDRplay radio is on the USB bus (the test's bus stand-in, or the real one) or the scan listed/hid one.
    if (!sdrPlayAdvice_.empty()) {
        namespace rsg = cascade::core::radiosetup;
        const std::vector<rsg::UsbBusDevice> bus = testHooks_.usbBus != nullptr ? testHooks_.usbBus() : rsg::readUsbBus();
        sdrPlayAdvice_ = rsg::gateMakerAdvice(rsg::kFamilySdrPlay, sdrPlayAdvice_, bus, sdrPlayRowsFound_ || sdrPlayOrphaned);
    }
    sdrPlayApiDetail_ = sdrApi.loadDetail;

    // LANE F2: the radios the network search found (openHPSDR: Hermes, Hermes-Lite 2 ...) come after the USB radios and before the address rows below.
    appendNetworkRadioRows();
    // THE PLUTO, WHICH IS NOT A DISCOVERY AT ALL. A network cannot be walked,
    // so there is no honest way to answer "is there a Pluto out there" -
    // every other row in this list means "this radio is plugged into this
    // machine", and a probe to find one would break rule 1's spirit by
    // opening something to ask.
    //
    // ONE ROW, ALWAYS, AT THE END, and it opens nothing when it is chosen.
    // The driver's own enumeratePluto() offers two addresses unconditionally,
    // which would put two permanent rows in front of every user who has never
    // owned a Pluto; this is one row that says what it is, and choosing it
    // shows an address box and an Open key instead of connecting. Last in the
    // list because the rows above it are radios that are really there.
    {
        cascade::source::NativeDeviceInfo pluto;
        pluto.driver = kPlutoDriverKey;
        pluto.label = FOX_TR_NOOP("ADALM-Pluto (network)");
        // The args the Open key will use, kept in step with the box so that a
        // restored Pluto's saved nativeArgs matches this row and the combo
        // settles on it (see applyConfig).
        pluto.args = std::string("uri=") + plutoUri_;
        nativeDevices_.push_back(std::move(pluto));
    }
    // THE RTL_TCP SERVER, THE SAME KIND OF ROW AND FOR THE SAME REASON: a
    // server on a network cannot be found by looking, so one fixed row follows
    // the Pluto's, and choosing it shows an address box and an Open key.
    {
        cascade::source::NativeDeviceInfo rtlTcp;
        rtlTcp.driver = kRtlTcpDriverKey;
        rtlTcp.label = FOX_TR_NOOP("rtl_tcp server (network)");
        // Kept in step with the box, as the Pluto's args are, so a restored
        // server's saved nativeArgs matches this row (see applyConfig).
        rtlTcp.args = std::string("rtltcp=") + rtlTcpAddr_;
        nativeDevices_.push_back(std::move(rtlTcp));
    }
    nativeRowLabels_.clear();
    for (const cascade::source::NativeDeviceInfo& d : nativeDevices_) {
        // "(native)" is not decoration: with a Soapy row for the same dongle
        // two lines below it, the user has to be able to see which one they
        // are picking, and which one they got. The Pluto's row is exempt: it
        // is not a radio that was found, and "(native)" on it would suggest
        // there is a non-native row for the same board somewhere.
        if (d.driver == kPlutoDriverKey || d.driver == kRtlTcpDriverKey) {
            nativeRowLabels_.push_back(tr(d.label.c_str()));  // FOX_TR_NOOP where it is set
        } else if (isNetworkRadioRow(d)) {
            nativeRowLabels_.push_back(d.label);   // lane F2: a radio on the network, named from its own reply and its address; not "(native)", not translated (modelFromNativeLabel cuts it at " (at ")
        } else {
            std::string rowBuf;
            cascade::core::formatUtf8(rowBuf, tr("%s (native)"), d.label.c_str());
            nativeRowLabels_.push_back(rowBuf);
        }
    }
    // ...and the radios that are HERE BUT UNREACHABLE. Listing them as rows
    // would offer an open that cannot succeed; the section says what to do
    // about them instead (see drawSourceSection).
    //
    // EVERY USB FAMILY WE DRIVE GOES IN THIS QUERY, not just the dongles. An
    // Airspy ships on its own vendor driver just as an RTL dongle ships on
    // the DVB-T one, and an owner who has not run Zadig on it would otherwise
    // see nothing at all in the list and be told nothing about why. The
    // Mirics family is the worst case of all: most of those devices are
    // television sticks that arrive running a DVB-T driver, so an unbound one
    // is the NORMAL state of a stick somebody has just plugged in.
    //
    // BOTH RX888 IDS GO IN, and that is the one entry here that is not
    // symmetrical with the rows above. An RX888 has two USB identities -
    // 04B4:00F3 before its firmware and 04B4:00F1 after - and each has to be
    // bound to WinUSB separately, so a user who has done only one of them has
    // a radio that is half reachable. Listing whichever identity is currently
    // unbound is what lets the sentence below say which one.
    std::vector<cascade::usb::UsbId> ids = cascade::source::rtlSdrUsbIds();
    for (const cascade::usb::UsbId& id : cascade::source::hackRfUsbIds()) {
        ids.push_back(id);
    }
    for (const cascade::usb::UsbId& id : cascade::source::airspyUsbIds()) {
        ids.push_back(id);
    }
    for (const cascade::usb::UsbId& id : cascade::source::hydraSdrUsbIds()) {
        ids.push_back(id);
    }
    for (const cascade::usb::UsbId& id : cascade::source::airspyHfUsbIds()) {
        ids.push_back(id);
    }
    for (const cascade::usb::UsbId& id : cascade::source::msi2500::usbIds()) {
        ids.push_back(id);
    }
    for (const cascade::usb::UsbId& id : cascade::source::rx888UsbIds()) {
        ids.push_back(id);
    }
    // An AOR I/Q interface on Windows arrives bound to AOR's own AorAlpha.sys,
    // which is exactly "present and unreachable" - see the sentence below.
    for (const cascade::usb::UsbId& id : cascade::source::aorUsbIds()) {
        ids.push_back(id);
    }
    nativeUnbound_ = withoutSdrPlayRadios(cascade::usb::enumerateUnbound(ids));
    scanVmwareHold(/*real=*/true);

    // The API's state or the managed radios may have changed since the last
    // Soapy scan: a lost session, or an RSP the API now lists. The selection
    // is followed by what it is, below, so a row that goes does not move it.
    dropRefusedMiricsSoapyRows();
    applyOneRadioRows();
    followSourceRowAfterRescan(rowsBefore);
    radioReportsScanLanded(/*native=*/true, /*soapy=*/false);   // radio_found for each native radio, and each one present but unreachable
}

void Engine::applyOneRadioRows() {
    std::vector<cascade::source::SoapyDeviceInfo> every = soapyDevices_;
    every.insert(every.end(), soapyHidden_.begin(), soapyHidden_.end());
    const std::vector<int> twin = cascade::source::nativeTwinsOfSoapyRows(nativeDevices_, every);
    // THE SOAPYSDR RADIOS SOMEBODY HAS OR WANTS keep their rows whatever stands beside them: one open on any receiver, one a saved radio still names, a patch part's.
    std::vector<std::string> wanted(soapyAskedFor_.begin(), soapyAskedFor_.end());
    for (const std::unique_ptr<Receiver>& r : receivers_) {
        if (!r) { continue; }
        if (r->device_ != nullptr && r->sourceKind_ == "soapy") { wanted.push_back(r->deviceArgs_); }
        if (r->restoreKeep_.valid() && r->restoreKeep_.kind == "soapy") { wanted.push_back(r->restoreKeep_.soapyArgs); }
    }
    for (const cascade::core::patch::Node& n : patchGraph_.nodes()) {
        if (cascade::core::patch::deviceDriver(n.device) == "soapy") { wanted.push_back(cascade::core::patch::deviceArgs(n.device)); }
    }
    const auto isWanted = [&wanted](const std::string& args) {
        return std::any_of(wanted.begin(), wanted.end(), [&args](const std::string& w) { return cascade::source::sameSoapyRadio(w, args); });
    };

    std::vector<cascade::source::SoapyDeviceInfo> offered;
    std::vector<cascade::source::SoapyDeviceInfo> leftOut;
    std::vector<std::string> twinned;
    for (std::size_t i = 0; i < every.size(); ++i) {
        const cascade::source::SoapyDeviceInfo& d = every[i];
        if (twin[i] >= 0) {
            const cascade::source::NativeDeviceInfo& n = nativeDevices_[static_cast<std::size_t>(twin[i])];
            twinned.push_back(d.args);
            if (isWanted(d.args) || nativeOpenFailed_.count(n.driver + "|" + n.args) != 0u) { offered.push_back(d); } else { leftOut.push_back(d); }
            continue;
        }
        // IT HAD A NATIVE RADIO BESIDE IT AND THAT RADIO HAS GONE: so has this row (a search beside an open radio may not be able to say so itself). Not for SDRplay, whose
        // native rows arrive late, from its service.
        const bool wasTwinned = std::find(soapyTwinned_.begin(), soapyTwinned_.end(), d.args) != soapyTwinned_.end();
        const std::string family = cascade::source::nativeTwinDriver(cascade::source::argsValue(d.args, "driver"));
        if (wasTwinned && family != "sdrplay" && !isWanted(d.args)) { continue; }
        offered.push_back(d);
    }
    soapyTwinned_ = std::move(twinned);
    const bool moved = offered.size() != soapyDevices_.size() ||
                       !std::equal(offered.begin(), offered.end(), soapyDevices_.begin(), [](const auto& a, const auto& b) { return a.args == b.args && a.label == b.label; });
    soapyDevices_ = std::move(offered);
    soapyHidden_ = std::move(leftOut);
    if (moved && !soapyHidden_.empty()) { cascade::core::diagLogf("source: %zu SoapySDR row(s) left out - FoxSDR drives the same radio itself", soapyHidden_.size()); }
}

void Engine::applyOneRadioRowsAndFollow() {
    const std::vector<cascade::gui::SourceRowKey> rowsBefore = sourceRowKeys();
    applyOneRadioRows();
    followSourceRowAfterRescan(rowsBefore);
}

void Engine::noteNativeOpen(const std::string& kind, const std::string& args, bool opened) {
    if (kind == "soapy" || !cascade::gui::isNativeSourceKind(kind)) { return; }
    if (opened) {
        nativeOpenFailed_.erase(kind + "|" + args);
    } else {
        nativeOpenFailed_.insert(kind + "|" + args);
    }
}

// A USB DEVICE VMWARE HOLDS (lane VM1, 0.99.120). The bus read is property reads only, like every walk above it. ONE LOG LINE a scan when it is held, and no state beyond
// vmwareHold_: it goes into no usage record, radio report or problem report (nothing there reads it), and it is replaced - so cleared - by the next scan.
void Engine::scanVmwareHold(bool real) {
    namespace rs = cascade::core::radiosetup;
    rs::UsbBusReader reader;
    if (testHooks_.usbBus != nullptr) {
        reader = [] { return testHooks_.usbBus(); };
    } else if (!real) {
        vmwareHold_ = rs::VmwareHold{};   // a hooked scan with no bus stand-in reads no bus
        return;
    }
    vmwareHold_ = rs::checkVmwareHold(reader);
    if (vmwareHold_.held()) { cascade::core::diagLogf("source: %s", rs::vmwareHoldLogText(vmwareHold_).c_str()); }
}

void Engine::dropRefusedMiricsSoapyRows() {
    // Only a list that holds a Mirics-family row needs the API's state, and
    // asking it loads the vendor library: a machine with no such row never does.
    bool any = false;
    for (const std::vector<cascade::source::SoapyDeviceInfo>* rows : {&soapyDevices_, &soapyHidden_}) {
        for (const cascade::source::SoapyDeviceInfo& d : *rows) {
            if (cascade::source::isMiricsSoapyArgs(d.args)) { any = true; }
        }
    }
    if (!any) { return; }
    // (judged together with the rows left out beside a native radio, and each list then keeps what was kept)
    std::vector<cascade::source::SoapyDeviceInfo> every = soapyDevices_;
    every.insert(every.end(), soapyHidden_.begin(), soapyHidden_.end());
    const std::vector<cascade::source::SoapyDeviceInfo> kept = cascade::source::withoutRefusedMiricsSoapyRows(
        every, cascade::source::sdrPlayApiState(),
        cascade::source::sdrPlayPublishedNativeRows(), cascade::source::kNativeMiricsOpenUnsafeWithApi,
        rx().soapyView_ != nullptr ? rx().deviceArgs_ : std::string());
    const std::size_t hidden = every.size() - kept.size();
    for (std::vector<cascade::source::SoapyDeviceInfo>* rows : {&soapyDevices_, &soapyHidden_}) {
        std::erase_if(*rows, [&kept](const cascade::source::SoapyDeviceInfo& d) {
            return std::none_of(kept.begin(), kept.end(), [&d](const cascade::source::SoapyDeviceInfo& k) { return k.args == d.args; });
        });
    }
    if (hidden > 0) {
        // LOGGED, like the native rows hidden beside it: a row that vanishes
        // without explanation is the report this prevents from the other side.
        cascade::core::diagLogf(
            "source: %zu SoapySDR SDRplay/Mirics row(s) hidden - another route to the same chip "
            "owns it, or the SDRplay API session was lost",
            hidden);
    }
}

std::string Engine::sourceIdForRow(int row) const {
    if (row == 0) { return "siggen"; }
    if (row == 1) { return "row:iqfile"; }
    if (row == kSoundCardRow) { return "row:soundcard"; }
    const int n = row - kNativeRowBase;
    if (n >= 0 && n < static_cast<int>(nativeDevices_.size()) && row < soapyRowBase()) {
        const cascade::source::NativeDeviceInfo& d = nativeDevices_[static_cast<std::size_t>(n)];
        return d.driver + ":" + d.args;
    }
    const int sIdx = row - soapyRowBase();
    if (sIdx >= 0 && sIdx < static_cast<int>(soapyDevices_.size())) {
        return "soapy:" + soapyDevices_[static_cast<std::size_t>(sIdx)].args;
    }
    return {};
}

void Engine::takeScanDiagnostics(bool wholeAndEmpty) {
    ScanDiagnostics d;
    bool asked = false;
    if (testHooks_.scanDiagnostics != nullptr) {
        d = testHooks_.scanDiagnostics();
        asked = true;
    } else if (testHooks_.soapyScan == nullptr) {
        // The real answers. Not with soapyScan hooked: that hook means "no SoapySDR in this process", and the
        // first of these calls loads the runtime and edits the process's environment.
        for (const cascade::source::FaultedDriver& f : cascade::source::sessionFaultedDrivers()) {
            d.faultedDrivers.push_back(f.driver);
        }
        if (wholeAndEmpty) {
            d.modules = cascade::source::SoapySource::loadedModules();
            d.vendors = cascade::source::SoapySource::vendorInstalls();
            d.searchPaths = cascade::source::SoapySource::moduleSearchPaths();
        }
        asked = true;
    }
    faultedDrivers_ = asked ? std::move(d.faultedDrivers) : std::vector<std::string>();
    faultedNoRetry_.clear();
    timedOutDrivers_.clear();
    if (testHooks_.scanDiagnostics == nullptr && testHooks_.soapyScan == nullptr) {
        const std::vector<std::string> slow = cascade::source::sessionTimedOutDrivers();
        for (const std::string& f : faultedDrivers_) {
            if (cascade::source::refreshRetriesLeft(f) == 0) { faultedNoRetry_.push_back(f); }
            if (std::find(slow.begin(), slow.end(), f) != slow.end()) { timedOutDrivers_.push_back(f); }
        }
    }
    ScanDiagnostics next;
    if (asked && wholeAndEmpty) {
        next.modules = std::move(d.modules);
        next.searchPaths = std::move(d.searchPaths);
        next.vendors = std::move(d.vendors);
    }
    const auto sameVendors = [](const std::vector<cascade::source::VendorRoot>& a,
                                const std::vector<cascade::source::VendorRoot>& b) {
        if (a.size() != b.size()) { return false; }
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (a[i].name != b[i].name || a[i].root != b[i].root) { return false; }
        }
        return true;
    };
    if (next.modules != scanEvidence_.modules || next.searchPaths != scanEvidence_.searchPaths ||
        !sameVendors(next.vendors, scanEvidence_.vendors)) {
        scanEvidence_ = std::move(next);
        ++scanEvidenceSeq_;
    }
}

void Engine::followSourceRowAfterRescan(const std::vector<cascade::gui::SourceRowKey>& rowsBefore) {
    // THE SELECTION, FOUND AGAIN BY WHAT IT IS (see the top of scanNative).
    // A native radio that is installed but was not the selected row (the combo
    // showed its live name, -1) is pointed at again when its row is back.
    sourceSel_ = cascade::gui::refindSourceRow(rowsBefore, sourceSel_, sourceRowKeys(), kNativeRowBase);
    if (sourceSel_ < 0 && rx().device_ != nullptr && rx().soapyView_ == nullptr) {
        for (std::size_t i = 0; i < nativeDevices_.size(); ++i) {
            if (nativeDevices_[i].driver == rx().sourceKind_ && nativeDevices_[i].args == rx().deviceArgs_) {
                sourceSel_ = kNativeRowBase + static_cast<int>(i);
            }
        }
    }
}

// The label of the scanned row this radio was opened from, or - when that row
// is not in the current list (an rtl_tcp or Pluto address typed since the scan,
// a radio restored before the scan ran) - the family's plain name. NEVER the
// args: they are a serial or an address, and until 0.99.88 this fallback put
// them into deviceModel_, and from there into the usage report, the log and
// the crash context ("serial=170204A600", "rtltcp=garage.lan:1234").
std::string Engine::nativeLabelFor(const std::string& kind, const std::string& args) const {
    for (const cascade::source::NativeDeviceInfo& d : nativeDevices_) {
        if (d.driver == kind && d.args == args) { return d.label; }
    }
    return cascade::core::nativeFamilyModel(kind);
}

void Engine::adoptHackRfBoardName(const cascade::source::IqSource& dev, const std::string& args) {
    const auto* const hack = dynamic_cast<const cascade::source::HackRfSource*>(&dev);
    if (hack == nullptr) { return; }
    const std::string name = hack->boardName();
    if (name.empty()) { return; }
    for (std::size_t i = 0; i < nativeDevices_.size(); ++i) {
        cascade::source::NativeDeviceInfo& d = nativeDevices_[i];
        if (d.driver != "hackrf" || d.args != args) { continue; }
        const std::string was = d.label;
        const std::size_t serial = was.find(" (serial ");
        d.label = serial == std::string::npos ? name : name + was.substr(serial);
        // the classic window's row is the label, with or without "(native)" around it
        if (i < nativeRowLabels_.size()) {
            const std::size_t at = nativeRowLabels_[i].find(was);
            if (at != std::string::npos) { nativeRowLabels_[i].replace(at, was.size(), d.label); }
        }
    }
}

std::vector<cascade::gui::SourceRowKey> Engine::sourceRowKeys() const {
    std::vector<cascade::gui::SourceRowKey> keys;
    keys.reserve(static_cast<std::size_t>(soapyRowBase()) + soapyDevices_.size());
    keys.push_back({"siggen", ""});
    keys.push_back({"file", ""});
    // Row kSoundCardRow. Which card is not part of the row - the row is the
    // sound card section, whatever card it is set to.
    keys.push_back({"soundcard", ""});
    static_assert(kSoundCardRow == 2 && kNativeRowBase == kSoundCardRow + 1,
                  "sourceRowKeys pushes one key per fixed row, in combo order");
    for (const cascade::source::NativeDeviceInfo& d : nativeDevices_) {
        // THE PLUTO ROW BY ITS FAMILY ALONE: there is only ever one, and its
        // args are whatever the address box held when the list was built, so
        // an address typed since would otherwise lose the selection.
        // ...AND THE RTL_TCP ROW LIKEWISE: one row, whatever address is typed.
        const bool addressRow = d.driver == kPlutoDriverKey || d.driver == kRtlTcpDriverKey;
        keys.push_back({d.driver, addressRow ? std::string() : d.args});
    }
    for (const cascade::source::SoapyDeviceInfo& d : soapyDevices_) {
        keys.push_back({"soapy", d.args});
    }
    return keys;
}

OpenGains writeOpenGains(cascade::source::DeviceSource& dev, const std::string& kind, const std::string& args, const OpenGainRequest& want) {
    OpenGains out;
    const bool airspy = cascade::gui::asAirspy(&dev) != nullptr;
    // AGC probe doubling as initialization: explicitly select manual gain
    // mode (matching the unchecked box). A device that says it has no gain
    // mode gets the documented "grey the checkbox" answer, not an error.
    //
    // NOT FOR AN AIRSPY: its two AGC switches belong to its gain mode, which
    // was put back straight after open(), and switching them off here would undo
    // a remembered Free mode with its AGCs on. The mirror reads what it is.
    if (airspy) {
        out.agcSupported = true;
        out.agc = dev.autoGain();
    } else {
        // (A RADIO THAT HAS JUST NOT ANSWERED is not written to again here: lastCallDidNotAnswer, drivers finding 1 of the 0.99.118 review. The box still says what
        // the driver supports.)
        out.agcSupported = dev.autoGainSupported() && (dev.lastCallDidNotAnswer() || dev.setAutoGain(false));
    }

    // THE GAINS, AND THEIR REAL RANGES. The sliders were 0..60 dB for every
    // stage of every radio; they are now what the driver says it will accept.
    out.ranges = dev.gains();
    out.gainsDb.assign(out.ranges.size(), 0.0f);
    for (std::size_t i = 0; i < out.ranges.size(); ++i) {
        if (kind == "soapy") {
            // UNCHANGED FOR A SOAPY DEVICE, deliberately. FoxSDR has always
            // pushed a mid-dial 30 dB into every stage of a Soapy radio at
            // open, because a vendor module's boot gain is whatever the last
            // application left behind, and the B200 on this bench has been
            // opened that way for months. Clamped into the stage's real range
            // now, which is the only difference: 30 dB into a MIXER that
            // stops at 16.1 used to be silently clamped by the driver and is
            // now clamped by something that can say what it did.
            const double db = std::min(std::max(static_cast<double>(kSoapyGainDefaultDb), out.ranges[i].minDb), out.ranges[i].maxDb);
            dev.setGainDb(out.ranges[i].name, db);
        }
        // A NATIVE DRIVER IS LEFT ALONE, and this is the difference that
        // matters. Both native drivers put the radio into a KNOWN STATE as
        // part of open() and say so in their headers - a middling manual gain
        // on the RTL-SDR, LNA 16 / VGA 16 / amp off on the HackRF - chosen for
        // that hardware. Overwriting it with a panel constant would throw away
        // the one thing the driver knows that the panel does not.
        out.gainsDb[i] = static_cast<float>(dev.gainDb(out.ranges[i].name));
    }
    const auto stageNamed = [&out](const std::string& name) {
        std::size_t i = 0;
        while (i < out.ranges.size() && out.ranges[i].name != name) { ++i; }
        return i;
    };

    // THE MANUAL GAIN THE USER LEFT THIS RADIO AT (0.99.75): the 30 dB pushed into every
    // stage of a Soapy radio just above is a boot value, and the owner runs his B200 at
    // 76 dB - every start began 46 dB down. Whatever stage the user last set on THIS radio
    // (the same key as the switch below: driver and serial, the whole args for a radio with
    // no serial) is put back here: only for a stage the radio still reports, clamped into
    // that stage's own range, and the mirror is read back so the dial and the sliders show
    // what the radio TOOK. After the push and the first readback, because it overrides the
    // one and is read in place of the other; BEFORE the remembered auto gain below, so a
    // radio that comes back on auto gain has the user's numbers under it, to return to
    // when the switch goes off.
    //
    // ONLY ON AN ORDINARY OPEN (restoreRemembered): a recovery reopen after a driver fault
    // gets the gains the user had a moment ago, below. NOT AN AIRSPY: its gains are
    // part of its gain mode, which airspyMemory_ already puts back. A refused stage is
    // skipped without a word - it is the radio's to turn down - and one line says what went
    // back, so a gain that came back different from the dial's last position can be traced.
    if (want.restoreRemembered && !airspy) {
        const auto mem = want.manualMemory.find(cascade::core::biasTeeRadioKey(dev.driverKey(), args));
        if (mem != want.manualMemory.end()) {
            std::string restored;
            for (const auto& [stage, wantDb] : mem->second) {
                const std::size_t i = stageNamed(stage);
                if (i >= out.ranges.size()) { continue; }  // the radio no longer has it
                double db = wantDb;
                if (out.ranges[i].maxDb > out.ranges[i].minDb) { db = std::min(std::max(db, out.ranges[i].minDb), out.ranges[i].maxDb); }
                if (dev.lastCallDidNotAnswer()) {   // the radio has just not answered: the rest are not tried (drivers finding 1 of the 0.99.118 review)
                    cascade::core::diagLogf("source: manual gain not put back: the radio did not answer");
                    break;
                }
                if (!dev.setGainDb(stage, db)) { continue; }
                const double took = dev.gainDb(stage);
                out.gainsDb[i] = static_cast<float>(took);
                char one[96];
                std::snprintf(one, sizeof one, "%s%s %.1f", restored.empty() ? "" : ", ", stage.c_str(), took);
                restored += one;
            }
            if (!restored.empty()) { cascade::core::diagLogf("source: manual gain restored - %s", restored.c_str()); }
        }
    }

    // THE AUTO GAIN THE USER LEFT THIS RADIO ON (0.99.73): the probe above has
    // put every radio but an Airspy on manual gain, and the sliders have read
    // the manual values off it - so a radio whose box was ticked when it was
    // last used is put back on auto gain HERE, after both, and the box and the
    // greyed sliders then say so (deviceAgc_). Per radio, under the same key as
    // the bias tee (driver and serial; the whole args for a radio with no
    // serial). A "false" or no entry leaves the manual gain the probe chose,
    // which is what every open did before this. Nothing is erased on an open: the
    // map keeps the radios that are not plugged in.
    //
    // NOTHING HERE IS DRIVER-SPECIFIC: every native driver, an rtl_tcp server
    // and a Soapy device that answers autoGainSupported() gets it through the
    // same setAutoGain call the box makes. A radio that does not support auto
    // gain, or refuses the call, stays on manual gain with the box off - said
    // once in the log, since a user who ticked it last time would otherwise find
    // it unticked with no reason given.
    //
    // NOT AN AIRSPY: its two AGC switches are part of its gain mode, which the
    // Airspy path put back at open (AppConfig::airspy), and the code above read
    // them back into agc. And not a recovery reopen (restoreRemembered
    // false): that applies the state the user had a moment ago.
    if (want.restoreRemembered && !airspy) {
        const auto mem = want.autoMemory.find(cascade::core::biasTeeRadioKey(dev.driverKey(), args));
        if (mem != want.autoMemory.end() && mem->second) {
            if (dev.lastCallDidNotAnswer()) {
                cascade::core::diagLogf("source: auto gain remembered on, not put back: the radio did not answer");
            } else if (out.agcSupported && dev.setAutoGain(true)) {
                out.agc = true;
            } else {
                out.autoGainRefused = true;  // (logged, counted and said on the screen by adoptDeviceMirrors)
            }
        }
    }

    // THE GAINS THE USER HAD, after a fault (recovery reopen), written over the defaults just primed: it is the same radio to the user, and a
    // receiver that came back 20 dB quieter would read as the fault having broken something. By NAME, not by index - the stage list is
    // read back from the device above, and a driver may answer it in a different order than it did last time. The slider mirror follows
    // only a set the driver accepted.
    for (std::size_t n = 0; n < want.recoveryNames.size() && n < want.recoveryGainsDb.size(); ++n) {
        const std::size_t g = stageNamed(want.recoveryNames[n]);
        if (g >= out.ranges.size()) { continue; }
        if (!dev.lastCallDidNotAnswer() && dev.setGainDb(out.ranges[g].name, static_cast<double>(want.recoveryGainsDb[n]))) {
            out.gainsDb[g] = want.recoveryGainsDb[n];
        }
    }
    if (want.recoveryAgc && out.agcSupported && !dev.lastCallDidNotAnswer() && dev.setAutoGain(true)) {
        out.agc = true;
        out.recoveryAgcOn = true;
    }
    return out;
}

OpenGainRequest Engine::openGainRequest(bool restoreRemembered) const {
    OpenGainRequest want;
    want.restoreRemembered = restoreRemembered;
    want.manualMemory = manualGainMemory_;
    want.autoMemory = autoGainMemory_;
    return want;
}

void Engine::adoptDeviceMirrors(cascade::source::DeviceSource& dev, const std::string& kind,
                                   const std::string& args, double requestRateHz,
                                   bool restoreRemembered, const OpenGains* written) {
    adoptHackRfBoardName(dev, args);
    // ONE COPY OF THIS, shared by the worker-thread open and the synchronous
    // config restore. There were two before, and they had already drifted:
    // only one of them pointed the Rate combo at the device's ACTUAL readback
    // rather than at what was asked for.

    // THE RATE MENU IS THE DEVICE'S OWN LIST NOW. It was the fixed 1/2/4/8
    // MS/s table for every radio on every driver - which an RTL-SDR cannot
    // actually do two of (it has no 4 MS/s and no 8) and which stops 2.4 MS/s,
    // the rate ADS-B needs, from ever appearing.
    // (An Airspy's own memory - decimation, gain mode, gains - is already on
    // the radio by now: both open paths put it there straight after open()
    // and before the rate, because it decides which rates the request is
    // matched against. See DeviceOpenResult::airspyAtOpen.)
    // THE MODEL OF A RADIO OPENED THROUGH SOAPYSDR IS THE DEVICE'S OWN HARDWARE KEY ("B200"), remembered for the radio reports (hw-findings item 5): name() is "SoapySDR: <hardware key>".
    if (kind == "soapy") {
        const std::string nm = dev.name();
        const std::string pre = "SoapySDR: ";
        if (nm.rfind(pre, 0) == 0) { cascade::core::radioreport::rememberSoapyModel(args, nm.substr(pre.size())); }
    }
    rx().deviceRatesHz_ = dev.supportedSampleRatesHz();
    rx().deviceRateLabels_.clear();
    const bool airspyRates = cascade::gui::asAirspy(&dev) != nullptr;
    for (const double r : rx().deviceRatesHz_) {
        rx().deviceRateLabels_.push_back(airspyRates ? cascade::gui::airspyRateLabel(r) : rateLabel(r));
    }
    const double actualHz = dev.sampleRateHz();
    rx().deviceRateIndex_ = nearestIndex(rx().deviceRatesHz_, actualHz > 0.0 ? actualHz : requestRateHz);

    // THE GAINS: already written (the open's worker), or written here for a caller that opened on its own thread.
    OpenGains here;
    if (written == nullptr) {
        here = writeOpenGains(dev, kind, args, openGainRequest(restoreRemembered));
        written = &here;
    }
    rx().deviceAgcSupported_ = written->agcSupported;
    rx().deviceAgc_ = written->agc;
    rx().deviceGainRanges_ = written->ranges;
    rx().deviceGainNames_.clear();
    rx().deviceGainsDb_ = written->gainsDb;
    manualGainsBeforeAgc_.clear();  // another radio's numbers are not this one's
    for (const cascade::source::GainInfo& g : rx().deviceGainRanges_) { rx().deviceGainNames_.push_back(g.name); }
    if (written->autoGainRefused) {
        cascade::core::diagWarnf("source: auto gain remembered on but the radio refused it");
        cascade::core::health::noteRecovered(cascade::core::health::Recovered::GainRefused);
        // Lane KM1 (row 58): the person left automatic gain on and the radio opened on manual gain: say so on the screen too, and what the program did instead.
        rx().sourceError_ = cascade::core::autogainnote::addedTo(rx().sourceError_, cascade::core::autogainnote::sentence(rx().deviceAgcSupported_));
    }

    // THE BIAS TEE, AFTER THE DEVICE IS UP, and only when the radio has one
    // this panel can reach. The six non-RTL drivers switch it OFF as part of
    // open(), so a remembered "on" is re-applied here or a mast-head
    // amplifier would go dark on every launch - but only THIS radio's own,
    // by driver and serial; an RTL-SDR gets back only what was remembered for
    // THAT dongle, and never an "on" on a dongle with no EEPROM. The checkbox
    // then shows the READBACK. A radio without one leaves every remembered
    // setting alone. The whole rule, and why, is biasTeeAfterOpen in
    // core/bias_tee.hpp.
    // ...and not where another radio may carry the same serial (core::biasTeeSerialShared). The list is current here: a saved radio's restore looks just
    // before it opens, a plug-in looks again, and so does opening the source list.
    std::vector<std::string> listedArgs;
    for (const cascade::source::NativeDeviceInfo& d : nativeDevices_) {
        if (d.driver == kind) { listedArgs.push_back(d.args); }
    }
    biasTeeAfterOpen(biasTeePanel_, dev, args, cascade::core::biasTeeSerialShared(kind, args, listedArgs));

    // THE PER-RADIO SWITCHES, READ AND NOT WRITTEN. Unlike the bias tee these
    // carry no saved value to push (see app_window.hpp for why none of them
    // is persisted), so all this does is ask the driver what state its open()
    // left the radio in and mirror that. A readback rather than an assumption
    // for the same reason as everywhere else in this function: a panel that
    // showed a switch the hardware did not actually take is the lie the
    // antenna combo was fixed for.
    rx().deviceRfNotchPresent_ = withRfNotch(&dev, [this](auto& d) {
        rx().deviceRfNotch_ = d.rfNotch();
        return true;
    });
    rx().deviceDabNotchPresent_ = withDabNotch(&dev, [this](auto& d) {
        rx().deviceDabNotch_ = d.dabNotch();
        return true;
    });
    rx().deviceHdrPresent_ = withHdrMode(&dev, [this](auto& d) {
        rx().deviceHdr_ = d.hdrMode();
        return true;
    });
    rx().deviceDirectPresent_ = withDirectSampling(&dev, [this](auto& d) {
        rx().deviceDirectChoice_ = d.directSamplingChoice();
        return true;
    });
    rx().deviceIfBwPresent_ = withIfBandwidth(&dev, [this](auto& d) {
        rx().deviceIfBw_ = d.ifBandwidthHz();
        return true;
    });
    rx().deviceSoapyFacts_.clear();
    rx().deviceSoapyPresent_ = withSoapyDriver(&dev, [this](auto& d) {
        soapyFacts(d, rx().deviceSoapyFacts_);
        return !rx().deviceSoapyFacts_.empty();
    });
    rx().deviceOffsetTuningPresent_ = withOffsetTuning(&dev, [this](auto& d) {
        rx().deviceOffsetTuning_ = d.offsetTuning();
        return true;
    });
    rx().deviceAdcSwitchesPresent_ = withAdcSwitches(&dev, [this](auto& d) {
        rx().deviceDither_ = d.dither();
        rx().deviceRandomiser_ = d.randomiser();
        return true;
    });

    // Antenna: apply a saved port if this device has one by that name, then
    // read back whatever is actually selected, so the panel never claims a
    // port the driver did not accept. Never guessed at - which port carries
    // an antenna is a fact about the user's cabling that no default can know.
    rx().deviceAntennas_ = dev.antennas();
    if (!rx().deviceAntenna_.empty()) { dev.setAntenna(rx().deviceAntenna_); }
    rx().deviceAntenna_ = dev.antenna();
    // AN RSPduo's Hi-Z INPUT HAS FEWER LNA STATES than its other inputs, and the ranges and values above were read before the port was put back.
    if (dynamic_cast<cascade::source::SdrPlaySource*>(&dev) != nullptr) {
        rx().deviceGainRanges_ = dev.gains();
        for (std::size_t i = 0; i < rx().deviceGainNames_.size() && i < rx().deviceGainsDb_.size(); ++i) {
            rx().deviceGainsDb_[i] = static_cast<float>(dev.gainDb(rx().deviceGainNames_[i]));
        }
    }
}

std::unique_ptr<cascade::source::DeviceSource> Engine::openDeviceSync(
    const std::string& kind, const std::string& args, double requestRateHz, bool hasFallbackRoute) {
    // Also guards CONFIG RESTORE, not just the dropdown: a sound card saved by
    // an older build must not come back as the radio on every launch.
    if (kind == "soapy" && isAudioDriver(args)) {
        rx().sourceError_ = "saved source was a sound card (driver=audio), not a radio - ignored";
        return nullptr;
    }
    std::unique_ptr<cascade::source::DeviceSource> dev = makeDeviceSource(kind);
    if (!dev) {
        rx().sourceError_ = "saved source kind \"" + kind + "\" is not one this build can open";
        return nullptr;
    }
    // A SAVED rtl_tcp SERVER IN THE START-UP RESTORE spends from the restore's one shared budget (kRestoreNetworkBudget, across every address of every
    // saved network radio). What is not open when it runs out is not waited for: the failure below arms the background series, which is patient.
    if (auto* tcp = dynamic_cast<cascade::source::RtlTcpSource*>(dev.get())) {
        if (restoreNetBudgetOn_) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(restoreNetBudgetEnd_ - std::chrono::steady_clock::now());
            if (left.count() <= 0) {
                rx().sourceError_ = "the rtl_tcp server did not answer within the time start-up allows for network radios (other saved network radios used it); "
                                    "it is tried again in the background";
                return nullptr;
            }
            tcp->setOpenBudget(left);
        }
    }
    dev->setHasFallbackRoute(hasFallbackRoute);
    (void)cascade::usb::takeOpenedPlace();   // nothing left over from an earlier open on this thread (usb_host_place.hpp)
    if (!dev->open(args)) {
        rx().sourceError_ = dev->lastError();
        return nullptr;
    }
    dev->setUsbHostTicket(cascade::usb::takeOpenedPlace());
    // AN AIRSPY's REMEMBERED STATE before the rate, as the worker open does
    // (see DeviceOpenResult::airspyAtOpen for why the order matters).
    if (cascade::source::AirspySource* air = cascade::gui::asAirspy(dev.get())) {
        cascade::gui::airspyApplyRemembered(airspyMemory_, args, *air);
    }
    // A rate refusal is not fatal (the panel shows the actual readback
    // either way) but is surfaced - and so is a rate the driver coerced on a
    // call that succeeded.
    rx().sourceError_ = cascade::gui::applySourceRate(*dev, requestRateHz, rx().sourceError_, /*explicitRequest=*/false, "restore").sourceError;
    adoptDeviceMirrors(*dev, kind, args, requestRateHz);
    return dev;
}

void Engine::followInputRate() {
    const double rate = rx().pipeline_.activeSource().sampleRateHz();
    // THE REPORT CONTEXT SAYS THE RATE, so it is rendered on every way out of
    // here - a rate change by the Rate combo, a plugin preset or the browser, and
    // every source change, all end in this function - and it is the rate the
    // source reads back, not the one that was asked for. A 30.72 MS/s Pluto was
    // the whole cause of one 0.99.59 crash and was nowhere in its context.
    DiagContextOnExit refreshOnExit{*this};
    if (!(rate > 0.0)) { return; }  // never-opened source; nothing to follow
    // A refusal (the chain kept its old rate: no decimation gives an exact
    // channel, or out of the supported range) is said on the device panel,
    // because the display span then reflects the OLD rate, which is exactly
    // what the DSP is still doing. The next ACCEPTED rate takes that line away
    // again - through 0.99.29 nothing did, so going back to a working rate
    // left "refused" on screen - and leaves any device error on it alone.
    const bool accepted = rx().pipeline_.setInputRateHz(rate);
    rx().sourceError_ = cascade::gui::sourceErrorAfterRateFollow(rx().sourceError_, accepted, rate,
                                                            rx().pipeline_.inputRateHz());
    // An ACCEPTED rate change finalizes an in-flight IQ take: the WAV header
    // rate is fixed at start(), so recording on across a rate switch would
    // produce a file that replays detuned/off-speed. (A refusal above kept
    // the old rate, so the compare — not the call — decides.) The audio take
    // is untouched: its 48 kHz output rate survives every rate switch.
    if (rx().iqRecorder_.recording() && rx().pipeline_.inputRateHz() != rx().iqRecordRateHz_) {
        stopIqRecording();
    }
    if (rx().ifRecorder_.recording() && rx().pipeline_.channelRateHz() != rx().ifRecordRateHz_) { stopIfRecording(); }   // P4: the channel rate moved with the input rate

    // Every source change funnels through here, which makes it the one place
    // that can keep the decoder instances honest about the rate and centre
    // they were built for. Cheap when no plugins are loaded, and it must run
    // even when the rate was REFUSED above: the centre frequency has usually
    // moved regardless, and a decoder told the wrong one reports confidently
    // wrong things. (Only the decoders of THIS radio: another radio's source did not change - stage 6.)
    refreshPluginRunner(/*allRadios=*/false);
}

void Engine::setVfoToAbsoluteHz(double wantAbsHz, bool snap) {
    // A KiwiSDR radio tunes itself: a click on the display moves its centre, never a VFO offset (which stays 0).
    if (radioIsKiwi()) {
        tuneAbsoluteHz(wantAbsHz);
        return;
    }
    if (snap) {
        // Same raster as the drag path (kModeSnapHz); Shift bypasses it.
        const double s = kModeSnapHz[rx().modeIndex_];
        wantAbsHz = std::round(wantAbsHz / s) * s;
    }
    double off = wantAbsHz - askedCentreHz();
    // Keep the whole band inside the baseband +/- inputRate/2, exactly as the
    // drag path does — clicking near the panel edge must not park the filter
    // half outside the spectrum we actually receive. The same limit a sound
    // card's tune is judged against (gui::tuneWithFixedCentre), from one place.
    off = cascade::gui::vfoOffsetInsideSpan(off, rx().pipeline_.inputRateHz(), rx().vfoBandwidthHz_);
    rx().pipeline_.setVfoOffsetHz(off);
    rx().vfoOffsetKhz_ = static_cast<float>(off / 1000.0);
}

const char* Engine::pluginQuarantineSuffix() { return ".disabled"; }

bool Engine::restoreQuarantinedPlugins(std::string& error) {
    error.clear();
    const std::string suffix = pluginQuarantineSuffix();
    std::error_code ec;
    const std::filesystem::path dir(pluginDir_);
    if (!std::filesystem::is_directory(dir, ec)) { return true; }

    // Collected first, renamed after: renaming inside a directory_iterator
    // walk is the classic way to get an implementation-defined half-listing.
    std::vector<std::string> quarantined;
    for (auto it = std::filesystem::directory_iterator(
             dir, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec) || fec) { continue; }
        const std::string name = it->path().filename().string();
        if (name.size() <= suffix.size()) { continue; }
        if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) { continue; }
        // The live name this would restore to must be a name install() could
        // itself have written. Anything else is not ours and is left alone —
        // the same "unmanaged means unmanaged" rule the inventory follows.
        const std::string base = name.substr(0, name.size() - suffix.size());
        std::string safe;
        std::string sanErr;
        if (!cascade::core::PluginRepo::sanitiseFileName(base, safe, sanErr)) { continue; }
        quarantined.push_back(safe);
    }

    for (const std::string& file : quarantined) {
        const std::filesystem::path live = dir / file;
        const std::filesystem::path aside = dir / (file + suffix);
        std::error_code rec;
        if (std::filesystem::exists(live, rec)) {
            // An update (or a hand-install) landed while this copy was aside.
            // The live file is the one that counts; the leftover is stale
            // bytes under a hidden name, so it goes.
            std::filesystem::remove(aside, rec);
            if (rec) {
                error = "cannot delete the superseded \"" + aside.string() + "\": " + rec.message();
            }
            continue;
        }
        std::filesystem::rename(aside, live, rec);
        if (rec) {
            error = "cannot re-enable \"" + live.string() + "\": " + rec.message();
        }
    }
    return error.empty();
}

bool Engine::quarantineBlockedPlugins(std::string& error) {
    error.clear();
    const std::string suffix = pluginQuarantineSuffix();
    const std::filesystem::path dir(pluginDir_);
    for (const cascade::core::BlockedPlugin& b : pluginBlocked_) {
        std::string safe;
        std::string sanErr;
        if (!cascade::core::PluginRepo::sanitiseFileName(b.installed.file, safe, sanErr)) {
            // A record whose file name is not sanitisable names no file this
            // product could have installed, so there is nothing on disk to
            // move; the row is still shown as blocked.
            continue;
        }
        const std::filesystem::path live = dir / safe;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(live, ec)) { continue; }
        const std::filesystem::path aside = dir / (safe + suffix);
        std::filesystem::remove(aside, ec);  // a leftover from a crashed run
        std::filesystem::rename(live, aside, ec);
        if (ec) {
            error = "\"" + safe + "\" is out of date but could not be disabled (" +
                    ec.message() + "), so NO plugins were loaded this time.";
            return false;
        }
    }
    return true;
}

bool Engine::detachAndUnloadPlugins(cascade::core::PhaseClock* phases) {
    // A plugin reload - and a removal's unload - is the scope `plugins-reload` wherever it is reached from (0.99.64, core/frame_timing.hpp).
    cascade::core::OwnedFrameScope reloadScope(cascade::core::FrameScope::PluginsReload);
    // WHERE THE TIME GOES, for the one caller that asks (rescanPlugins): each of the four steps below is a different kind of wait with a
    // different owner - a decoder's destroy(), the patch page's decoders and the radios' readers, the panels' and the map's and the track
    // lookup's destroy() (a basemap that joins its tile workers), and the loader unmapping the modules - and a log line that says only
    // "the rescan took two minutes" cannot tell them apart.
    //
    // EVERY CALLER'S STEPS ARE PUBLISHED, even the ones that ask for no timing (0.99.84): a removal's unload, a stop and the exit path run
    // these same four waits, so a freeze there must name its step in the watchdog's report too (`reload-phase:`, core/hang_watchdog.cpp).
    // The caller's clock already publishes; the local one only publishes, and its laps are never logged - the exit path must not write a
    // "reload" line at every quit (tests/test_plugin_rescan_log.cpp). Built only when there is no caller's clock, because a publishing clock
    // clears the published name when it dies, and this one dies while the caller's still has its lap open.
    std::optional<cascade::core::PhaseClock> publishOnly;
    if (phases == nullptr) { publishOnly.emplace(cascade::core::PhaseClock::Publish{}); }
    cascade::core::PhaseClock* const clock = (phases != nullptr) ? phases : &*publishOnly;
    const auto lap = [clock](const char* name) { clock->begin(name); };

    // NOTHING IS LOADED AFTER THIS, so no signature taken for an earlier scan describes what is loaded (rescanPluginsIfChanged): a removal
    // calls this and then rescans, and the rescan is what makes the signature true again.
    pluginScanSigValid_ = false;

    // THE ORDER IS THE FEATURE, and it is why this is a function rather than
    // an open-coded sequence: it was open-coded, removeInstalledPlugin() then
    // called unloadAll() on its own, and the careful ordering below existed in
    // only one of the two places that unmap plugin modules.
    //
    // The RUNNER comes off first, in two steps. Detaching it from the pipeline
    // stops the DSP thread reaching it; clearing it then destroys the decoder
    // instances. Both must complete before unloadAll(), because a live handle
    // is memory inside a module about to be unmapped, and destroy() is code
    // inside that same module. Getting this order wrong is a crash in someone
    // else's DLL with no useful stack.
    lap(cascade::core::kReloadPhaseDecoders);
    // A PLUGIN BEING UNLOADED ALWAYS UNKEYS (stub campaign B13; a hardening master lacked): the key goes up and the window closes before the decoders - and the transmit
    // instances with them - are destroyed.
    txPluginModuleGoing(std::string(), "the plugins were unloaded");
    rx().pipeline_.setPluginRunner(nullptr);
    // ...and every added radio's (stage 6): detached from its pipeline first, then the instances destroyed, before the modules are unmapped.
    for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
        if (radioRunners_[slot] && receivers_[slot]) { receivers_[slot]->pipeline_.setPluginRunner(nullptr); }
    }
    // THE DECODERS' THREADS END SIDE BY SIDE (0.99.120): every runner is asked first, then each is cleared; the wait for a thread that does not end is
    // one window for the whole teardown (PluginRunner::StopBudget), which is what the shutdown budget charges it for.
    const cascade::core::PluginRunner::StopBudget stopBudget;
    pluginRunner_.signalWorkersStop();
    for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
        if (radioRunners_[slot]) { radioRunners_[slot]->signalWorkersStop(); }
    }
    pluginRunner_.clear();
    for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
        if (radioRunners_[slot]) { radioRunners_[slot]->clear(); }
    }
    // THE PATCH'S DECODERS, BY THE SAME RULE AND SYNCHRONOUSLY. A patch set
    // can hold instances of these very plugins (0.99.15), and unlike the
    // runner above it is not detached by a pointer - the DSP thread may be
    // inside it this instant. flushNow() shuts the DSP thread out, waits for
    // any block in progress, and destroys every set it holds before it
    // returns. The catalogue goes too: its API pointers point into the
    // modules about to go. The page rebuilds both from whatever loads next,
    // and the empty signature makes it republish.
    lap(cascade::core::kReloadPhasePatch);
    rx().pipeline_.patchRunner().flushNow();
    // Every patch radio's runner too (0.99.17): each has its own reader
    // thread that may be inside a decoder this instant. The radios keep
    // running - only their sets go - and the cleared signatures rebuild them.
    for (auto& [node, radio] : patchRadios_) {
        (void)node;
        radio->runner().flushNow();
    }
    patchRadioSig_.clear();
    patchRefusedBy_.clear();
    patchCatalogue_.clear();
    patchApis_.clear();
    patchDspSig_.clear();
    patchRefused_.clear();
    // Same rule as the runner: a track-source or panel handle is memory inside
    // a module whose destroy() is code in that same module - and so are the basemap's handle and tile borrows and the
    // track-info client's. All of them are the INTERFACE'S, held on its thread and polled from its frame, so this does not
    // reach for them (it used to, through two window hooks and PluginUi::clear(), which was safe only while the frame was the
    // pass): it posts a RELEASE directive - "let go of everything borrowed from the modules" - and unmaps only once the
    // interface has said it did. THE HANDSHAKE (pump move step P3, owner decision 2): where the calling thread is the
    // interface's own, or no control thread runs, the release is applied right here; where it is not, the wait is bounded
    // (kPluginUiHandshake), the control thread's watchdog is paused across it, it ends early when the control thread is
    // stopping, and a wait that runs out means DO NOT UNLOAD. Unmapping a module the interface still holds is the failure this
    // exists to prevent; an unload that cannot happen yet is retried (deferPluginUnload).
    lap(cascade::core::kReloadPhasePanels);
    {
        cascade::core::PluginDirective release;
        release.release = true;
        release.stopped = stoppedPluginIds();
        if (!deliverPluginDirective(std::move(release))) {
            cascade::core::diagWarnf(
                "plugins: the interface did not release the plugin UI (it is not framing; waited at most %d ms); the modules are NOT unloaded, and this will be retried",
                static_cast<int>(kPluginUiHandshake.count()));
            return false;
        }
    }
    // The API half that follows the instances (PluginUi::clear() did these beside destroying them): no module is live until
    // the next rebuild attaches it, and the grants and the request_tune records go, to be re-applied or re-learned. AFTER the
    // release, so a plugin saving its settings from destroy() still found itself live.
    pluginApi_->setLiveSet({});
    pluginApi_->clearGrants();
    pluginApi_->clearTuneRecords();

    if (testHooks_.pluginsAboutToUnmap != nullptr) { testHooks_.pluginsAboutToUnmap(); }
    lap(cascade::core::kReloadPhaseUnload);
    pluginHost_.unloadAll();
    return true;
}

void Engine::setPluginUiApplier(PluginUiApplier applier) {
    std::lock_guard<std::mutex> lk(pluginApplierMutex_);
    if (applier) {
        pluginApplier_ = std::make_shared<const PluginUiApplier>(std::move(applier));
        pluginGuiThread_.store(std::this_thread::get_id());
        frontEnd_.store(true, std::memory_order_release);
        frontEndExpected_.store(false, std::memory_order_release);   // (the front end that was expected is here)
    } else {
        pluginApplier_.reset();
        pluginGuiThread_.store(std::thread::id{});
        frontEnd_.store(false, std::memory_order_release);
    }
}

void Engine::recordPluginUiStateLocked(const cascade::core::PluginDirective& d) {
    if (d.release) {
        // Nothing of any module is borrowed after a release, and the modules may be unmapped from here on: no state to replay.
        pluginUiState_.reset();
        return;
    }
    if (!d.lifeOnly) {
        pluginUiState_ = d;  // a rebuild is the whole state: the plugins, the sets, the services, the two tables
        pluginUiState_->epoch = 0;
        return;
    }
    // A life-only directive is STATE, not an event (plugin_directive.hpp): it restates the plugins and the sets and the two tables, and leaves
    // the services of the rebuild it follows. With no rebuild before it there is nothing built for it to restate.
    if (pluginUiState_.has_value()) {
        pluginUiState_->plugins = d.plugins;
        pluginUiState_->stopped = d.stopped;
        pluginUiState_->dormant = d.dormant;
        pluginUiState_->basemap = d.basemap;
        pluginUiState_->trackInfo = d.trackInfo;
        pluginUiState_->trackPhoto = d.trackPhoto;
    }
}

bool Engine::attachPluginUi(PluginUiApplier applier) {
    if (!applier) { return false; }
    std::optional<cascade::core::PluginDirective> replay;
    {
        std::lock_guard<std::mutex> lk(pluginApplierMutex_);
        if (pluginApplier_ != nullptr) { return false; }
        pluginApplier_ = std::make_shared<const PluginUiApplier>(std::move(applier));
        pluginGuiThread_.store(std::this_thread::get_id());
        frontEnd_.store(true, std::memory_order_release);
        frontEndExpected_.store(false, std::memory_order_release);   // (the front end that was expected is here: expectFrontEnd)
        if (pluginUiState_.has_value()) {
            replay = *pluginUiState_;
            replay->release = false;
            replay->lifeOnly = false;
        }
    }
    // THE INSTANCES THE ENGINE'S OWN PLUGIN UI BUILT WHILE NO FRONT END WAS ATTACHED are let go (a release applied to headlessUi_ is the only
    // thing the engine does to it besides the apply in deliverPluginDirective), so that no track source, panel or instrument is held twice.
    {
        cascade::core::PluginDirective gone;
        gone.release = true;
        headlessUi_.apply(gone);
    }
    // THE REPLAY: posted, not applied here. The caller is mid-construction (its own port object is not yet in its hands, and the directive's
    // steps reach back into it), so the front end applies it at its next applyNewestDirective, as it applies any directive; a newer directive
    // the pass posts before then replaces it (newest wins) - which is what a replay of an older state ought to do.
    if (replay.has_value()) { (void)pluginLink_.post(std::move(*replay)); }
    return true;
}

bool Engine::deliverPluginDirective(cascade::core::PluginDirective d) {
    std::shared_ptr<const PluginUiApplier> applier;
    {
        std::lock_guard<std::mutex> lk(pluginApplierMutex_);
        applier = pluginApplier_;
        recordPluginUiStateLocked(d);
    }
    // Inline where nothing can be inside the plugin UI but this thread: no front end (the engine's own plugin UI, driven by
    // whichever thread posts), the front end's own thread, or no control thread (the pass IS the front end's frame).
    const bool inlineHere = applier == nullptr || std::this_thread::get_id() == pluginGuiThread_.load() ||
                            !controlThreadRunning();
    // A FRONT END IS COMING AND NOT HERE (expectFrontEnd, shell retirement R7): the state was kept above and attachPluginUi replays it, so the directive is
    // acknowledged and builds nothing - no instance is created for nobody, then destroyed, then created again by the window. A release is acknowledged
    // the same way: nothing was built, so there is nothing borrowed from the modules to let go of.
    const bool held = applier == nullptr && frontEndExpected_.load(std::memory_order_acquire);
    const std::uint64_t epoch = pluginLink_.post(std::move(d));
    if (inlineHere) {
        if (applier != nullptr) {
            pluginLink_.applyNewest(*applier);
        } else if (held) {
            pluginLink_.applyNewest([](const cascade::core::PluginDirective&) {});
        } else {
            pluginLink_.applyNewest([this](const cascade::core::PluginDirective& x) { headlessUi_.apply(x); });
        }
        return pluginLink_.appliedEpoch() >= epoch;
    }
    // THE SILENCE RULE. A wait that ran out recorded the interface's poll count; while that count has not moved the interface has
    // not framed since, and the pass does not wait on it again - a window that hangs costs the pass ONE bound (250 ms), not one
    // per refresh, which a transmitting pass cannot afford (its key is judged by this thread's heartbeat). The directive is
    // posted all the same and the interface applies it at its next frame.
    if (pluginUiSilentPolls_.load() == pluginLink_.polls()) {
        pluginUiWait_.silenceSkips.fetch_add(1);
        return false;
    }
    bool applied = false;
    const auto waitStart = std::chrono::steady_clock::now();
    {
        WaitWatchdogPause holdWatchdog(*this);
        applied = pluginLink_.waitApplied(epoch, kPluginUiHandshake, [this] { return !controlRun_.load(); });
    }
    // (A wait ended by the control thread stopping is not the interface's silence.)
    if (!applied && controlRun_.load()) { pluginUiSilentPolls_.store(pluginLink_.polls()); }
    {
        const std::uint64_t us = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - waitStart).count());
        pluginUiWait_.waits.fetch_add(1);
        pluginUiWait_.totalUs.fetch_add(us);
        std::uint64_t prev = pluginUiWait_.maxUs.load();
        while (us > prev && !pluginUiWait_.maxUs.compare_exchange_weak(prev, us)) {}
        if (!applied && controlRun_.load()) { pluginUiWait_.timeouts.fetch_add(1); }
    }
    return applied;
}

void Engine::deferPluginUnload(PluginUnloadOp op, const std::string& file) {
    // A removal outranks a rescan (its retry rescans at the end anyway); nothing outranks a removal.
    if (pluginUnloadOp_ == PluginUnloadOp::Remove || pluginUnloadOp_ == PluginUnloadOp::RemoveBlocked) {
        if (op == PluginUnloadOp::Rescan) { return; }
    }
    pluginUnloadOp_ = op;
    pluginUnloadFile_ = file;
    pluginUnloadPolls_ = pluginLink_.polls();
}

void Engine::retryPluginUnload() {
    if (pluginUnloadOp_ == PluginUnloadOp::None) { return; }
    // Only once the interface has framed since the refusal: a wait on one that is still not framing would only stall the pass
    // for the bound again, every pass, which is the very thing the handshake must not turn into.
    if (pluginLink_.polls() == pluginUnloadPolls_) { return; }
    const PluginUnloadOp op = pluginUnloadOp_;
    const std::string file = pluginUnloadFile_;
    pluginUnloadOp_ = PluginUnloadOp::None;
    pluginUnloadFile_.clear();
    switch (op) {
        case PluginUnloadOp::Rescan: rescanPlugins(); break;
        case PluginUnloadOp::Remove: removeInstalledPlugin(file); break;
        case PluginUnloadOp::RemoveBlocked: removeBlockedPlugin(file); break;
        case PluginUnloadOp::None: break;
    }
}

const std::string& Engine::lastDeniedNow() {
    const std::uint64_t seq = pluginApi_->lastDeniedSeq();
    if (seq != apiLastDeniedSeq_) {
        apiLastDenied_ = pluginApi_->lastDeniedPlugin();
        apiLastDeniedSeq_ = seq;
    }
    return apiLastDenied_;
}

void Engine::loadArrivedPlugin(const std::string& path) {
    if (path.empty()) { return; }
    // AN UPDATE IS LEFT TO THE RESCAN: two versions of one plugin are never in the process at once.
    const std::string id = cascade::core::pluginRunId(std::filesystem::path(path).filename().string());
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (cascade::core::pluginRunId(cascade::core::pluginKey(p)) == id) { return; }
    }
    // The same blocking work as one step of a rescan, under the same excuse and told to the same records (see rescanPlugins): a module that
    // never comes back from the loader is reported, and named, as before.
    WaitWatchdogPause holdWatchdog(*this);
    cascade::core::OwnedFrameScope loadScope(cascade::core::FrameScope::PluginsReload);
    cascade::core::breadcrumb::ActivityScope sentinelPluginActivity(cascade::core::breadcrumb::kReloadingPlugins);
    cascade::core::PhaseClock phases{cascade::core::PhaseClock::Publish{}};
    phases.begin(cascade::core::kReloadPhaseLoad);
    // (ADD ALL leaves plugin sites out, so what it brings is from the official list.)
    pluginHost_.stage(path, cascade::core::PluginOrigin::Official);
    phases.end();
}

void Engine::rescanPlugins() {
    // BLOCKING WORK THE APPLICATION ENTERS KNOWINGLY, and the one such path
    // this application actually has on its GUI thread: unloading and then
    // LoadLibrary-ing every installed plugin, off a disk that may be cold, a
    // network profile, or a drive that is spinning up. Twelve modules is a
    // normal count. That is a legitimate multi-second gap in the frame loop
    // and it is not a hang, so the watchdog is paused across it — which is
    // also what keeps the watchdog from suspending a thread that is inside the
    // loader (see the phase-1 note in hang_watchdog.cpp).
    //
    // Scope guard, because there is a `return` in the middle of this function.
    WaitWatchdogPause holdWatchdog(*this);
    // THE WATCHDOG IS EXCUSED, THE FRAME IS NOT (0.99.64, stub campaign B18): the pause above is an application-paced one - code that is expected to finish - and a reload that holds
    // the window for seconds is exactly the freeze the slow-frame record is for, so it is its own scope and counts (core/frame_timing.hpp). Opened only where the calling thread is the
    // frame loop's or has been lent the timer for the wait that stands in for this call (OwnedFrameScope); the free-running product's control thread is neither.
    cascade::core::OwnedFrameScope reloadScope(cascade::core::FrameScope::PluginsReload);
    // AND TOLD TO THE SENTINEL (core/breadcrumb.hpp), the same way: a death inside a plugin's load or unload is the most likely death this
    // application has, and the report should say it was in one. Raised for the length of the call - which is also the first load.
    cascade::core::breadcrumb::ActivityScope sentinelPluginActivity(cascade::core::breadcrumb::kReloadingPlugins);
    ++pluginScans_;  // (API 0.3 8.8: hashed into the lists' fingerprint, so a rescan rebuilds the block)

    // WHERE THE TIME WENT, in one log line per rescan (0.99.63). A session of 0.99.58 logged the line that opens a rescan and, 119.976 s
    // later, the first of the plugins it had loaded, with nothing between them: six different kinds of wait happen in this function, in a
    // row, and the log could not say which of them had held it. Nothing in the source waits 120 s, so the two minutes belonged to something
    // this program was waiting FOR - a plugin's destroy() joining a worker, a disk, the loader - and which one is the whole of the fix. A
    // scope guard, because there is a `return` in the middle of this function: the rescan that returns early still says how long it took to
    // get there.
    //
    // This measures; it bounds nothing and excuses nothing. AND IT PUBLISHES (0.99.84): the line below is only written when the rescan
    // ENDS, and field report 7591C65EFB69DD94 was a rescan that did not end - thirty seconds of `plugins-reload` with the stalled stack
    // ending in system modules, and nothing anywhere saying WHICH of the steps' waits had held it. A publishing clock mirrors the open
    // step's name for the watchdog to report (`reload-phase:`).
    cascade::core::PhaseClock phases{cascade::core::PhaseClock::Publish{}};
    struct ReloadLog {
        cascade::core::PhaseClock& clock;
        ~ReloadLog() {
            clock.end();
            clock.log("plugins: reload", cascade::core::HangWatchdog::kDefaultThresholdMs / 1000.0);
        }
    } reloadLog{phases};

    // THE REPORT CONTEXT LISTS THE LOADED PLUGINS, and this function changes them on every path out of it - including the early return
    // below, taken after every plugin has been unloaded - so the block is rendered on the way out rather than at one of the exits (0.99.62).
    DiagContextOnExit refreshOnExit{*this};
    // What the window's notices read of the installed modules follows the install records, on every way out too (0.99.118).
    struct NoticeFactsOnExit {
        Engine& engine;
        ~NoticeFactsOnExit() { engine.publishNoticeFacts(); }
    } noticeFactsOnExit{*this};

    // The plugin windows the user has OPEN ride through the rescan: their
    // identities are the plugin's name and its window's title, so a plugin
    // that survives the rescan keeps its window on screen and one that does
    // not simply has no window to show. (Until 0.79.1 this cleared the set
    // of CLOSED windows, which was then the only way to get one back; a
    // window now opens from its own row on the rail instead.)

    // The map pages are NOT cleared. The first version cleared them here,
    // and an adversarial review measured the cost: every MapView died, so a
    // rescan — which also fires from the plugin store's async catalogue fetch
    // and from installs, seconds after an unrelated click — silently reset
    // zoom, centre, selection and an active follow. Geometry is folded into
    // the saved store as a belt (a page whose plugin vanishes is pruned in
    // drawPluginWindows, and that prune re-syncs first), and the page
    // objects and their views all ride through the rescan untouched. A
    // plugin that reappears finds its page exactly
    // where it was.
    // (The belt is the window's, taken when it applies the release below - the engine used to call it through a hook,
    // beforePluginRescan, from this pass.)

    // A missing plugins directory is the normal case and yields an empty list
    // without an error — the host's documented behaviour, and the reason
    // nothing here reports a failure.
    pluginDir_ = (testHooks_.pluginDir != nullptr) ? testHooks_.pluginDir()
                                                   : cascade::core::PluginHost::defaultPluginDir();

    // WHERE, not just WHAT. The lines below say which modules loaded; none of
    // them said which of the two candidate directories they came from, and
    // that is the question every "my plugin vanished after an upgrade" report
    // actually asks - beside the exe for a portable or per-user install,
    // %LOCALAPPDATA%\foxsdr\plugins for a Program Files one or for a Store
    // package. One line, once per scan, naming the directory and the reason.
    if (cascade::core::runningInPackage()) {
        cascade::core::diagLogf("plugins: %s (this is a Store package: %s)", pluginDir_.c_str(),
                                cascade::core::packageIdentity().fullName.c_str());
    } else {
        cascade::core::diagLogf("plugins: %s", pluginDir_.c_str());
    }

    // ONE ordered sequence, and the order is the feature (see the enforcement
    // note in app_window.hpp). Nothing may hold a mapped module while files
    // are renamed, so the unload comes first — the same unload-then-touch-the
    // -file rule removeInstalledPlugin already follows.
    //
    // The RUNNER comes off before any of that, and in two steps. Detaching it
    // from the pipeline stops the DSP thread reaching it; clearing it then
    // destroys the decoder instances. Both must complete before unloadAll(),
    // because a live handle is memory inside a module that is about to be
    // unmapped, and destroy() is code inside that same module. Getting this
    // order wrong is a crash in someone else's DLL with no useful stack.
    if (!detachAndUnloadPlugins(&phases)) {
        // The interface is not framing: nothing was unmapped, nothing below may run (a scan over mapped modules is exactly
        // what the order above exists to prevent). Retried when it frames.
        deferPluginUnload(PluginUnloadOp::Rescan, std::string());
        return;
    }
    pluginEnforceError_.clear();

    // Un-quarantine BEFORE taking the inventory. Reconciliation and
    // planUpdates both key off "is the file there", and a plugin that this
    // code renamed aside last frame would otherwise read as deleted by the
    // user — which planUpdates deliberately refuses to update, taking away the
    // one remedy a retired plugin has.
    //
    // THE DISK'S SHARE of the rescan starts here: the folder is listed, the quarantined files are renamed back, and every installed file is
    // re-hashed against the record made when it was installed (loadInventory) - all synchronous.
    phases.begin(cascade::core::kReloadPhaseInventory);
    std::string restoreError;
    if (!restoreQuarantinedPlugins(restoreError)) { pluginEnforceError_ = restoreError; }

    // THE MANIFEST AS THIS SCAN IS ABOUT TO READ IT, noted before it is read: the signature taken below, after the quarantine, must find it
    // exactly so. The catalogue worker writes the manifest from its own thread, and a floor written between the read and the listing would
    // be in the signature and not in the blocked set - a retired plugin the next automatic rescan would then decline to look for. Three
    // numbers from one stat; this is the slow path, which has just taken the folder apart.
    struct ManifestStamp {
        bool present = false;
        std::uint64_t bytes = 0;
        std::int64_t when = 0;
    };
    const auto stampOfManifest = [this]() {
        ManifestStamp s;
        const std::filesystem::path m(cascade::core::PluginRepo::manifestPath(pluginDir_));
        std::error_code ec;
        const std::uintmax_t bytes = std::filesystem::file_size(m, ec);
        if (ec) { return s; }
        const std::filesystem::file_time_type when = std::filesystem::last_write_time(m, ec);
        if (ec) { return s; }
        s.present = true;
        s.bytes = static_cast<std::uint64_t>(bytes);
        s.when = static_cast<std::int64_t>(when.time_since_epoch().count());
        return s;
    };
    const ManifestStamp manifestRead = stampOfManifest();

    std::string invError;
    // A corrupt or absent manifest is an ordinary state and its own kind of
    // fail-open: nothing is recorded, so nothing is retired.
    (void)cascade::core::PluginRepo::loadInventory(pluginDir_, pluginInventory_, invError, &inventoryHashes_);
    // WHAT RECONCILIATION FOUND, one line each - above all a file whose bytes
    // are not the ones sha256-verified at install, which is a manual overwrite
    // or something worse. The fitted modules plate says it too
    // (changedSinceInstallNote); this is the record that outlives the window.
    for (const std::string& note : pluginInventory_.notes) {
        cascade::core::diagLogf("plugin inventory: %s", note.c_str());
    }
    pluginBlocked_ = cascade::core::PluginRepo::blockedPlugins(pluginInventory_.plugins,
                                                               pluginInventory_.policies);
    // PLUGINS REFUSED BEFORE THEY ARE LOADED are counted like those refused at load (0.99.64, core/health_events.hpp): retired by the
    // catalogue's floor, or built for another ABI - the reason class only, never which plugin. The ledger keeps one of each per session,
    // so every rescan may say it again.
    for (const cascade::core::BlockedPlugin& b : pluginBlocked_) {
        cascade::core::health::notePluginLoadRefused(b.reason == cascade::core::PluginBlockReason::AbiMismatch
                                                         ? cascade::core::health::LoadClass::Abi
                                                         : cascade::core::health::LoadClass::Retired);
    }

    // Judged afresh by this scan below; nothing is superseded by a scan that does not happen.
    pluginOldCopies_.clear();
    std::string quarantineError;
    if (!quarantineBlockedPlugins(quarantineError)) {
        // FAIL CLOSED. Scanning now would map the retired plugin along with
        // everything else, which is the precise state this feature exists to
        // prevent, so this run gets no plugins at all and says why.
        pluginEnforceError_ = quarantineError;
        return;
    }

    // LoadLibrary of every module, and each one's DllMain, and the descriptor query - the loader and whatever it has to read, off a disk that
    // may be cold or a scanner's.
    // THE SIGNATURE OF WHAT THE SCAN IS ABOUT TO LOAD (core/plugin_dir_signature.hpp), taken BEFORE it loads anything and AFTER the
    // quarantine, so it is the folder as the scan will see it - a retired module already renamed aside - and so equal to what the next check
    // finds if nobody touches the folder. A file that changes between this listing and the scan's own is then a difference the next check
    // sees, never one it misses. Kept only if the manifest in it is the one the inventory above read; judged at the end, with what the scan
    // loaded.
    cascade::core::PluginDirSignature scanSig;
    bool scanSigOk = (testHooks_.pluginDirSignature != nullptr ? testHooks_.pluginDirSignature
                                                               : &cascade::core::readPluginDirSignature)(pluginDir_, scanSig);
    if (scanSigOk) {
        const cascade::core::PluginDirSignature::Entry* m = scanSig.find(cascade::core::PluginRepo::manifestFileName());
        scanSigOk = (m != nullptr) == manifestRead.present &&
                    (m == nullptr || (m->bytes == manifestRead.bytes && m->writeTime == manifestRead.when));
    }

    phases.begin(cascade::core::kReloadPhaseLoad);
    // WHERE EACH FILE CAME FROM (0.99.74), from the install records the inventory above already read - the host reads no manifest of its
    // own. It is what lets the loader refuse to let a plugin site's module take a declared name from an official one
    // (resolveDuplicatePlugins).
    cascade::core::PluginFileOrigins origins;
    for (const cascade::core::InstalledPlugin& ip : pluginInventory_.plugins) {
        if (!ip.file.empty()) { origins[ip.file] = !ip.source.empty(); }
    }
    pluginHost_.scan(pluginDir_, origins);
    phases.begin(cascade::core::kReloadPhaseRestart);

    // WHICH PLUGINS ARE MAPPED, one line each, because plugins are
    // third-party code running in this process and "which one was loaded" has
    // already been the answer to real faults here. A load that FAILS is worth
    // more than one that succeeds, so both are recorded.
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (p.loaded) {
            cascade::core::diagLogf("plugin: loaded %s %s", p.name.c_str(),
                                    p.version.c_str());
        } else {
            // A refused plugin has no descriptor, so name and version are
            // empty - the FILE is the only thing that identifies it.
            const std::string leaf =
                std::filesystem::path(p.path).filename().string();
            cascade::core::diagWarnf("plugin: NOT loaded %s (%s)", leaf.c_str(),
                                     p.error.empty() ? "no reason given" : p.error.c_str());
        }
    }
    holdPluginsThatWouldNotLoad();
    // The module table has just changed - new code is mapped, and a fault
    // inside it would otherwise resolve to "?" with a bare address.
    cascade::core::refreshModuleTable();

    // Instances are created only after the scan has settled, and the pipeline
    // is only pointed at the runner once they exist — so the DSP thread never
    // sees a half-built set.
    //
    // The old copies this scan found superseded - what the store's clean-up key offers, judged against this scan and no older one.
    pluginOldCopies_ = cascade::core::supersededPlugins(pluginHost_.plugins(), pluginInventory_.plugins);
    // A PLUGIN THIS SCAN FOUND UNDER A NEW NAME (an update from the store, while running) has its settings before anything of it is built.
    followPluginSettingNames();
    refreshPluginRunner();

    // THE SCAN RAN TO ITS END: the signature taken above is what is loaded, and rescanPluginsIfChanged may take it as that - unless
    // something this scan did is not explained by files. A module REFUSED (not turned off as an old copy of another) may have been refused
    // for what the loader found outside the folder - a runtime a module needs, since installed - which no listing of the folder can show,
    // so such a scan is never skipped afterwards. An enforcement error (a rename that failed, a restore that failed) is a scan that did not
    // finish what it set out to.
    bool refused = false;
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (!p.loaded && p.supersededBy.empty()) { refused = true; }
    }
    pluginScanSig_ = std::move(scanSig);
    pluginScanSigValid_ = scanSigOk && pluginEnforceError_.empty() && !refused;
}

// WHICH PLUGIN, WHICH VERSION, WHY (0.99.119): the ledger counts a refused plugin by class only. A file with no install record has no catalogue id and is the
// person's own: it is not named.
void Engine::holdPluginsThatWouldNotLoad() {
    const auto hold = [this](const cascade::core::InstalledPlugin& ip, const std::string& why) {
        if (!ip.source.empty() || ip.id.empty()) { return; }
        const std::string about = ip.id + " " + ip.version + " " + why;
        if (std::find(pluginsNotLoaded_.begin(), pluginsNotLoaded_.end(), about) == pluginsNotLoaded_.end()) { pluginsNotLoaded_.push_back(about); }
    };
    for (const cascade::core::BlockedPlugin& b : pluginBlocked_) {
        hold(b.installed, b.reason == cascade::core::PluginBlockReason::AbiMismatch ? "wrong-abi" : "retired");
    }
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (p.loadFailure.empty()) { continue; }
        const std::string file = std::filesystem::path(p.path).filename().string();
        for (const cascade::core::InstalledPlugin& ip : pluginInventory_.plugins) {
            if (ip.file == file) {
                hold(ip, p.loadFailure);
                break;
            }
        }
    }
    reportPluginsThatWouldNotLoad();
}

void Engine::reportPluginsThatWouldNotLoad() {
    if (!usageChoiceRead_) { return; }
    std::vector<std::string> held;
    held.swap(pluginsNotLoaded_);
    if (!telemetryEnabled_) { return; }   // rule R: Usage off sends nothing
    for (const std::string& about : held) { cascade::core::health::reportPluginWouldNotLoad(about); }
}

void Engine::followPluginSettingNames() {
    if (!pluginSettingsLoaded_ || pluginApi_ == nullptr) { return; }
    // THE LOADED MODULES THE INSTALL RECORD KNOWS: the record is what gives a file its catalogue id. A module copied into the folder
    // by hand has none, and keeps the old, name-only behaviour.
    std::vector<cascade::core::PluginIdentity> known;
    std::vector<std::string> names;
    for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
        if (!lp.loaded) { continue; }
        names.push_back(lp.name);
        const std::string file = std::filesystem::path(lp.path).filename().string();
        for (const cascade::core::InstalledPlugin& ip : pluginInventory_.plugins) {
            if (!ip.id.empty() && ip.file == file) {
                known.push_back({cascade::core::pluginIdentityKey(ip.source, ip.id), lp.name});
                break;
            }
        }
    }
    const cascade::core::SettingsFollowPlan plan =
        cascade::core::followPluginSettings(pluginApi_->settingsSnapshot(), pluginSettingsNames_, known, names);
    // (The id alone in the log: a plugin site's key carries its address.)
    const auto idOf = [](const std::string& key) { return key.substr(key.find_last_of(' ') + 1u); };
    for (const cascade::core::SettingsCarry& c : plan.refused) {
        cascade::core::diagWarnf("plugins: %s was renamed from \"%s\" to \"%s\", but another plugin has used the old name too, so the settings "
                                 "saved under it were left where they are",
                                 idOf(c.id).c_str(), c.from.c_str(), c.to.c_str());
    }
    bool carried = false;
    for (const cascade::core::SettingsCarry& c : plan.carries) {
        if (pluginApi_->adoptSettings(c.from, c.to)) {
            carried = true;
            cascade::core::diagLogf("plugins: %s was renamed from \"%s\" to \"%s\": the saved settings were copied to the new name (the old entry "
                                    "is kept)",
                                    idOf(c.id).c_str(), c.from.c_str(), c.to.c_str());
        } else {
            cascade::core::diagWarnf("plugins: %s was renamed from \"%s\" to \"%s\", and its saved settings could not be copied (the settings "
                                     "store is full)",
                                     idOf(c.id).c_str(), c.from.c_str(), c.to.c_str());
        }
    }
    if (carried) {
        pluginSettings_ = pluginApi_->settingsSnapshot();
        pluginSettingsGen_ = pluginApi_->settingsGeneration();
    }
}

void Engine::rescanPluginsIfChanged() {
    // THE PAUSE THE RESCAN HOLDS, held across the listing that decides whether there is one: a folder that is slow to list is the case this
    // exists for, and the rescan it replaces would have listed it under this same pause and the same cap - a slow listing here is not a new
    // freeze to report.
    WaitWatchdogPause holdWatchdog(*this);
    // A listing that is slow is the same scope as the reload it would have been (see rescanPlugins).
    cascade::core::OwnedFrameScope reloadScope(cascade::core::FrameScope::PluginsReload);
    if (pluginScanSigValid_) {
        // PUBLISHED AS THE STEP `check` (0.99.84, core/plugin_reload_phases.hpp): a folder slow to list is the case this pause exists for,
        // and a freeze report taken while the listing hangs should say it was the listing - not leave the scope's `reload-phase: none`
        // pointing at the reload proper. The clock publishes only; there is no reload log line to lap.
        cascade::core::PhaseClock checking{cascade::core::PhaseClock::Publish{}};
        checking.begin(cascade::core::kReloadPhaseCheck);
        // The folder the scan would read now: the same call the rescan makes, so a folder that moved (the executable's own is no longer
        // writable, a package) is a different signature without further ado.
        const std::string dir = (testHooks_.pluginDir != nullptr) ? testHooks_.pluginDir() : cascade::core::PluginHost::defaultPluginDir();
        cascade::core::PluginDirSignature now;
        const bool listed = (testHooks_.pluginDirSignature != nullptr ? testHooks_.pluginDirSignature
                                                                      : &cascade::core::readPluginDirSignature)(dir, now);
        checking.end();
        if (listed && now == pluginScanSig_) {
            // Neither a name nor a path: which plugins there are is in the line each scan wrote when it loaded them.
            cascade::core::diagLogf("plugins: reload skipped - nothing changed since the last scan");
            return;
        }
    }
    rescanPlugins();
}

std::vector<cascade::core::PluginUpdate> Engine::plannedPluginUpdates() const {
    // Pure, and empty until a catalogue has been fetched this session:
    // catalog_ is only ever filled by the plugin store window - its first
    // open in a session, or CHECK NOW.
    return cascade::core::PluginRepo::planUpdates(catalog_, pluginInventory_.plugins);
}

std::vector<cascade::core::ScannedModule> Engine::scannedModules() const {
    std::vector<cascade::core::ScannedModule> out;
    for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
        // A module refused before its descriptor could be read has no name and no version: there is nothing to say about it by version. (Its
        // install record, if it has one, still speaks - see PluginRepo::installStateFor.)
        if (lp.name.empty() || lp.version.empty()) { continue; }
        cascade::core::ScannedModule m;
        m.file = std::filesystem::path(lp.path).filename().string();
        m.version = lp.version;
        // The catalogue id comes from the install record that names this file; the scan itself only knows the module's declared name.
        m.id = lp.name;
        for (const cascade::core::InstalledPlugin& ip : pluginInventory_.plugins) {
            if (!ip.id.empty() && equalsFileNameAscii(ip.file, m.file)) {
                m.id = ip.id;
                // ...and the source it was installed from (0.99.74): the id alone does not name it.
                m.source = ip.source;
                break;
            }
        }
        out.push_back(std::move(m));
    }
    return out;
}

Engine::InstallView Engine::installView() const {
    InstallView v;
    v.scanned = scannedModules();
    v.recordFiles.reserve(pluginHost_.plugins().size());
    for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
        v.recordFiles.push_back(std::filesystem::path(lp.path).filename().string());
    }
    return v;
}

cascade::core::InstallState Engine::pluginInstallState(const cascade::core::PluginCatalogEntry& e) const {
    return pluginInstallState(e, installView());
}

cascade::core::InstallState Engine::pluginInstallState(const cascade::core::PluginCatalogEntry& e, const InstallView& view) const {
    return cascade::core::PluginRepo::installStateFor(e, pluginInventory_.plugins, view.scanned);
}

std::string Engine::installedModuleFile(const cascade::core::PluginCatalogEntry& e) const {
    return installedModuleFile(e, installView());
}

std::string Engine::installedModuleFile(const cascade::core::PluginCatalogEntry& e, const InstallView& view) const {
    // The newest scanned copy of this id from this source: an update's "from" copy is the record to report, not nothing (the file the NEW
    // entry would write has never been on disk).
    const cascade::core::ScannedModule* best = nullptr;
    for (const cascade::core::ScannedModule& m : view.scanned) {
        if (m.id != e.id || m.source != e.source) { continue; }
        if (best == nullptr || cascade::core::PluginRepo::compareVersions(m.version, best->version) > 0) { best = &m; }
    }
    if (best != nullptr && !best->file.empty()) { return best->file; }
    const cascade::core::LoadedPlugin* lp = installedPluginRecord(e, view);
    return lp != nullptr ? view.recordFiles[static_cast<std::size_t>(lp - pluginHost_.plugins().data())] : std::string();
}

bool Engine::catalogEntryInstalled(const cascade::core::PluginCatalogEntry& e) const {
    return catalogEntryInstalled(e, installView());
}

bool Engine::catalogEntryInstalled(const cascade::core::PluginCatalogEntry& e, const InstallView& view) const {
    // BY PLUGIN ID AND VERSION (0.99.72), from the install records and the scan - see the declaration.
    if (pluginInstallState(e, view).kind != cascade::core::InstallStateKind::NotInstalled) { return true; }
    const cascade::core::PluginPlatform* p = e.thisPlatform();
    if (p == nullptr) { return false; }
    // Compare the SANITISED name — the exact name install() would write — so
    // a catalogue that spells its file oddly cannot make an already-installed
    // plugin look absent (and offer a second install that would then land
    // under a different name).
    std::string want;
    std::string err;
    if (!cascade::core::PluginRepo::sanitiseFileName(p->file, want, err)) { return false; }
    for (const std::string& have : view.recordFiles) {
        if (equalsFileNameAscii(have, want)) { return true; }
    }
    // The manifest too. A RETIRED plugin has been renamed out of the scan, so
    // the host has no record of it — but the file is very much installed, and
    // calling it absent would offer an Install where Update is the remedy.
    // missingFromDisk rows are excluded: those name a file the user deleted,
    // which really is not installed any more.
    for (const cascade::core::InstalledPlugin& ip : pluginInventory_.plugins) {
        if (!ip.missingFromDisk && equalsFileNameAscii(ip.file, want)) { return true; }
    }
    return false;
}

const cascade::core::LoadedPlugin* Engine::installedPluginRecord(
    const cascade::core::PluginCatalogEntry& e) const {
    return installedPluginRecord(e, installView());
}

const cascade::core::LoadedPlugin* Engine::installedPluginRecord(const cascade::core::PluginCatalogEntry& e, const InstallView& view) const {
    const cascade::core::PluginPlatform* p = e.thisPlatform();
    if (p == nullptr) { return nullptr; }
    // The SAME sanitised-name comparison catalogEntryInstalled makes, and for
    // the same reason: the name install() would write is the name to look for,
    // not the one the catalogue happens to spell.
    std::string want;
    std::string err;
    if (!cascade::core::PluginRepo::sanitiseFileName(p->file, want, err)) {
        return nullptr;
    }
    const std::vector<cascade::core::LoadedPlugin>& records = pluginHost_.plugins();
    for (std::size_t i = 0; i < records.size() && i < view.recordFiles.size(); ++i) {
        if (equalsFileNameAscii(view.recordFiles[i], want)) { return &records[i]; }
    }
    // No manifest fallback here, deliberately - see the header. A retired
    // module is installed and has no record; answering with something else's
    // record would be worse than answering "the host never saw it".
    return nullptr;
}

// THE REASONS ARE ENGLISH AND STAY ENGLISH HERE. ADD ALL compares one of them
// ("already installed"), the log records them and the web page is handed them,
// so each literal is marked FOX_TR_NOOP rather than translated, and every
// place that DRAWS one passes it through gui::trStoredReason(). The two that
// carry a value are made from the formats that function recognises.
std::string Engine::pluginInstallBlockedReason(int idx, bool acknowledged) const {
    return pluginInstallBlockedReason(idx, acknowledged, installView());
}

std::string Engine::pluginInstallBlockedReason(int idx, bool acknowledged, const InstallView& view) const {
    if (idx < 0 || idx >= static_cast<int>(catalog_.size())) {
        return FOX_TR_NOOP("no plugin selected");
    }
    // One transfer at a time. PluginRepo has a single progress/cancel pair,
    // so two concurrent operations would share one progress bar and one
    // Cancel button — and a cancel would hit whichever happened to look.
    // A picture on its way and a clean-up on a worker are transfers too (stub campaign B3): the same one slot.
    if (catalogPending_ || installPending_ || screenshotPending_ || cleanupPending_) {
        return FOX_TR_NOOP("a transfer is already in progress");
    }

    const cascade::core::PluginCatalogEntry& e = catalog_[static_cast<std::size_t>(idx)];
    // Same exact-match rule as the loader and as install() itself: a near-miss
    // ABI is how a struct layout change becomes memory corruption days later.
    if (e.abiVersion != static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION)) {
        return cascade::gui::pluginAbiMismatchReason(
            static_cast<unsigned>(e.abiVersion),
            static_cast<unsigned>(CASCADE_PLUGIN_ABI_VERSION));
    }
    if (e.thisPlatform() == nullptr) {
        return cascade::gui::pluginNoBuildReason(std::string(cascade::core::PluginRepo::hostOs()) +
                                                 "/" + cascade::core::PluginRepo::hostArch());
    }
    // No licence, no install. The plugin host already refuses to LOAD a module
    // that declares no licence (PluginRejection::MissingLicence), so an entry
    // with no licence in the catalogue is at best a download that could never
    // run — and at worst code whose terms nobody can see. Either way the user
    // cannot have "seen the licence" if there is not one.
    if (e.licence.empty()) { return FOX_TR_NOOP("the catalogue entry declares no licence"); }
    if (catalogEntryInstalled(e, view)) { return FOX_TR_NOOP("already installed"); }
    // companion applications shelf: a companion whose program this copy cannot obtain has nothing to fit (the website copy: the catalogue publishes no program; the Store
    // copy: the package holds none). Said before the notice gate, so nobody ticks a notice for something that cannot be fitted. No promise of when.
    // (From the cache, memory only: this runs on the pass, and the file reads moved to the worker - core/companion_state_cache.hpp. A row the worker has not
    // computed yet does not block; the install path checks the program again before anything is fetched.)
    cascade::core::companion::State companionState = cascade::core::companion::State::InPackage;
    if (e.companion.present && e.source.empty() && companionStates_.lookup(e.id, companionState) &&
        companionState == cascade::core::companion::State::NotAvailable) {
        return FOX_TR_NOOP("the program for this companion is not available in this copy of FoxSDR");
    }
    // THE ACKNOWLEDGEMENT GATE, last so it is the final thing standing between
    // a compatible, licensed, not-yet-installed plugin and the download.
    //
    // A PLUGIN FROM A SITE THE USER ADDED ALWAYS CARRIES A NOTICE (0.99.74): the page says it comes from somewhere else and that FoxSDR has
    // not reviewed it, whether or not its maker published a legal notice of their own, and the tick under that box is the consent. So the
    // gate asks for the acknowledgement of every such plugin - the same sentence, the same tick, the same web and ADD ALL paths a legal
    // notice always had.
    if ((!e.legalNotice.empty() || !e.source.empty()) && !acknowledged) {
        return cascade::gui::kLegalNoticeFirstReason;
    }
    // wire-c: a plugin that runs a separate PROGRAM needs the user's own consent on top of the licence tick (FOXAPP_OP_STORE_HELPER_CONSENT)
    if (e.helper.present && wireCHelperConsent_.count(cascade::core::PluginRepo::catalogueKey(e.source, e.id)) == 0) {
        return cascade::core::helperstore::kConsentRefusal;
    }
    return {};
}

void Engine::startAddAll(bool noticesAcknowledged, const std::string& acknowledgedId, bool updatesOnly) {
    if (addAllRun_.active || catalogPending_ || installPending_ || screenshotPending_ || cleanupPending_) { return; }
    // RE-PLANNED FROM LIVE STATE, not from the plan the key was drawn against.
    // The key was drawn one frame ago from a model built one frame ago, and
    // the whole point of this queue is that it acts over many frames.
    // PLANNED HERE (engine/stage3b-pre, docs/engine-stage3.md OPEN 5), from
    // the catalogue and the inventory, by the SAME rule the store window
    // letters its key from (core/add_all_plan.hpp) - so a headless engine
    // runs ADD ALL too. The one thing only the window knew, which module's
    // own notice tick is on, comes in the command (acknowledgedId).
    const std::vector<cascade::core::PluginUpdate> updates = plannedPluginUpdates();
    std::vector<AddAllRow> rows;
    rows.reserve(catalog_.size());
    const InstallView view = installView();
    for (int i = 0; i < static_cast<int>(catalog_.size()); ++i) {
        const cascade::core::PluginCatalogEntry& e = catalog_[static_cast<std::size_t>(i)];
        AddAllRow r;
        r.name = e.name;
        r.fitted = catalogEntryInstalled(e, view);
        const std::string key = cascade::core::PluginRepo::catalogueKey(e.source, e.id);
        for (const cascade::core::PluginUpdate& u : updates) {
            if (cascade::core::PluginRepo::catalogueKey(u.source, u.id) == key && !u.toVersion.empty()) { r.hasUpdate = true; }
        }
        // (A site's plugin always carries the notice the install gate asks about: see pluginInstallBlockedReason.)
        r.hasNotice = !e.legalNotice.empty() || !e.source.empty();
        // A PLUGIN FROM A SITE THE USER ADDED IS NEVER IN THE RUN, to fetch or to update (core/add_all_plan.hpp; the 0.99.74 rule). B3 moved the sites into this
        // engine: their entries are in catalog_ with `source` set, and the rows were built without saying so - so the run this engine started disagreed with the
        // key the window had lettered and counted from its own model (where a site row is third-party): a stranger's native module, which FoxSDR has not reviewed,
        // was downloaded, checked against the site's own catalogue and loaded on the strength of the one box that acknowledges the OFFICIAL plugins' notices; and
        // an already fitted one was replaced by whatever the site had published since, with no fresh consent. Each is fitted from its own page (the notice, the
        // tick); this key does not touch them. (Deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31.)
        r.thirdParty = !e.source.empty();
        r.blockedReason = pluginInstallBlockedReason(i, !acknowledgedId.empty() && key == acknowledgedId, view);
        r.blockedReasonIfAcknowledged = pluginInstallBlockedReason(i, true, view);
        rows.push_back(std::move(r));
    }
    AddAllCatalogue cat;
    cat.haveCatalogue = !catalog_.empty();
    cat.listedNothing = !catalogStatus_.empty();
    cat.lastCheckFailed = !catalogError_.empty();
    cat.busy = catalogPending_ || installPending_ || screenshotPending_ || cleanupPending_;
    AddAllRule plan = planAddAllRows(rows, cat, noticesAcknowledged);
    if (updatesOnly) {
        // UPDATE ALL (0.99.72): the same queue with nothing to fetch in it. What is passed over for want of a build or a notice is not this
        // key's business, so it is not listed either; "nothing to update" is its own reason.
        plan.install.clear();
        plan.skipped.clear();
        if (cat.haveCatalogue && !cat.busy && plan.update.empty()) {
            plan.blockedReason = FOX_TR_NOOP("every module in the catalogue is already fitted, and none has a newer build");
        }
    }
    if (!plan.blockedReason.empty()) {
        installError_ = plan.blockedReason;
        return;
    }

    addAllRun_ = AddAllRun{};
    // BY CATALOGUE KEY (0.99.74): the id for an official plugin, "<id>@<site>" for a site's.
    for (const int i : plan.install) {
        const cascade::core::PluginCatalogEntry& pe = catalog_[static_cast<std::size_t>(i)];
        addAllRun_.ids.push_back(cascade::core::PluginRepo::catalogueKey(pe.source, pe.id));
        addAllRun_.isUpdate.push_back(false);
    }
    for (const int i : plan.update) {
        const cascade::core::PluginCatalogEntry& pe = catalog_[static_cast<std::size_t>(i)];
        addAllRun_.ids.push_back(cascade::core::PluginRepo::catalogueKey(pe.source, pe.id));
        addAllRun_.isUpdate.push_back(true);
    }
    if (addAllRun_.ids.empty()) { return; }
    addAllRun_.active = true;
    addAllRun_.total = addAllRun_.ids.size();
    addAllSummary_.clear();
    addAllFailed_ = false;
    installError_.clear();
    installReport_.clear();
    cascade::core::diagLogf(
        "plugin store: add all starting - %zu to fetch, %zu to update, %zu passed over",
        plan.install.size(), plan.update.size(), plan.skipped.size());
    for (const std::string& s : plan.skipped) {
        cascade::core::diagLogf("plugin store: add all - passing over %s", s.c_str());
    }
}

void Engine::pumpAddAll() {
    if (!addAllRun_.active) {
        // A run that is gone with a rescan still owed (cleared from outside, a test's reset): the files it wrote are loaded now, once.
        if (rescanAfterAddAll_) { rescanAfterRun(); }
        return;
    }
    // A transfer is in flight, or a catalogue fetch is: wait. Nothing here
    // cancels anything - CANCEL is the user's key and it stops the transfer,
    // which this queue then records as a failure and carries on past.
    //
    // (A clean-up on a worker - an update's own - and a picture are transfers too: a start would be refused, and a refused start is not a
    // failure to be stepped past. A picture cannot be on its way during a run: the queue waits behind it.)
    if (installPending_ || catalogPending_ || cleanupPending_ || screenshotPending_) { return; }

    while (addAllRun_.next < addAllRun_.ids.size()) {
        const std::string id = addAllRun_.ids[addAllRun_.next];
        const bool wantUpdate = addAllRun_.isUpdate[addAllRun_.next];
        ++addAllRun_.next;

        // THE ROW IS LOOKED UP AGAIN BY ID. catalog_ may have been replaced
        // since the queue was built, and an entry that is no longer there is a
        // failure with a reason rather than a silent skip.
        const int idx = catalogIndexByKey(id);
        if (idx < 0) {
            ++addAllRun_.failed;
            addAllRun_.failures.emplace_back(id, FOX_TR_NOOP("no longer in the catalogue"));
            cascade::core::diagLogf(
                "plugin store: add all - %s FAILED: no longer in the catalogue", id.c_str());
            continue;
        }
        const cascade::core::PluginCatalogEntry& e = catalog_[static_cast<std::size_t>(idx)];
        addAllRun_.currentName = e.name;

        // A DOWNLOAD THAT FAILED WITH A 404 OR A CHECKSUM THAT DID NOT MATCH was tried again after a fresh read (armRetry). If that read still names the very
        // same build, trying it again would only fail the same way: it is the failure, with the words the download gave.
        const auto rf = retryFacts_.find(id);
        if (rf != retryFacts_.end()) {
            const cascade::core::PluginPlatform* np = e.thisPlatform();
            const bool sameBuild = np != nullptr && np->url == rf->second.url && np->sha256 == rf->second.sha;
            const std::string origError = rf->second.error;
            retryFacts_.erase(rf);
            if (sameBuild) {
                ++addAllRun_.failed;
                addAllRun_.failures.emplace_back(e.name, origError);
                noticeRun_.push_back({id, std::string()});   // (the failed transfer is still this run's arrival, with no file)
                cascade::core::diagLogf("plugin store: add all - %s FAILED: %s", e.name.c_str(), origError.c_str());
                continue;
            }
        }

        if (wantUpdate) {
            const std::vector<cascade::core::PluginUpdate> plans = plannedPluginUpdates();
            bool started = false;
            for (const cascade::core::PluginUpdate& u : plans) {
                if (cascade::core::PluginRepo::catalogueKey(u.source, u.id) != id) { continue; }
                startUpdate(u);
                started = installPending_;
                break;
            }
            if (started) { return; }
            // The catalogue no longer offers a newer build for it - most
            // likely because the fetch that was already in flight installed
            // it. Not a failure; nothing is owed.
            continue;
        }
        // THE SAME GATE, RE-TESTED AT THE MOMENT IT STARTS. The queue was
        // planned frames ago and an install that has landed since can have
        // changed this answer - "already installed" most of all. Asked with
        // the notice acknowledged, because being IN this queue is the
        // acknowledgement the user gave at the key.
        const std::string blocked = pluginInstallBlockedReason(idx, true);
        if (!blocked.empty()) {
            if (blocked == "already installed") { continue; }
            ++addAllRun_.failed;
            addAllRun_.failures.emplace_back(e.name, blocked);
            cascade::core::diagLogf("plugin store: add all - %s FAILED: %s", e.name.c_str(),
                                    blocked.c_str());
            continue;
        }
        startInstall(e);
        if (installPending_) { return; }
    }

    // --- the queue is empty: ONE rescan for everything the run wrote, then say what happened ---------------
    rescanAfterRun();

    //
    // TWICE, FROM THE SAME FACTS: in English for the log, and in the language
    // in force for the panel. The count is one format string, and each
    // reason is the English one translated where it is shown - PluginRepo's
    // own words, which no catalogue holds, come through unchanged.
    char buf[256];
    std::snprintf(buf, sizeof buf, "%d installed, %d failed", addAllRun_.installed,
                  addAllRun_.failed);
    std::string logged = buf;
    addAllSummary_ = cascade::core::formatText(tr("%d installed, %d failed"),
                              addAllRun_.installed, addAllRun_.failed);
    addAllFailed_ = addAllRun_.failed > 0;
    if (addAllRun_.failed > 0) {
        // NAMED, WITH THE REASON EACH GAVE. "3 failed" is a number nobody can
        // act on; the reason PluginRepo wrote is the only evidence the user
        // has, and it is carried through word for word.
        logged += ".";
        addAllSummary_ += ".";
        for (const auto& [name, reason] : addAllRun_.failures) {
            logged += " " + name + ": " + reason + ".";
            addAllSummary_ += " " + name + ": " + cascade::gui::trStoredReason(reason) + ".";
        }
    }
    cascade::core::diagLogf("plugin store: add all finished - %s", logged.c_str());
    addAllRun_.active = false;
    addAllRun_.currentName.clear();
    // THE TICK WAS FOR THIS RUN. It named the notices this run would take, and
    // the run has taken them; the next press is a new decision. (The standard
    // window sees the run's entry leave STORE_ACTIVITY, or the summary arrive,
    // and clears the tick itself: AppWindow::storeLists.)
    host_->onAddAllFinished();
}

void Engine::removeInstalledPlugin(const std::string& fileName) {
    installError_.clear();
    installReport_.clear();

    // WINDOWS CANNOT DELETE A MAPPED IMAGE. A loaded plugin's DLL is open in
    // this process, and fs::remove on it fails with a sharing violation. Two
    // honest answers were available: unload first, or report the failure. We
    // unload — a Remove button that only works after a restart is not a
    // feature — and the rescan below reloads every survivor in the same
    // frame, so the visible effect is that ONE plugin disappears.
    //
    // Through detachAndUnloadPlugins(), NOT unloadAll() directly. This called
    // unloadAll() on its own, on the since-falsified premise that "nothing in
    // the product holds a decoder instance across frames yet" — the runner,
    // the panel/track-source UI handles, the basemap and the track-info
    // client all do, which is exactly why rescanPlugins() takes them off in a
    // prescribed order first. Unmapping a module out from under live handles
    // is undefined behaviour in third-party code, and whatever it does next it
    // is not "remove one plugin".
    //
    // If the delete still fails — the file is open in another process, or
    // permissions changed — PluginRepo's reason is shown verbatim in red and
    // the rescan puts everything back exactly as it was. Nothing is lost and
    // nothing is claimed that did not happen.
    if (!detachAndUnloadPlugins()) {
        deferPluginUnload(PluginUnloadOp::Remove, fileName);
        return;
    }
    pluginHost_.releaseStaged(fileName);   // (one loaded ahead of its scan holds the file)
    std::string err;
    if (pluginRepo_.remove(pluginDir_, fileName, err)) {
        // The breadcrumb trail (core/event_trail.hpp): a plugin was unfitted by the person.
        cascade::core::trail::note(cascade::core::trail::Event::PlugUnfit);
        std::string removedBuf;
        cascade::core::formatUtf8(removedBuf, tr("Removed %s"), fileName.c_str());
        installReport_ = removedBuf;
    } else {
        installError_ = err;
    }
    rescanPlugins();
}

void Engine::refreshPluginRunner(bool allRadios) {
    // A SOURCE CHANGE ON AN ADDED RADIO (stage 6): its own decoders against its own new rate and centre, and nothing else. The plugin UI's half (the directive below) is not
    // rebuilt for it - no plugin was added or removed, and a track source rebuilt for another radio's retune would lose its targets.
    if (!allRadios && scopedSlot() != 0u) {
        pushPluginHoldSets();
        rebuildRunnerOf(scopedSlot());
        rebuildMuteStates();
        return;
    }
    // Decoder instances are created FOR a sample rate and a centre frequency,
    // so they are only valid for the source that was active when they were
    // built. Both change when the user switches source, opens a file, or when
    // a saved configuration restores a device at startup.
    //
    // That last case is what made this necessary. rescanPlugins() runs during
    // construction, BEFORE the config restores the source, so the first build
    // saw the generator's defaults - and an ADS-B plugin created against a
    // 100 MHz centre correctly reported "receiver is at 100.000 MHz" while the
    // radio sat on 1090 MHz. The decoder was right and the host had lied to it.
    //
    // Rebuilding rather than retuning, because the RATE cannot be changed on a
    // live instance: the ABI passes it to create() and nothing else.
    //
    // THE STOP LIST GOES DOWN FIRST, before either rebuild, because it decides
    // what those rebuilds create. Pushed on every refresh rather than only when
    // it changes: this function runs after every rescan, and a rescan is
    // exactly when the two halves have been cleared and could otherwise start a
    // plugin the user stopped.
    //
    // AND THE DORMANT SET WITH IT (0.99.73, stub campaign B2): the plugins set to AUTO that nothing is using are given no instance by these
    // wholesale rebuilds either, so a new source or rate recreates only what is running. A plugin pinned to ALWAYS is running by
    // definition; it is marked so here, before the sets are worked out - and so is one that is in use for as long as it is fitted (a
    // processor in the audio chain), which this rebuild builds like an ALWAYS one, so its first lifecycle step has nothing to wake. A
    // WINDOW-LESS HOST (no front end installed) treats AUTO as pinned and marks every such plugin running too (engine_plugin_run.cpp).
    for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
        if (!lp.loaded) { continue; }
        const std::string lkey = cascade::core::pluginKey(lp);
        if (lkey.empty()) { continue; }
        const cascade::core::PluginRun mode = pluginRunMode(lkey);
        const std::string lid = cascade::core::pluginRunId(lkey);
        if (mode == cascade::core::PluginRun::Always ||
            (mode == cascade::core::PluginRun::Auto &&
             (cascade::core::pluginCapsStandingDuty(lp.capabilities) || !frontEndPresent()))) {
            pluginLife_[lid].running = true;
        } else if (mode == cascade::core::PluginRun::Stopped) {
            pluginLife_[lid].running = false;
        }
    }
    // The runner's stop and dormant sets and the API core's stop set (set at once, so a stopped plugin's marks and commands leave the
    // screen now and its queued requests are refused); the plugin UI's own copies ride in the directive below.
    pushPluginHoldSets();
    // THE HOST TABLE FIRST, THEN THE DECODERS (0.99.31). The ABI promises that
    // attach() runs before any capability's create() (CascadeHostClientApi);
    // the runner used to be rebuilt first, so on the first rebuild of a
    // session a decoder's create() ran before its plugin had been handed the
    // table. With host API level 1 a plugin reads its settings and the
    // receiver from there, so the promise is now kept: the GUI half (which is
    // what attaches) is rebuilt here, and the runner below it.
    //
    // The GUI-side capabilities are rebuilt HERE too, and for the same reason:
    // a track source created against one receiver state should not survive a
    // source change. Doing it in this one function means the two halves of the
    // plugin system can never disagree about which plugins are live.
    //
    // Services are installed BEFORE rebuild, because the ABI promises attach()
    // runs before any capability's create() and a tracker may read the
    // receiver while building its initial state.
    cascade::core::HostServices svc;
    // THE CENTRE A PLUGIN READS IS THE PUBLISHED ONE (pump move step P3): this is called from the plugin UI's thread (a tracker's
    // poll) or a plugin's own worker, and the active source is swapped by the pass - a read of it from outside the pass is a read
    // of an object that can be replaced under it. The published state is the pass's own copy of the same figure, at most one pass
    // old. Before the first publish there is no pass beside this call (the scan in initialise), so the source is read directly.
    //
    // WHICH RADIO (stage 6): the runner labels every call it makes into plugin code with its radio (PluginRunner::currentRadio), so a decoder that asks from inside create(),
    // process() or destroy() is answered from the radio it is running on; a call from anywhere else (a plugin's own thread, the window's poll) is answered from the first radio's.
    svc.centreHz = [this] {
        const std::uint32_t radio = std::max<std::uint32_t>(1u, cascade::core::PluginRunner::currentRadio());
        cascade::core::PublishedState ps;
        if (radio != 1u) {
            const std::shared_ptr<cascade::core::ReceiverSnapshot> snap = snapshotOf(radio);
            return (snap != nullptr && snap->read(ps)) ? ps.rx.centreHz : 0.0;
        }
        if (rx().receiverSnapshot_->read(ps)) { return ps.rx.centreHz; }
        return controlThreadRunning() ? 0.0 : rx().pipeline_.activeSource().centerFrequencyHz();
    };
    svc.sampleRateHz = [this] {
        const std::uint32_t radio = std::max<std::uint32_t>(1u, cascade::core::PluginRunner::currentRadio());
        if (radio != 1u) {
            cascade::core::PublishedState ps;
            const std::shared_ptr<cascade::core::ReceiverSnapshot> snap = snapshotOf(radio);
            return (snap != nullptr && snap->read(ps)) ? ps.rx.sampleRateHz : 0.0;
        }
        return rx().pipeline_.rawBandRateHz();   // what a plugin's raw I/Q really is (the source's own rate when the chain refused to follow it)
    };
    svc.unixTimeMs = [] {
        return static_cast<std::int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
    };
    // THE LEGACY request_tune IS QUEUED, NOT APPLIED (pump move step P3, owner decision 1; plugin_abi.h's request_tune text).
    // PluginUi has already applied the per-plugin permission - stopped, requester recorded, granted - and this runs on
    // WHICHEVER THREAD THE PLUGIN CALLED FROM (the GUI thread inside a poll, or its own worker), so it must not touch the
    // receiver: it queues the retune on the API core, keyed on the module, and answers OK meaning ACCEPTED. The pass applies it
    // in applyPluginApi, at its next plugin phase, after checking the grant again. What it can still tell the plugin at the
    // call is "no device": a source with no usable rate is one nothing has opened (there is no isOpen() on the IqSource
    // interface, and the signal generator has a rate) - read from the published state, the pass's own copy of the same figure,
    // not from the pipeline (a read of the source from outside the pass).
    svc.tuneFrom = [this](const std::string& key, double hz) -> std::int32_t {
        cascade::core::PublishedState ps;
        // The plugin's own radio's state (stage 6): a plugin on radio 2 asking to tune is asking about radio 2.
        const std::shared_ptr<cascade::core::ReceiverSnapshot> snap = snapshotOf(pluginApi_->clientRadio(key));
        if (snap != nullptr && snap->read(ps) && !(ps.rx.sampleRateHz > 0.0)) { return CASCADE_TUNE_NO_DEVICE; }
        return pluginApi_->queueCentreRetune(key, hz);
    };
    // THE GRANTS GO IN BEFORE THE DIRECTIVE: a plugin may ask for the receiver from inside its attach(), and must be answered
    // by the grant the user gave, not by a clear() the rescan did. They go straight to the core (thread-safe) and never
    // through the directive - a toggle must not rebuild a plugin's instances, and a grant applied from a directive posted a
    // moment ago could overwrite one the user has just changed.
    applyPluginTuneGrants();
    applyPluginSettingsGrants();
    applyPluginTransmitGrants();
    // THE BASEMAP, if a plugin supplies one. The first loaded plugin declaring
    // the capability wins: two basemaps cannot both be the map, and picking
    // silently by load order is more predictable than picking by some quality
    // the user cannot see. A rescan that removed the plugin takes its tiles - and its textures - with it (the release).
    //
    // A STOPPED plugin is skipped here too, and that is the whole of what
    // "stopped" means for a basemap: the map falls back to its built-in
    // coastlines rather than keeping tiles from a plugin the user has switched
    // off. Skipping it in the runner and the UI half but not here would leave
    // the stopped plugin drawing the entire map background.
    // (A DORMANT plugin is NOT skipped here: a basemap is a static table the map draws from, with no instance to create or poll, so being
    // dormant changes nothing about it - only STOPPED does. chooseBasemapAndTrackInfo is the one choice, shared with the life-only directive.)
    // Track enrichment, by the same first-wins rule and for the same reason.
    const CascadeBasemapApi* wantBasemap = nullptr;
    const CascadeTrackInfoApi* wantTrackInfo = nullptr;
    std::string wantBasemapPlugin;
    std::string wantTrackInfoPlugin;
    const CascadeTrackPhotoApi* wantTrackPhoto = nullptr;
    chooseBasemapAndTrackInfo(wantBasemap, wantTrackInfo, &wantBasemapPlugin, &wantTrackInfoPlugin, &wantTrackPhoto);
    // THE DIRECTIVE: what the plugin UI is to be built over, as values. The interface rebuilds its track sources, panels and
    // instruments, attaches the host table (the ABI's attach(), before any capability's create()) and the basemap and the
    // track-info client from it, on its own thread. Where that thread is not this one the wait is bounded and is NOT an error
    // when it runs out - nothing is being unmapped - but it is why a decoder's create() below can overtake the attach() of a
    // plugin the interface has not yet been given, so it is said.
    {
        cascade::core::PluginDirective d;
        d.plugins = pluginHost_.plugins();
        d.stopped = stoppedPluginIds();
        d.dormant = pluginDormantIds_;
        d.services = std::move(svc);
        d.basemap = wantBasemap;
        d.trackInfo = wantTrackInfo;
        d.trackPhoto = wantTrackPhoto;
        d.basemapPlugin = std::move(wantBasemapPlugin);
        d.trackInfoPlugin = std::move(wantTrackInfoPlugin);
        if (!deliverPluginDirective(std::move(d))) {
            cascade::core::diagWarnf(
                "plugins: the interface had not applied the plugin directive (it is not framing; waited at most %d ms); the decoders are built without it",
                static_cast<int>(kPluginUiHandshake.count()));
        }
    }
    // The receiver's stream clock, which the runner writes and the
    // level-1 get_stream_info reads (CascadeStreamInfo).
    pluginRunner_.setStreamClock(pluginApi_->streamClock());
    // A REBUILD DESTROYS THE TRANSMIT INSTANCES: a plugin that is keyed loses its key and its window here (stub campaign B13), not a block later; one that is merely armed
    // is left as it is (its instances come back asking, and the window is still the operator's).
    txPluginModuleGoing(std::string(), "the plugins were rebuilt");
    // EVERY RADIO'S DECODERS, each against its own source (stage 6), or - for a source change on the first radio - the first radio's alone. While the patch runs the
    // receivers' decoders stand down (rebuildRunnerOf clears them): the patch has its own instances of these plugins, and a second set fed the generator's noise would
    // overwrite what the patch finds, a plugin publishing its map targets through ONE snapshot per module (the ADS-B plugin says so in its own source).
    if (allRadios) {
        rebuildAllRunners();
    } else {
        rebuildRunnerOf(0u);
    }
    // AND THE MUTE SNAPSHOT AFTER THE REBUILD, not before it. It carries the
    // running state, and running now means the runner is ACTUALLY FEEDING the
    // plugin (see rebuildMuteStates) - a question only the rebuild above can
    // answer, because it is the rebuild that decides which decoders the
    // receiver's current rate can drive. Built first, this would answer it
    // from the receiver the user has just left.
    rebuildMuteStates();

    // (The demonstration instruments' windows, the basemap and the track-info client are the interface's, chosen from the
    // directive above and applied on its thread: the engine used to reach them through three hooks - showDemonstrationInstrument,
    // attachBasemap and attachTrackInfo - from this pass. The grants are not re-applied here: they are the core's, set before the
    // directive, and nothing between clears them.)
}

bool Engine::applyReceiverPosition(double latDeg, double lonDeg) {
    // REFUSED RATHER THAN CLAMPED, and by the same positive range test the
    // config sanitizer uses, so a typo cannot silently install a receiver at
    // the pole and quietly make every distance wrong. Every caller - the
    // toolbar's button, the satellites window's coordinate cells, a click on
    // that window's map - gets the same refusal, because a check written once
    // per entry point is a check that will eventually be missing from one.
    // The predicate also refuses 0,0 (receiverPositionAcceptable says why).
    if (!cascade::gui::receiverPositionAcceptable(latDeg, lonDeg)) { return false; }
    rxLat_ = latDeg;
    rxLon_ = lonDeg;
    rxSet_ = true;
    // The typed fields, every map page's home, the scope and the coverage map follow in the WINDOW, which looks at the
    // position the state carries once a frame (AppWindow::followReceiverPosition; window port group 14, part a) - the
    // engine no longer calls it from its pass.
    return true;
}

void Engine::pollGpsReader() {
    cascade::core::NmeaFix fix;
    if (!gpsReader_.takeFix(fix)) { return; }
    // THE ONE DOOR. applyReceiverPosition moves every map page's home, tells
    // the scope, discards the coverage measured from the old origin and puts
    // the typed fields in step; a GPS fix that bypassed it would set a
    // position the rest of the application did not know about. It applies
    // the same predicate the reader already did, so a refusal here means the
    // two rules have drifted - said on screen and in the log (as a fact, not
    // a coordinate) rather than swallowed.
    if (applyReceiverPosition(fix.latDeg, fix.lonDeg)) {
        gpsRefusal_.clear();
        // (The rail's "Receiver position" fold opens when the fix lands: the window sees the GPS entry go to Fixed and
        // does that itself - AppWindow::readGpsRow, window port group 14 part b. The engine no longer calls it.)
        cascade::core::diagLogf("gps: fix applied as the receiver position");
    } else {
        gpsRefusal_ = tr("The GPS fix was refused by the position rule (off the globe, or 0,0).");
        cascade::core::diagWarnf("gps: fix refused by the acceptance rule");
    }
}

void Engine::rebuildPatchCatalogue() {
    patchCatalogue_.clear();
    patchApis_.clear();
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (!p.loaded) { continue; }
        // A PLUGIN THE USER HAS STOPPED IS STILL A PART (owner, 2026-10-26:
        // "make so the plugin doesn't have to be on to get the components").
        // Until then a stop took the plugin out of the patch as well, so the
        // parts bin and the blueprints list offered nothing for it until it
        // was switched on in DECODE first. A patch decoder is built and fed
        // by the patch's own runner (patch_runner.hpp), never by
        // pluginRunner_, so a stop now governs only the receiver's copy of
        // the plugin, and a patch node that names it runs either way.
        // (Master's 0.99.94, 5584212c, applied to the Engine, which holds the catalogue since stage 4.)
        const std::string key = cascade::core::pluginKey(p);
        // One entry per decoder table, so a module with both an audio and an
        // I/Q decoder is two parts - with the same key and different inputs.
        if (p.decoder != nullptr) {
            cascade::core::patch::DecoderInfo info;
            info.key = key;
            info.name = p.name;
            info.feed = cascade::core::patch::PortType::Audio;
            info.requiredRateHz = static_cast<double>(p.decoder->requiredRateHz);
            info.tracks = p.trackSource != nullptr;   // it can put targets on a map
            info.privateData = (p.capabilities & CASCADE_FLAG_PRIVATE_DATA) != 0u;   // its lines and its face are marked
            patchCatalogue_.push_back(info);
            cascade::core::patch::PluginApis a;
            a.audio = p.decoder;
            patchApis_.push_back(a);
        }
        if (p.iqDecoder != nullptr) {
            cascade::core::patch::DecoderInfo info;
            info.key = key;
            info.name = p.name;
            info.feed = cascade::core::patch::PortType::Iq;
            info.requiredRateHz = p.iqDecoder->requiredRateHz;
            info.tracks = p.trackSource != nullptr;   // it can put targets on a map
            info.privateData = (p.capabilities & CASCADE_FLAG_PRIVATE_DATA) != 0u;   // its lines and its face are marked
            patchCatalogue_.push_back(info);
            cascade::core::patch::PluginApis a;
            a.iq = p.iqDecoder;
            patchApis_.push_back(a);
        }
        // A PICTURE decoder (APT, WEFAX, SSTV) - either input, through one
        // table - is a part too, showing its picture on its own face.
        if (p.imageDecoder != nullptr) {
            cascade::core::patch::DecoderInfo info;
            info.key = key + cascade::core::patch::kImageKeySuffix;
            info.name = p.name;
            info.feed = p.imageDecoder->inputKind == CASCADE_INPUT_IQ
                            ? cascade::core::patch::PortType::Iq
                            : cascade::core::patch::PortType::Audio;
            info.requiredRateHz = p.imageDecoder->requiredRateHz;
            info.image = true;
            info.tracks = p.trackSource != nullptr;   // it can put targets on a map
            info.privateData = (p.capabilities & CASCADE_FLAG_PRIVATE_DATA) != 0u;   // its lines and its face are marked
            patchCatalogue_.push_back(info);
            cascade::core::patch::PluginApis a;
            a.image = p.imageDecoder;
            patchApis_.push_back(a);
        }
    }
}

bool Engine::patchDecoderIsShown(cascade::core::patch::NodeId node) const {
    return cascade::core::patch::decoderIsShown(patchGraph_, node);
}

std::vector<cascade::gui::IndexedPreset> Engine::validatedPresets(
    const cascade::core::LoadedPlugin& p) const {
    std::vector<cascade::gui::IndexedPreset> out;
    if (p.preset == nullptr) { return out; }
    // (THE PRESET TABLE'S TWO CALLS ARE GUARDED, plugin containment P1: a fault in count() or get() is absorbed and the plugin has no presets.)
    cascade::core::fault::Slot* const presetSlot = cascade::core::fault::slotFor(cascade::core::pluginKey(p));
    const std::uint32_t n =
        cascade::gui::cappedPresetCount(cascade::core::calls::presetCount(presetSlot, p.preset), kMaxPresetsPerPlugin);
    out.reserve(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        cascade::gui::IndexedPreset ip;
        ip.index = i;
        ip.preset.structSize = static_cast<std::uint32_t>(sizeof(CascadePreset));
        if (cascade::core::calls::presetGet(presetSlot, p.preset, i, &ip.preset) != 1) { continue; }
        // Third-party numbers about to command a radio. A frequency that is
        // not a frequency is refused here rather than handed to a driver;
        // cascade::gui::presetIsValid is written as a positive test because
        // the negation would accept NaN.
        if (!cascade::gui::presetIsValid(ip.preset)) { continue; }
        out.push_back(ip);
    }
    return out;
}

const std::vector<std::vector<cascade::gui::IndexedPreset>>& Engine::fittedPresets() {
    const std::vector<cascade::core::LoadedPlugin>& records = pluginHost_.plugins();
    if (!fittedPresetsKnown_ || fittedPresets_.size() != records.size() || fittedPresetsKey_[0] != apiPluginPathsHash_ || fittedPresetsKey_[1] != pluginScans_ ||
        fittedPresetsKey_[2] != pluginFaultGen_) {
        fittedPresetsKey_[0] = apiPluginPathsHash_;
        fittedPresetsKey_[1] = pluginScans_;
        fittedPresetsKey_[2] = pluginFaultGen_;
        fittedPresets_.assign(records.size(), {});
        for (std::size_t i = 0; i < records.size(); ++i) { fittedPresets_[i] = validatedPresets(records[i]); }
        fittedPresetsKnown_ = true;
    }
    return fittedPresets_;
}

std::vector<cascade::core::UserPreset> Engine::userPresetsForPlugin(
    const cascade::core::LoadedPlugin& p) const {
    return cascade::core::userPresetsFor(
        userPresets_, cascade::core::userPresetKey(cascade::core::pluginKey(p)));
}

void Engine::applyUserPresetEdit(const PendingUserPresetEdit& edit) {
    if (edit.op == PendingUserPresetEdit::Op::None) { return; }
    // Re-found by key, never carried from the press: the plugin may have been
    // removed between the press and this safe point, and a save against a
    // plugin that is no longer there is a silent no-op.
    const cascade::core::LoadedPlugin* found = nullptr;
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (cascade::core::pluginKey(p) == edit.pluginFileKey) {
            found = &p;
            break;
        }
    }
    if (found == nullptr) { return; }
    const std::string key = cascade::core::userPresetKey(edit.pluginFileKey);

    if (edit.op == PendingUserPresetEdit::Op::Forget) {
        if (cascade::core::removeUserPreset(userPresets_, key, edit.ordinal)) {
            rebuildMuteStates();
            std::string forgot;
            cascade::core::formatUtf8(forgot, tr("Forgot a preset for %s"),
                          found->name.c_str());
            presetNote_ = forgot;
        }
        return;
    }

    // WHAT "WHERE YOU ARE" MEANS: the absolute tuned frequency (device centre
    // plus VFO offset - what the tuner readout shows), the mode button that
    // is lit, and the channel bandwidth. Not the device sample rate: that is
    // a property of the radio, not of the channel.
    cascade::core::UserPreset u;
    u.plugin = key;
    u.frequencyHz = rx().pipeline_.activeSource().centerFrequencyHz() + rx().pipeline_.vfoOffsetHz();
    u.demodMode = cascade::gui::abiDemodForModeIndex(rx().modeIndex_);
    u.bandwidthHz = rx().vfoBandwidthHz_;
    u.label = cascade::core::defaultUserPresetLabel(u.frequencyHz);
    std::string note;
    switch (cascade::core::addUserPreset(userPresets_, u)) {
        case cascade::core::UserPresetAdd::Added:
            rebuildMuteStates();
            cascade::core::formatUtf8(note, tr("Saved %.4f MHz as a preset for %s"),
                          u.frequencyHz / 1.0e6, found->name.c_str());
            break;
        case cascade::core::UserPresetAdd::AlreadySaved:
            cascade::core::formatUtf8(note, tr("%.4f MHz is already a preset for %s"),
                          u.frequencyHz / 1.0e6, found->name.c_str());
            break;
        case cascade::core::UserPresetAdd::PluginFull:
            cascade::core::formatUtf8(note,
                          tr("%s already has %u presets of yours - forget one to save another"),
                          found->name.c_str(),
                          static_cast<unsigned>(cascade::core::kMaxUserPresetsPerPlugin));
            break;
        case cascade::core::UserPresetAdd::ListFull:
            note = tr("No room for another preset");
            break;
        case cascade::core::UserPresetAdd::Invalid:
        default:
            note = tr("Not saved: no usable frequency to save");
            break;
    }
    presetNote_ = note;
}

void Engine::applyPluginPreset(const cascade::core::LoadedPlugin& p,
                                  const CascadePreset& ps, bool pin) {
    const rre::SettingFromScope fromPreset(rre::SettingFrom::PluginPreset);   // its rate and its frequency (radio reports, 3.4 `from`)
    // THE PLUGIN'S OWN RADIO (stage 6): a preset tunes the radio the plugin runs on, and the decoders are rebuilt against that radio.
    const RadioWork pluginsRadio(*this, static_cast<std::size_t>(radioOfPlugin(cascade::core::pluginKey(p))) - 1u);
    // A PRESET ON A STOPPED PLUGIN STARTS IT. Pressing "ADS-B 1090 MHz" is an
    // unambiguous "I want this plugin now", and the alternative is the worst
    // outcome this feature can produce: the radio dutifully retunes to 1090 MHz
    // in the mode the plugin asked for, and then nothing decodes, because the
    // plugin the user just pressed a button on is switched off. Only recorded
    // here — the rebuild at the end of this function is the one that creates
    // the instances, and it has to happen after the receiver has moved anyway.
    //
    // The row keeps its Stop button, so this is undone with one click.
    //
    // AND IT PINS THE PLUGIN TO ALWAYS (0.99.73): a preset press is the deliberate "run this", so the plugin goes on running when its
    // window is closed. The tune that merely OPENING a window does (pin == false) leaves the run state alone - the window wants the
    // plugin while it is open, and that is all it should do.
    if (pin) { recordPluginStopped(cascade::core::pluginKey(p), false); }
    const TunedState beforeThePreset = tunedStateNow();   // for GO BACK (engine_retune_offer.cpp)

    // MODE FIRST, because the mode's default bandwidth would otherwise
    // overwrite the one the preset asked for.
    if (ps.demodMode != CASCADE_DEMOD_UNCHANGED && ps.demodMode <= CASCADE_DEMOD_RAW) {
        // The ABI's numbering is deliberately its own rather than an alias of
        // this table's order: a plugin compiled today must not change meaning
        // because the host reordered its buttons.
        static const int kAbiToIndex[9] = {
            -1,  // UNCHANGED, handled above
            0,   // NFM
            1,   // WFM
            2,   // AM
            3,   // DSB
            4,   // USB
            5,   // CW
            6,   // LSB
            7    // RAW
        };
        const int idx = kAbiToIndex[ps.demodMode];
        if (idx >= 0) {
            commitModeIndex(idx);
            takeModePassband(idx);   // (a preset that names a width sets it below; one that names none keeps the hand's for the mode)
            applyChannelBandwidth();
        }
    }

    // The device rate, before the tune, because changing it re-plans the whole
    // chain. Advisory: a source that refuses simply keeps the rate it had, and
    // the decoder will say so itself rather than the host guessing.
    if (ps.sampleRateHz > 0.0 && rx().device_ != nullptr &&
        rx().pipeline_.activeSource().sampleRateHz() != ps.sampleRateHz) {
        // (CF3: the rate change is a driver call on the radio's lane, bounded in the Stop phase there - radioSetRate; this runs when the radio has answered.)
        // A decoder that NEEDS a rate is left idle or deaf below it, and a radio's nearest listed rate can be below (0.99.122).
        const double needHz = std::max(p.iqDecoder != nullptr ? p.iqDecoder->requiredRateHz : 0.0, cascade::core::minimumWorkingRateHz(p.name));
        (void)radioSetRate(ps.sampleRateHz, /*explicitRequest=*/true, [this](bool ok, const std::string& note) {
            if (ok) {
                // A rate the driver COERCED is said (the refusal stays advisory,
                // as above).
                rx().sourceError_ = note;
                // The combo follows, or it would keep showing the rate the user
                // last picked while the radio ran at another. An Airspy may have
                // answered this request with another decimation (a preset's rate
                // is a deliberate one: AirspySource::setSampleRateHzExplicit), and
                // its list holds DELIVERED rates, so it is built again (lane E16).
                if (cascade::source::AirspySource* a = cascade::gui::asAirspy(rx().device_)) {
                    adoptAirspyRateList(*a);
                    followInputRate();
                } else {
                    showDeviceRate();
                }
                // The rate can land after the pass that tuned: "where the retune left the radio" (lane E18) is read again, so that a
                // rate that moves the tune is part of it and does not drop the "Go back" line a pass later.
                if (retuneOffer_.have) { retuneOffer_.settled = false; }
            }
        }, needHz);
    }

    if (ps.bandwidthHz > 0.0) {
        const double bwHi = kVfoBwMaxChanFrac * rx().pipeline_.channelRateHz();
        const double bwBefore = rx().vfoBandwidthHz_;
        rx().vfoBandwidthHz_ = std::max(kVfoBwMinHz, std::min(ps.bandwidthHz, bwHi));
        applyChannelBandwidth();
        // -1 WHEN THE PRESET ASKED FOR SOMETHING THE LIST DOES NOT CARRY, and
        // that is exactly the APT case: 40 kHz is not a step, and the nearest
        // one is 12.5 kHz. Pointing the combo there made it letter a bandwidth
        // the receiver was not running and, on the next click, apply it.
        rx().bandwidthIndex_ = bandwidthStepIndex(rx().vfoBandwidthHz_);
        if (rx().vfoBandwidthHz_ != bwBefore) { logBandwidthChange("decoder preset"); }
    }

    // FLAT AUDIO (CASCADE_PRESET_FLAT_AUDIO, stub campaign B5 - master's, lost with the rest of applyPluginPreset's 0.99.7x lines): the receiver's
    // de-emphasis goes Off, the state saved and shown by the receiver control.
    if ((ps.flags & CASCADE_PRESET_FLAT_AUDIO) != 0u) {
        rx().deemphIndex_ = 2;
        rx().pipeline_.setDeemphasisUs(kDeemphUs[rx().deemphIndex_]);
    }

    // WHERE the frequency goes differs by decoder kind, and getting it wrong
    // half-works in a way that is hard to diagnose. An I/Q decoder is handed
    // the whole raw device band and tunes inside it, so the BAND must contain
    // its signal - hence the device centre. An audio decoder wants its signal
    // in the tuned channel, so the VFO goes there and the offset is preserved.
    //
    // A DEVICE-CENTRE PRESET ALSO ZEROES THE VFO OFFSET, through the exact
    // setter path the VFO slider uses (so the slider follows). Without this a
    // remembered offset walked the device off the centre the decoder asked
    // for — see core/tune_control.hpp's presetVfoOffsetHz for the measurement
    // this fixes (a -12 kHz offset put the ADS-B preset's counter at
    // 1089.988 MHz, not 1090.000 MHz). isPluginPreset=true on both branches:
    // the frequency this button asked for is the whole reason a mismatch
    // notice needs to say "this preset needs a receiver that covers that
    // band" rather than leaving it as an unexplained tune.
    if ((ps.flags & CASCADE_PRESET_DEVICE_CENTRE) != 0u) {
        const double off = radioIsKiwi() ? 0.0 : cascade::gui::presetVfoOffsetHz(ps.flags, rx().pipeline_.vfoOffsetHz());
        rx().pipeline_.setVfoOffsetHz(off);
        rx().vfoOffsetKhz_ = static_cast<float>(off / 1000.0);
        retuneSourceHz(ps.frequencyHz, /*isPluginPreset=*/true);
    } else {
        tuneAbsoluteHz(ps.frequencyHz, /*isPluginPreset=*/true);
    }

    // AN I/Q FILE THAT THE PRESET DID NOT LAND ON (drive fixes 5, item 9): said, in the note and where the tune notes are shown.
    const bool fileMissed = cascade::gui::fileTuneMissed(
        rx().sourceKind_ == "file",
        (ps.flags & CASCADE_PRESET_DEVICE_CENTRE) != 0u ? rx().pipeline_.activeSource().centerFrequencyHz() : currentAbsoluteHz(), ps.frequencyHz, ps.bandwidthHz);

    // Rebuild the decoders against the receiver they are now pointed at: the
    // rate and centre are passed to create() and cannot be changed on a live
    // instance, so without this the plugin the user just clicked would still
    // be configured for wherever the radio used to be.
    refreshPluginRunner();

    // THE PRESET BUTTON OPENS THE PLUGIN'S WINDOWS, EXPLICITLY - AND IT USED
    // TO OPEN ONLY ONE KIND OF THEM. Pressing it is the one unambiguous "show
    // me this plugin" gesture the product offers, its tooltip has always said
    // so, and since 0.79.1 a window opens by such a gesture and by nothing
    // else. A MapPage was all this opened, so pressing the NOAA APT preset
    // retuned the radio, started the decoder and put nothing on screen: the
    // picture window the whole plugin exists to fill stayed shut, with its row
    // further down a rail the user had no reason to scroll.
    //
    // DECIDED FROM WHAT THE MODULE DECLARES, not from what it has published
    // yet. A decoder that has produced no picture still gets its window, which
    // says it is waiting - the truth, and what was asked to be seen. Each id
    // is the one drawPluginWindows draws by, built from the same display name.
    // (The windows a preset opens are the interface's to open, on its own thread: it is TOLD, by an event - API 0.3 8.14,
    // FOXAPI_EVENT_PRESET_APPLIED, text the module's file name - raised once per application, in this pass's endPass. The
    // engine used to call the window's openPluginWindowsFor from here, which writes the map pages, the plugin windows and the
    // Decoder output window's flag.)
    api_->presetApplied(cascade::core::pluginKey(p), ps.flags);
    noteAutoRetune(beforeThePreset, p.name);

    std::string note;
    if (fileMissed) {
        cascade::core::formatUtf8(note, tr("This is an I/Q file: it cannot be retuned to %.4f MHz for %s. Open a recording made there."), ps.frequencyHz / 1.0e6, p.name.c_str());
        rx().tuneMismatchNote_ = note;
    } else {
        cascade::core::formatUtf8(note, tr("Tuned to %.4f MHz for %s"), ps.frequencyHz / 1.0e6,
                  p.name.c_str());
    }
    presetNote_ = note;
}

void Engine::applyPluginTuneGrants() {
    // Every entry here is a PluginUi::tuneKey() - a module file name. A config
    // written by an older build holds DISPLAY NAMES instead; those match no
    // module, so such a grant reverts to its default of OFF and shows up as a
    // revocable row rather than quietly granting anything.
    for (const std::string& k : pluginTuneAllowed_) { pluginApi_->setTuneGranted(k, true); }
    // TRANSMIT (lane E20B): and with them whether anything of transmit is open, live - a plugin may ask from inside its attach(), before the pass has said.
    pluginApi_->setOutsideChangeRefused(outsideChangeRefusal()[0] != '\0');
}

void Engine::setPluginTuneAllowed(const std::string& pluginKey, bool allowed) {
    // (An empty key never holds a grant - the core's own rule, as PluginUi's was.)
    if (!pluginKey.empty()) { pluginApi_->setTuneGranted(pluginKey, allowed); }
    const auto it =
        std::find(pluginTuneAllowed_.begin(), pluginTuneAllowed_.end(), pluginKey);
    if (allowed && it == pluginTuneAllowed_.end()) {
        pluginTuneAllowed_.push_back(pluginKey);
    } else if (!allowed && it != pluginTuneAllowed_.end()) {
        pluginTuneAllowed_.erase(it);
    }
}

void Engine::applyPluginSettingsGrants() {
    for (const std::string& k : pluginSettingsAllowed_) { pluginApi_->setSettingsGranted(k, true); }
}

void Engine::setPluginSettingsAllowed(const std::string& pluginKey, bool allowed) {
    // The live grant and the durable one in one place, exactly as the tune
    // grant does, so a grant that took effect can never fail to be saved.
    pluginApi_->setSettingsGranted(pluginKey, allowed);
    const auto it =
        std::find(pluginSettingsAllowed_.begin(), pluginSettingsAllowed_.end(), pluginKey);
    if (allowed && it == pluginSettingsAllowed_.end()) {
        pluginSettingsAllowed_.push_back(pluginKey);
    } else if (!allowed && it != pluginSettingsAllowed_.end()) {
        pluginSettingsAllowed_.erase(it);
    }
}

void Engine::fillPublishedState(cascade::core::PublishedState& ps, const std::string& faultMessage,
                                   const cascade::core::RdsSnapshot& rds) {
    // Everything read here is read on the GUI thread, which is the contract
    // activeSource() and its readbacks require. Every figure a reader of the
    // receiver is told - a plugin, a browser, a logging program over CAT -
    // comes from these reads, once, so none of them can be told two
    // different things. Where a figure was read for the plugin API and for
    // the browser before stage 2, the expression is the one both used.
    // docs/engine-stage2.md section 2 maps every field to its source.
    FoxReceiverState& r = ps.rx;
    cascade::core::AppStateExt& e = ps.app;
    cascade::source::IqSource& src = rx().pipeline_.activeSource();
    const cascade::sink::AudioOut& sink = rx().pipeline_.audio();
    const bool running = rx().pipeline_.running();

    // THE DECODERS, from ONE acquisition of the runner's lock (the lock its
    // DSP thread takes per block): how many instances are fed, and which
    // modules. The DEC lamp's predicate is running && active > 0; the DECODERS
    // card's count is the loaded decoder modules the runner feeds
    // (fedDecoderCount / loadedDecoderCount, asked the same way here).
    //
    // THE STATUS COLUMN'S "READY" (API 0.3 8.2, decodersMatched): the same
    // count with the receiver stopped too - instances built and matched to
    // the rate, nothing flowing - which the DECODERS card letters as "N ready".
    // That needs the runner's answer while stopped, so the one acquisition is
    // taken either way; with the receiver stopped there is no DSP thread
    // taking that lock per block to be held up by it. The modules' keys are
    // the cached ones (refreshApiPluginKeys hashes the plugins' paths and
    // names, and rebuilds the keys only when those moved): no key string is
    // built per plugin per pass.
    std::size_t runnerActive = 0;
    std::uint32_t matchedModules = 0;
    std::uint32_t fittedModules = 0;
    // THE SCOPED RADIO'S RUNNER (stage 6): the decoders of the radio this state is the state of. The first radio's keys land in feedingKeysScratch_ as always; another radio's
    // in a scratch of its own, so the lists - which want the keys fed on ANY radio - are built from feedingKeysAll_ (made here, only when there is more than one runner).
    std::vector<std::string>& feedingKeys = scopedSlot() == 0u ? feedingKeysScratch_ : feedingKeysExtraScratch_;
    runner().publishFeedSnapshot(runnerActive, feedingKeys);   // (publish waits on no module: plugin_runner.hpp)
    if (scopedSlot() == 0u && anyExtraRunner()) {
        feedingKeysAll_ = feedingKeysScratch_;
        for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
            if (!radioRunners_[slot]) { continue; }
            std::size_t n = 0;
            std::vector<std::string> more;
            radioRunners_[slot]->publishFeedSnapshot(n, more);
            for (std::string& k : more) {
                if (std::find(feedingKeysAll_.begin(), feedingKeysAll_.end(), k) == feedingKeysAll_.end()) { feedingKeysAll_.push_back(std::move(k)); }
            }
        }
    }
    refreshApiPluginKeys();
    {
        const auto& plugins = pluginHost_.plugins();
        for (std::size_t i = 0; i < plugins.size(); ++i) {
            const cascade::core::LoadedPlugin& p = plugins[i];
            if (!p.loaded) { continue; }
            if (p.decoder == nullptr && p.iqDecoder == nullptr && p.imageDecoder == nullptr) { continue; }
            ++fittedModules;
            const std::string& key = apiPluginKeys_[i];
            if (key.empty()) { continue; }
            if (std::find(feedingKeys.begin(), feedingKeys.end(), key) != feedingKeys.end()) { ++matchedModules; }
        }
    }
    // RUNNING is fed with the receiver running; stopped, nothing is fed.
    const std::uint32_t fedModules = running ? matchedModules : 0u;

    // THE RECEIVER RAIL'S READOUTS (API 0.3 8.4), each read ONCE: the flag word,
    // the members below and /api/status's extension (AppStateExt) all take
    // these. (test.autoNotch and test.pilot stand in for the DSP thread's
    // readout in a hermetic engine, which hears no tone and has no pilot.)
    const bool autoNotchEngaged = testAutoNotchOn_ ? testAutoNotchEngaged_ : rx().pipeline_.autoNotchEngaged();
    const double autoNotchHz = testAutoNotchOn_ ? testAutoNotchHz_ : rx().pipeline_.autoNotchFrequencyHz();
    const bool pilotLocked = testPilotOn_ ? testPilotLocked_ : rx().pipeline_.pilotLocked();

    // THE FLAGS: each condition, from its own source, into its own bit
    // (core::receiverFlags; test_snapshot_app walks them one at a time).
    cascade::core::RxFlagSources fs;
    fs.running = running;
    fs.deviceOpen = rx().device_ != nullptr;
    fs.faulted = rx().pipeline_.faulted() || (scopedSlot() == 0u && !testFault_.empty());
    fs.muted = rx().userMuted_;
    fs.stereoEnabled = rx().stereoEnabled_;
    fs.stereoActive = rx().pipeline_.stereoActive();
    fs.nr = rx().nrEnabled_;
    fs.notch = rx().notchEnabled_;
    fs.autoNotch = rx().autoNotch_;
    fs.deviceAgc = rx().deviceAgc_;
    fs.agcSupported = rx().deviceAgcSupported_;
    fs.recordingIq = rx().iqRecorder_.recording();
    fs.recordingAudio = rx().audioRecorder_.recording();
    fs.scannerActive = scanner_.active() && scannerSlot_ == scopedSlot();
    // The DEC lamp's own predicate (drawToolbar's MASTER cluster).
    fs.decoderActive = running && runnerActive > 0;
    // THE KEY, as the engine API's rules decided it this pass (stage 4).
    const ApiHost::TxFacts key = api_->txFacts();
    fs.txAvailable = transmitter_.haveSink();
    fs.txKeyed = transmitter_.transmitting();
    fs.txLatched = key.latched;
    // The local operator's consent to a remote key: TX_REMOTE_ARM from a
    // LOCAL session (the Transmit page's "Allow remote transmit"); what
    // /api/status calls transmitAvailable, with a transmitter open.
    fs.txRemoteArmed = key.remoteArmed && transmitter_.haveSink();
    fs.sinkOpen = sink.running();
    // API 0.3: the bias tee's key (the radio's readback), and the patch.
    fs.biasTeePresent = rx().device_ != nullptr && biasTeePanel_.present;
    // THE KEY'S LAMP, whatever it is drawn over (8.3): the stand-in's state
    // while the test stand-in is in front of the key (it is only ever active
    // where no real radio with a bias tee is reachable), else the radio's own
    // readback. The window draws the lamp from this flag and knows no stand-in.
    // The box shows what the radio will do, not what it did at the last tick: an RTL-SDR whose re-open withheld the tee (or took a tick in its gap) answers
    // from its readback, so the stored "shown" follows it (it was refreshed only at an open and at a tick).
    if (fs.biasTeePresent && !biasStandInActive()) { cascade::gui::biasTeeFollowRadio(biasTeePanel_, rx().device_); }
    fs.biasTeeOn = biasStandInActive() ? biasStandInOn_ : (fs.biasTeePresent && biasTeePanel_.shown);
    fs.patchRunning = patchRunning_;
    // A radio is being opened (8.3): the converter rows are greyed meanwhile.
    fs.deviceOpening = rx().deviceOpenPending_;
    // The auto-notch has found a tone, and the stereo decoder has locked the pilot (8.4).
    fs.autoNotchEngaged = autoNotchEngaged;
    fs.pilotLocked = pilotLocked;
    // The radio's own centre, for the CONVERTERS list to read live (8.3): one
    // atomic store a pass. (Defined beside the converter's other readbacks.)
    if (scopedSlot() == 0u) { converterRadioCentre_.store(converterRadioCentreHz(), std::memory_order_relaxed); }
    // Handed over by the front end (OPEN 4), not asked of it while publishing.
    const FrontEndFacts facts = frontEndFacts();
    // ...except whether the web server listens: the server is the engine's own since 5b, so the bit is its host's answer, not a fact the
    // window hands over.
    fs.webListening = servers_.webListening();
    fs.positionSet = rxSet_;

    r.centreHz = src.centerFrequencyHz();
    r.vfoOffsetHz = rx().pipeline_.vfoOffsetHz();
    r.tunedHz = r.centreHz + r.vfoOffsetHz;
    r.sampleRateHz = src.sampleRateHz();
    r.channelRateHz = rx().pipeline_.channelRateHz();
    r.bandwidthHz = rx().vfoBandwidthHz_;
    // FIGURES KEPT AS float (the controls' own type) ARE PUBLISHED AS THE
    // DECIMAL THEY WERE SET TO (engine stage 4): a volume set to 0.4 reads
    // back 0.4, not 0.4000000059604645 - an interface comparing what it sent
    // with what landed (the API's rule 2, the web page's slider) sees the
    // same number.
    r.squelchDb = floatAsDecimal(rx().squelchDb_);
    r.volume = floatAsDecimal(rx().volume_);
    r.signalDb = static_cast<double>(rx().pipeline_.signalPowerDb());
    // The host's own S-meter mapping (drawRadioSection): [-120, 0] dB.
    r.sMeter = std::clamp((r.signalDb + 120.0) / 120.0, 0.0, 1.0);
    // Not filled in stage 2: the VOLUME meter reads an audio tap the deck
    // drains itself (docs/engine-stage2.md, OPEN). -200 is "no level".
    r.audioLevelDb = -200.0;
    // The level-1 rule the plugin API has always used (the DSP's gate, with
    // its hysteresis, is not published by the pipeline).
    fs.squelchOpen = r.signalDb > r.squelchDb;
    r.flags = cascade::core::receiverFlags(fs);
    r.dbMin = floatAsDecimal(rx().dbMin_);
    r.dbMax = floatAsDecimal(rx().dbMax_);
    r.nrStrength = floatAsDecimal(rx().nrStrength_);
    {
        // THE AUDIO AGC AND THE NOISE BLANKER (lane C), per radio: the selected radio's own settings and its own pipeline's measurements.
        const Receiver& rxa = rx();
        r.agcMode = static_cast<std::uint32_t>(rxa.agcMode_);
        r.agcFixedGainDb = floatAsDecimal(agcFixedGainShown(rxa));
        r.agcGainDb = static_cast<double>(rxa.pipeline_.agcGainDb());
        r.nbEnabled = rxa.nbEnabled_ ? 1u : 0u;
        r.nbThresholdDb = floatAsDecimal(rxa.nbThresholdDb_);
        r.nbBlankedPct = static_cast<double>(rxa.pipeline_.noiseBlankerBlankedPercent());
        r.nbStandingDown = rxa.pipeline_.noiseBlankerStandingDown() ? 1u : 0u;
        // THE TONE SQUELCH (engine wiring lane 1): the five settings move modeSeq, the detected tone or code and the two gates are measurements.
        r.toneKind = static_cast<std::uint32_t>(rxa.toneKind_);
        r.toneHz = rxa.toneHz_;
        r.toneCode = static_cast<std::uint32_t>(rxa.toneCode_);
        r.tonePolarity = static_cast<std::uint32_t>(rxa.tonePol_);
        r.toneRemove = rxa.toneRemove_ ? 1u : 0u;
        r.toneDetectedHz = rxa.pipeline_.toneDetectedHz();
        r.toneDetectedCode = static_cast<std::uint32_t>(rxa.pipeline_.toneDetectedCode());
        r.toneDetectedPolarity = static_cast<std::uint32_t>(rxa.pipeline_.toneDetectedPolarity());
        r.toneGate = rxa.pipeline_.toneGateOpen() ? 1u : 0u;
        r.audioGate = rxa.pipeline_.audioGateOpen() ? 1u : 0u;
        // THE S-METER IN dBm AND S UNITS (engine wiring lane 1): meterUnits is the display choice (a setting); the rest are measurements. signalDb and sMeter above stay on dBFS.
        r.meterUnits = static_cast<std::uint32_t>(rxa.meterUnits_);
        double dbm = 0.0, sUnits = 0.0;
        bool calibrated = false;
        smeterReading(rxa, r.signalDb, std::max(0.0, currentAbsoluteHz()), dbm, sUnits, calibrated);
        r.signalDbm = dbm;
        r.sUnits = sUnits;
        r.calibrated = calibrated ? 1u : 0u;
        r.nrMethod = static_cast<std::uint32_t>(rxa.nrMethod_);
        r.cwPitchHz = rxa.cwPitchHz_;
        for (std::size_t i = 0; i < rxa.eqDb_.size(); ++i) { r.eqDb[i] = rxa.eqDb_[i]; }
        r.audioHighPassHz = static_cast<std::uint32_t>(rxa.audioHpHz_);
        r.audioLowPassHz = static_cast<std::uint32_t>(rxa.audioLpHz_);
        r.filterShape = static_cast<std::uint32_t>(rxa.filterShape_);
        r.filterShapeActive = rxa.pipeline_.channelShapeActive() ? 1u : 0u;
        r.ctun = rxa.ctun_ ? 1u : 0u;
        r.recordIqFormat = static_cast<std::uint32_t>(rxa.recordIqFormat_);
        r.recordAudioFormat = static_cast<std::uint32_t>(rxa.recordAudioFormat_);
        r.vfoActive = static_cast<std::uint32_t>(rxa.vfoActive_);
        r.vfoOtherHz = rxa.vfoOther_.set ? rxa.vfoOther_.hz : 0.0;
        r.vfoOtherBandwidthHz = rxa.vfoOther_.set ? rxa.vfoOther_.bwHz : 0.0;
        r.vfoOtherMode = rxa.vfoOther_.set ? static_cast<std::uint32_t>(rxa.vfoOther_.mode + 1) : 0u;
        r.stereoPlaceMode = static_cast<std::uint32_t>(rxa.stereoPlaceMode_);
        r.stereoPlaceValue = rxa.stereoPlaceValue_;
        r.cwPeakOn = rxa.cwPeakOn_ ? 1u : 0u;
        r.cwPeakWidthHz = rxa.cwPeakWidthHz_;
        r.cwPeakBoostDb = rxa.cwPeakBoostDb_;
        r.afcOn = rxa.afcOn_ ? 1u : 0u;
        r.afcPullInHz = rxa.afcPullInHz_;
        r.afcCorrectionHz = rxa.pipeline_.afcCorrectionHz();
        r.afcLocked = rxa.pipeline_.afcLocked() ? 1u : 0u;
        r.iqCorrectMask = static_cast<std::uint32_t>(rxa.iqCorrect_);
        r.iqImageRejectionDb = rxa.pipeline_.iqImageRejectionDb();
        r.spectrumFftSize = static_cast<std::uint32_t>(rxa.spectrumFft_);
        r.spectrumWindow = static_cast<std::uint32_t>(rxa.spectrumWindow_);
        r.spectrumFrameRateHz = rxa.spectrumFps_;
        if (const cascade::source::IqFileSource* fs = dynamic_cast<const cascade::source::IqFileSource*>(&const_cast<cascade::core::Pipeline&>(rxa.pipeline_).rawSource() /* (read only: the file source's readers are atomics) */); fs != nullptr && fs->totalFrames() > 0) {
            const double rate = fs->sampleRateHz();
            r.fileSource = 1u;
            r.filePositionSec = static_cast<double>(fs->positionFrames()) / rate;
            r.fileDurationSec = static_cast<double>(fs->totalFrames()) / rate;
            if (fs->loopOn()) {
                r.fileLoopStartSec = static_cast<double>(fs->loopStartFrame()) / rate;
                r.fileLoopEndSec = static_cast<double>(fs->loopEndFrame()) / rate;
            }
            r.fileStartUnixMs = static_cast<double>(fs->startUnixMs());
            r.fileStartSource = static_cast<std::uint32_t>(fs->startSource());
        }
        r.noiseSquelchOn = rxa.noiseSquelchOn_ ? 1u : 0u;
        r.noiseSquelchThresholdDb = rxa.noiseSquelchThresholdDb_;
        r.noiseSquelchTailMs = rxa.noiseSquelchTailMs_;
        r.noiseSquelchLevelDb = rxa.pipeline_.noiseSquelchLevelDb();
        r.noiseSquelchOpen = rxa.pipeline_.noiseSquelchOpen() ? 1u : 0u;
        r.nrMethodActive = static_cast<std::uint32_t>(rxa.pipeline_.noiseReductionMethodActive());
        for (std::size_t i = 0; i < rxa.manualNotch_.size(); ++i) {
            if (rxa.manualNotch_[i].on) { r.notchBankMask |= 1u << i; }
            r.notchBankHz[i] = rxa.manualNotch_[i].hz;
            r.notchBankWidthHz[i] = rxa.manualNotch_[i].widthHz;
        }
    }
    r.notchHz = floatAsDecimal(rx().notchFreqHz_);
    r.notchQ = floatAsDecimal(rx().notchQ_);
    r.pilotLevel = static_cast<double>(rx().pipeline_.pilotLevel());
    // Where the auto-notch sits: 0 when it is not engaged (the pipeline keeps the
    // frequency of the last tone it held).
    r.autoNotchHz = autoNotchEngaged ? autoNotchHz : 0.0;
    r.demodMode = cascade::gui::abiDemodForModeIndex(rx().modeIndex_);
    r.deemphasis = static_cast<std::uint32_t>(rx().deemphIndex_);
    r.gainCount = rx().device_ != nullptr ? static_cast<std::uint32_t>(rx().deviceGainRanges_.size()) : 0u;
    r.decodersRunning = fedModules;
    r.decodersFitted = fittedModules;
    r.txMode = static_cast<std::uint32_t>(transmitter_.mode());
    r.audioUnderruns = sink.underruns();
    // WHERE IT WOULD TRANSMIT (0.3): with SPLIT off that is the receiver's
    // dial, radio open or not - the pass follows it there (pumpPublish) - so
    // a page with no radio open still letters a frequency that is true.
    // ...and while the radio is keyed it is where the radio IS: the frequency is held (core/transmitter.hpp), so what the dial or the split say it would
    // do is not what it is doing - a panel that lettered the dial's frequency beside a carrier on another would be a lie about the one thing a transmitter
    // must not lie about. (docs/api-0.3-additions.md 8.1; docs/engine-stage4.md 6.31.)
    r.txFrequencyHz = transmitter_.frequencyHeld() && transmitter_.haveSink()
                          ? transmitter_.frequencyHz()
                          : cascade::gui::txFrequencyHz(transmitSplit_, transmitSplitHz_, std::max(0.0, txDial_.held ? txDial_.goodHz : transmitDialHz()));
    // THE SETTING, which is the board's readback once one is open
    // (TX_SET_POWER reads it back) - never the 0 dB (full power) a closed
    // transmitter's sink-less powerDb() answers.
    r.txPowerDb = transmitter_.sink() != nullptr ? transmitter_.powerDb() : transmitPowerDb_;
    // THE TRANSMITTER AS ITS PAGE DRAWS IT (API 0.3, docs/api-0.3-additions.md 8.1).
    {
        const cascade::source::IqSink* txSink = transmitter_.sink();
        r.txFlags = 0;
        if (transmitSplit_) { r.txFlags |= FOXAPI_TX_SPLIT; }
        if (transmitMonitor_) { r.txFlags |= FOXAPI_TX_MONITOR; }
        if (txSink != nullptr && txSink->faulted()) { r.txFlags |= FOXAPI_TX_FAULTED; }
        if (micOpen_.inFlight()) { r.txFlags |= FOXAPI_TX_INPUT_OPENING; }
        double quiet = -89.75, loud = 0.0;
        if (txSink != nullptr && txSink->gainRangeDb(quiet, loud)) { r.txFlags |= FOXAPI_TX_POWER_RANGE; }
        r.txPowerMinDb = quiet;
        r.txPowerMaxDb = loud;
        r.txInput = static_cast<std::uint32_t>(transmitInputIndex_);
        r.txSplitHz = transmitSplitHz_;
        r.txToneHz = transmitToneHz_;
        r.txInputPeak = static_cast<double>(transmitter_.takeInputPeak());
        cascade::core::formatUtf8(r.txDeviceName, sizeof(r.txDeviceName), "%s",
                                  txSink != nullptr && txSink->name() != nullptr ? txSink->name() : "");
        // Copied into the field under the Transmitter's lock: lastError()
        // would build a std::string every pass.
        transmitter_.lastErrorInto(r.txError, sizeof(r.txError));
    }
    r.txHoldRemainingMs = key.holdRemainingMs;
    r.txLatchRemainingMs = key.latchRemainingMs;
    e.txKeyOwner = key.owner;
    cascade::core::formatUtf8(r.deviceName, sizeof(r.deviceName), "%s",
                              src.name() != nullptr ? src.name() : "");
    // The sink's name try-locks and answers nothing while an open holds the
    // lock: that is not a change of sink, so the last good name is kept and
    // no counter moves (keepLastGoodName's rule, without openedDeviceName()'s
    // std::string copy every pass).
    sink.refreshOpenedDeviceName(sinkNameLastGood_);
    cascade::core::formatUtf8(r.sinkName, sizeof(r.sinkName), "%s", sinkNameLastGood_.c_str());
    cascade::core::formatUtf8(r.faultMessage, sizeof(r.faultMessage), "%s",
                              testFault_.empty() ? faultMessage.c_str() : testFault_.c_str());
    // Why the key last opened ON ITS OWN - the rules' sentence ("" when the
    // operator opened it).
    cascade::core::formatUtf8(r.txUnkeyReason, sizeof(r.txUnkeyReason), "%s", key.unkeyReason);

    // --- the host API level 1's tables (plugin get_gain / get_sample_rates) ---
    if (rx().device_ != nullptr) {
        const std::size_t n =
            std::min<std::size_t>(rx().deviceGainRanges_.size(), cascade::core::kMaxPublishedGains);
        for (std::size_t i = 0; i < n; ++i) {
            const cascade::source::GainInfo& g = rx().deviceGainRanges_[i];
            cascade::core::PublishedGain& pg = e.gains[i];
            cascade::core::formatUtf8(pg.name, sizeof(pg.name), "%s", g.name.c_str());
            pg.unit = g.unit == cascade::source::GainUnit::Decibels ? CASCADE_GAIN_UNIT_DB
                                                                    : CASCADE_GAIN_UNIT_STEPS;
            pg.minDb = g.minDb;
            pg.maxDb = g.maxDb;
            pg.stepDb = g.stepDb;
            // THE READBACK MIRROR, as the sliders and the browser show it.
            pg.currentDb = i < rx().deviceGainsDb_.size() ? static_cast<double>(rx().deviceGainsDb_[i]) : 0.0;
        }
        e.abiGainCount = static_cast<std::uint32_t>(n);
        // The rates the Rate combo offers, from the same list it is built on.
        const std::size_t rn =
            std::min<std::size_t>(rx().deviceRatesHz_.size(), cascade::core::kMaxPublishedRates);
        for (std::size_t i = 0; i < rn; ++i) { e.rates[i] = rx().deviceRatesHz_[i]; }
        e.rateCount = static_cast<std::uint32_t>(rn);
    }
    e.outputRateHz = cascade::core::Pipeline::kAudioRateHz;
    e.outputFrames = rx().pipeline_.audioSamplesProduced();

    // --- what /api/status carries that API 0.2 has no field for --------------
    e.rxPositionSet = rxSet_;
    e.rxLatDeg = rxLat_;
    e.rxLonDeg = rxLon_;
    // THE RADAR SCOPE'S POSITION (API 0.3 8.11): the same three values, in the state; the
    // coordinates are 0 with no position (they are valid with FOXAPI_RX_POSITION_SET).
    r.rxLatDeg = rxSet_ ? rxLat_ : 0.0;
    r.rxLonDeg = rxSet_ ? rxLon_ : 0.0;
    e.autoNotchEngaged = autoNotchEngaged;
    e.autoNotchFreqHz = autoNotchHz;
    e.pilotLocked = pilotLocked;
    // THE RDS DECODER (API 0.3 8.4): the snapshot the pass was handed - one read,
    // taken once for both halves of the publish - into the state's fixed fields.
    // The five that change a few times a minute move rdsSeq; the two counters
    // are measurements.
    r.rdsFlags = (rds.synced ? FOXAPI_RDS_SYNCED : 0u) | (rds.state.piValid ? FOXAPI_RDS_PI_VALID : 0u) |
                 (rds.state.psValid ? FOXAPI_RDS_PS_VALID : 0u) | (rds.state.tp ? FOXAPI_RDS_TP : 0u) |
                 (rds.state.ta ? FOXAPI_RDS_TA : 0u) | (!rds.state.radioText.empty() ? FOXAPI_RDS_RT_VALID : 0u);
    r.rdsPi = rds.state.pi;
    r.rdsPty = rds.state.pty;
    copyFixed(r.rdsPs, sizeof(r.rdsPs), rds.state.ps);
    copyFixed(r.rdsRadioText, sizeof(r.rdsRadioText), rds.state.radioText);
    r.rdsGroups = rds.state.groupsDecoded;
    r.rdsErrors = rds.state.blockErrors;
    e.rdsSynced = rds.synced;
    e.rdsPiValid = rds.state.piValid;
    e.rdsPi = rds.state.pi;
    e.rdsPsValid = rds.state.psValid;
    e.rdsPty = rds.state.pty;
    e.rdsTp = rds.state.tp;
    e.rdsTa = rds.state.ta;
    e.rdsGroups = rds.state.groupsDecoded;
    e.rdsErrors = rds.state.blockErrors;
    e.sourceBusy = soapyScanPending_ || rx().deviceOpenPending_;
    // THE STATUS COLUMN AS A PAGE DRAWS IT (API 0.3, docs/api-0.3-additions.md
    // 8.2): the AUDIO / SINK / DECODER OUTPUT / DECODERS cards' figures, from
    // the same calls the column made from its frame until stage 4 - each read
    // ONCE, here, for both the /api/status extension and the state a session
    // reads. Nothing below allocates, and the runner's lock is taken once.
    {
        const double rateHz = cascade::core::Pipeline::kAudioRateHz;
        const std::uint64_t ringFrames = sink.ringFrames();
        const std::uint64_t ringCapacityFrames = sink.ringCapacityFrames();
        e.audioPrimingCallbacks = sink.primingCallbacks();
        e.audioRingMs = 1000.0 * static_cast<double>(ringFrames) / rateHz;
        e.audioRingCapacityMs = 1000.0 * static_cast<double>(ringCapacityFrames) / rateHz;
        e.audioLeadMs = cascade::sink::audioLeadMs(sink.leadFrames());
        r.audioRateHz = rateHz;
        r.audioRingFrames = ringFrames;
        r.audioRingCapacityFrames = ringCapacityFrames;
    }
    // The plugin audio path's gap counters and who holds the speakers: ONE
    // acquisition of the runner's lock (it was two, audioGaps() and
    // audioGapFrames(); the name is the third read, and the status text's own
    // publish still asks for it separately).
    const bool pluginPlaying = runner().publishAudioPathSnapshot(
        e.audioPluginGaps, e.audioPluginGapFrames, r.audioPlayingPlugin, sizeof(r.audioPlayingPlugin));
    r.audioPluginGaps = e.audioPluginGaps;
    r.audioPluginGapFrames = e.audioPluginGapFrames;
    {
        // The SINK card's four states, as the column asked them: a worker
        // inside the device's open first (nothing else about the sink may be
        // asked then: STREAM_ALIVE is clear while OPENING), then whether any
        // open ever succeeded, then the watchdog's view of the stream.
        const bool opening = rx().audioOpen_.inFlight();
        r.audioFlags = 0;
        if (opening) { r.audioFlags |= FOXAPI_AUDIO_OPENING; }
        if (sink.everOpened()) { r.audioFlags |= FOXAPI_AUDIO_EVER_OPENED; }
        if (!opening && sink.streamAlive()) { r.audioFlags |= FOXAPI_AUDIO_STREAM_ALIVE; }
        if (pluginPlaying) { r.audioFlags |= FOXAPI_AUDIO_PLUGIN_PLAYING; }
        // The pipeline's own answer, not the runner's: it counts the patch page's audio too, and it is what lifts a plugin's mute.
        if (rx().pipeline_.programmeAudio()) { r.audioFlags |= FOXAPI_AUDIO_PROGRAMME; }
        r.decodersMatched = matchedModules;
        r.decoderLinesTotal = decoderLinesTotal_;
        cascade::gui::joinMuteNamesInto(r.audioMutedBy, sizeof(r.audioMutedBy), mutedBy_);
    }
    e.iqBytes = rx().iqRecorder_.bytesWritten();
    e.audioBytes = rx().audioRecorder_.bytesWritten();
    // THE SCANNER BELONGS TO THE RADIO IT WAS STARTED ON (one scanner, bound to it): another radio's state shows it idle.
    switch (scopedSlot() == scannerSlot_ ? scanner_.state() : cascade::core::Scanner::State::Idle) {
        case cascade::core::Scanner::State::Idle: e.scannerState = cascade::core::kScannerIdle; break;
        case cascade::core::Scanner::State::Scanning: e.scannerState = cascade::core::kScannerScanning; break;
        case cascade::core::Scanner::State::Paused: e.scannerState = cascade::core::kScannerPaused; break;
        case cascade::core::Scanner::State::Holding: e.scannerState = cascade::core::kScannerHolding; break;
    }
    e.scanStartHz = scanStartMhz_ * 1.0e6;
    e.scanStopHz = scanStopMhz_ * 1.0e6;
    e.scanStepHz = scanStepKhz_ * 1.0e3;
    // THE SCANNER AS ITS SECTION DRAWS IT (API 0.3, docs/api-0.3-additions.md 8.6): the state
    // word, where it is, the range a Start would scan (as stored, in Hz) and the four timings
    // (whole milliseconds). The settings move scanSeq; the state word and the frequency move
    // seq alone. Plain numbers: nothing allocates.
    static_assert(cascade::core::kScannerIdle == FOXAPI_SCANNER_IDLE &&
                      cascade::core::kScannerScanning == FOXAPI_SCANNER_SCANNING &&
                      cascade::core::kScannerPaused == FOXAPI_SCANNER_PAUSED &&
                      cascade::core::kScannerHolding == FOXAPI_SCANNER_HOLDING,
                  "the state words are the scanner's, as /api/status names them");
    r.scannerState = e.scannerState;
    r.scanCurrentHz = scopedSlot() == scannerSlot_ ? scanner_.currentHz() : 0.0;
    r.scanStartHz = e.scanStartHz;
    r.scanStopHz = e.scanStopHz;
    r.scanStepHz = e.scanStepHz;
    r.scanDwellMs = wholeMilliseconds(scanDwellMs_);
    r.scanHoldMs = wholeMilliseconds(scanHoldMs_);
    r.scanResumeMs = wholeMilliseconds(scanResumeMs_);
    r.scanListenMs = wholeMilliseconds(scanListenMs_);
    // THE SOURCE SECTION AS IT IS DRAWN (API 0.3 8.10): one word of conditions, each from its own member. Plain
    // reads of what the pass holds, and the scan gate's question; nothing allocates.
    r.sourceFlags = 0;
    if (soapyScanPending_) { r.sourceFlags |= FOXAPI_SRC_SCAN_PENDING; }
    if (soapyScanned_) { r.sourceFlags |= FOXAPI_SRC_SCANNED; }
    if (soapyScanPartial_) { r.sourceFlags |= FOXAPI_SRC_SCAN_PARTIAL; }
    if (soapyScanGated()) { r.sourceFlags |= FOXAPI_SRC_SCAN_GATED; }
    if (lookForNetworkUsrps_) { r.sourceFlags |= FOXAPI_SRC_NETWORK_USRPS; }
    if (cascade::gui::networkUsrpHint(soapyAbsentDrivers_) != nullptr) { r.sourceFlags |= FOXAPI_SRC_UHD_LEFT_OUT; }
    if (sdrPlayRowsFound_) { r.sourceFlags |= FOXAPI_SRC_SDRPLAY_ROWS; }
    if (soundCardListed_) { r.sourceFlags |= FOXAPI_SRC_CARD_LISTED; }
    if (soundCardScanPending_) { r.sourceFlags |= FOXAPI_SRC_CARD_SCANNING; }
    if (soundCardOpenPending_) { r.sourceFlags |= FOXAPI_SRC_CARD_OPENING; }
    e.catalogueBusy = catalogPending_ || installPending_;
    const EngineHost::BasemapFacts& basemap = facts.basemap;
    e.basemapActive = basemap.active;
    e.basemapMinZoom = basemap.minZoom;
    e.basemapMaxZoom = basemap.maxZoom;
    e.basemapTileSize = basemap.tileSize;

    // THE AIRSPY PANEL'S STATE (engine/stage3b-pre Airspy round): the ONE
    // place asAirspyDevice()'s raw pointer is still read every frame - here,
    // where the read stays on the Engine's own thread and never crosses to a
    // control. drawAirspyControls reads e.airspy* instead now.
    if (cascade::source::AirspySource* a = asAirspyDevice()) {
        e.airspyOpen = true;
        e.airspyDecimation = a->decimation();
        e.airspyHardwareSampleRateHz = a->hardwareSampleRateHz();
        e.airspyGainMode = static_cast<std::uint32_t>(a->gainMode());
        e.airspyLnaAgc = a->lnaAgc();
        e.airspyMixerAgc = a->mixerAgc();
        const std::vector<unsigned> choices = a->decimationChoices();
        e.airspyDecimationChoiceCount = static_cast<std::uint32_t>(
            std::min(choices.size(), cascade::core::AppStateExt::kMaxAirspyDecimationChoices));
        for (std::uint32_t i = 0; i < e.airspyDecimationChoiceCount; ++i) {
            e.airspyDecimationChoices[i] = choices[i];
        }
    }
}

void Engine::applyPluginApi() {
    cascade::core::PluginApiCore& api = *pluginApi_;

    // --- 1. What plugins asked of the receiver -------------------------------
    //
    // Applied in the order they were asked, each as the SAME command the
    // desktop control of that kind sends (net::pluginControlToCommand), through
    // applyCommand - so a plugin can do nothing to the receiver that the user
    // could not do themselves, and gets every clamp and readback the user
    // would. The permission is checked AGAIN here: a grant revoked, or a
    // plugin stopped, between the request and this frame must stop the
    // request from acting (controlStillAllowed).
    std::vector<cascade::core::PluginControl> controls;
    api.takeControls(controls);
    for (const cascade::core::PluginControl& c : controls) {
        if (!api.controlStillAllowed(c)) { continue; }
        FoxCommand command{};
        // AIMED AT THE PLUGIN'S OWN RADIO (stage 6): a command a plugin queues moves the radio it runs on, never the focus of a session and never another radio.
        if (cascade::net::pluginControlToCommand(c, command)) {
            command.target = api.clientRadio(c.client);
            // TRANSMIT (lane E20B, core/tx_program_guard.hpp): a plugin is an outside program. Asked again here, live: a change queued while transmit was closed
            // and reaching this pass after it opened is dropped.
            if (!cascade::core::txOutsideAllows(command) && outsideChangeRefusal()[0] != '\0') { continue; }
            const FoxCommandResult applied = applyCommand(command);
            if ((applied.status == FOXAPI_OK || applied.status == FOXAPI_NO_CHANGE) && isTuningCommandOfLock(command)) {
                noteOutsideCommand(command, command.target, "plugin:" + api.clientName(c.client));
            }
        }
    }
    // The legacy request_tune's queued retunes (pump move step P3): each retunes the SOURCE's centre, as the call always did,
    // here on the pass - after the grant is checked again, and only while a device is open (the call's own answer said so then;
    // it may have closed since).
    {
        std::vector<cascade::core::PluginApiCore::CentreRetune> retunes;
        api.takeCentreRetunes(retunes);
        for (const cascade::core::PluginApiCore::CentreRetune& r : retunes) {
            if (!api.centreRetuneStillAllowed(r)) { continue; }
            const std::uint32_t radio = api.clientRadio(r.client);
            if (!receiverLive(radio)) { continue; }
            RadioWork asked(*this, static_cast<std::size_t>(radio) - 1u);
            if (!(rx().pipeline_.activeSource().sampleRateHz() > 0.0)) { continue; }
            if (outsideChangeRefusal()[0] != '\0') { continue; }   // TRANSMIT (lane E20B): as above
            retuneSourceHz(r.hz);
            if (!rx().tuneLocked_) { noteOutsideTune(radio, r.hz + rx().pipeline_.vfoOffsetHz(), "plugin:" + api.clientName(r.client)); }
        }
    }

    // --- 2. What plugins said ---------------------------------------------------
    //
    // Into the decoder output, which is where a user already looks when a
    // plugin is quiet, one line per line of text. WARN and ERROR also become
    // the notice on the plugin's plate in Fitted modules. NOT into the
    // diagnostic log: that file can travel with a problem report, and a
    // plugin's words are shown to the user, not collected (plugin_abi.h, log).
    std::vector<cascade::core::PluginLogLine> lines;
    api.takeLog(lines);
    for (const cascade::core::PluginLogLine& l : lines) {
        std::size_t from = 0;
        while (from <= l.text.size()) {
            std::size_t to = l.text.find('\n', from);
            if (to == std::string::npos) { to = l.text.size(); }
            std::string part = l.text.substr(from, to - from);
            if (!part.empty() && part.back() == '\r') { part.pop_back(); }
            if (!part.empty()) {
                cascade::core::DecodedLine d;
                d.plugin = l.name;
                d.text = std::move(part);
                // COUNTED, one for each line actually pushed (an empty part is none): the engine API's
                // DECODER_LINES ring takes "the lines the count says are new", and an interface reads them
                // only when decoderLinesTotal moves (API 0.3 8.7, D3). An uncounted line was invisible to
                // both, and skewed the ring's slice and numbering once it sat among counted ones.
                // (A line past what a list item holds counts once for each row the ring serves it as.)
                appendDecoderLine(std::move(d));
            }
            from = to + 1;
        }
        if (l.level >= CASCADE_LOG_WARN) {
            // The notice is part of the lists' fingerprint (API 0.3 8.8, hashed by level and text), so a plugin
            // that says the same warning every pass must change nothing: an equal replace is not written.
            const auto it = pluginNotices_.find(l.key);
            if (it == pluginNotices_.end() || it->second.level != l.level || it->second.text != l.text) {
                pluginNotices_[l.key] = PluginNotice{l.level, l.text};
            }
        }
    }

    // --- 3. What plugins stored ------------------------------------------------
    //
    // Copied into the durable map only when the store actually changed, so an
    // idle frame costs one lock and one compare. currentConfig() saves the
    // durable map through the ordinary debounced, off-thread config write.
    const std::uint64_t gen = api.settingsGeneration();
    if (gen != pluginSettingsGen_) {
        pluginSettingsGen_ = gen;
        pluginSettings_ = api.settingsSnapshot();
    }

    // --- 4. What plugins marked ------------------------------------------------
    const std::uint64_t ms = api.markersSeq();
    if (ms != pluginMarkersSeq_) {
        pluginMarkersSeq_ = ms;
        api.markers(pluginMarkers_);
    }
    // --- 5. What plugins predicted (schedule hints) ------------------------------------
    const std::uint64_t hs = api.scheduleHintsSeq();
    if (hs != pluginHintsSeq_) {
        pluginHintsSeq_ = hs;
        api.scheduleHints(pluginHints_);
        ++scheduleVersion_;   // the facts carry them
    }

    // (What plugins may READ is the one receiver snapshot, published by
    // publishReceiverState later in this frame - after the scanner and before
    // anything is drawn - so a control applied above is already in the
    // snapshot a plugin reads this frame, exactly as when this function
    // published a snapshot of its own.)
}

std::size_t Engine::loadedDecoderCount() const {
    // THE RUNNER'S OWN TEST, and deliberately not a capability-bit test of its
    // own: PluginRunner::rebuild creates an instance when a module supplies a
    // decoder, an iqDecoder or an imageDecoder TABLE, and the host only fills
    // those pointers when the module declared the matching capability AND
    // supplied the table behind it (a declared capability with no table is a
    // refused load, PluginRejection::MissingDecoderApi). Asking the same
    // question the same way is what keeps this denominator and the runner's
    // activeCount numerator counting the same population.
    std::size_t n = 0;
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (!p.loaded) { continue; }
        if (p.decoder != nullptr || p.iqDecoder != nullptr || p.imageDecoder != nullptr) {
            ++n;
        }
    }
    return n;
}

std::size_t Engine::fedDecoderCount() const {
    std::size_t n = 0;
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (!p.loaded) { continue; }
        if (p.decoder == nullptr && p.iqDecoder == nullptr && p.imageDecoder == nullptr) {
            continue;
        }
        if (pluginFeedingAnywhere(cascade::core::pluginKey(p))) { ++n; }
    }
    return n;
}

void Engine::maybeAutoPresetOnStart(const std::string& pluginKey) {
    maybeAutoPreset(pluginKey, "started", /*pin=*/true);
}

void Engine::maybeAutoPresetOnShow(const std::string& pluginKey) {
    maybeAutoPreset(pluginKey, "window opened", /*pin=*/false);
}

void Engine::maybeAutoPreset(const std::string& pluginKey, const char* verb, bool pin) {
    // FIND THE PLUGIN THIS KEY NAMES. Both callers only carry a file name —
    // the same identity recordPluginStopped and the tune grant use — never a
    // LoadedPlugin, so the object with its preset table has to be looked back
    // up here, the same way the web control's remote preset apply does it
    // (this file's r.pluginPresetIndex handling).
    const cascade::core::LoadedPlugin* found = nullptr;
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (cascade::core::pluginKey(p) == pluginKey) {
            found = &p;
            break;
        }
    }
    if (found == nullptr) { return; }

    // THE SAME ENUMERATION drawPluginPresets uses, so this can never see a
    // different set of presets than the row the user could have pressed
    // instead: bounded, and each frequency positively tested so third-party
    // garbage (NaN included) never reaches the decision below.
    std::vector<CascadePreset> own;
    for (const cascade::gui::IndexedPreset& ip : validatedPresets(*found)) {
        own.push_back(ip.preset);
    }
    // THE USER'S OWN PRESETS COME FIRST (0.99.4). autoPresetIndexOnStart
    // applies element 0 unless the receiver already sits on any element, so a
    // channel the user saved against this plugin is what opening it tunes to
    // - and being on it, or on any of the plugin's own, tunes nowhere. Before
    // this, a UK listener on 153.050 MHz was moved to POCSAG's DAPNET preset
    // every time they opened POCSAG. See core/tune_control.hpp.
    const std::vector<CascadePreset> presets =
        cascade::gui::autoPresetCandidates(userPresetsForPlugin(*found), own);
    if (presets.empty()) { return; }

    // WHAT THE RECEIVER IS DOING RIGHT NOW — the same three numbers
    // applyPluginPreset itself moves, read back rather than assumed, so
    // "already inside" means the same thing here as it does to the button.
    const double deviceCentreHz = rx().pipeline_.activeSource().centerFrequencyHz();
    const double vfoOffsetHz = rx().pipeline_.vfoOffsetHz();
    const double deviceRateHz = rx().pipeline_.activeSource().sampleRateHz();

    const int idx = cascade::gui::autoPresetIndexOnStart(presets, deviceCentreHz, vfoOffsetHz,
                                                          deviceRateHz);
    if (idx < 0) { return; }

    CascadePreset ps = presets[static_cast<std::size_t>(idx)];
    // KEEP TUNED ON START (CASCADE_PRESET_KEEP_TUNED_ON_START, 0.99.74; stub campaign B5 - master's, lost with the rest of this function's lines): the
    // plugin asks for its reception SETTINGS (mode, bandwidth, de-emphasis) at the frequency the receiver is on now, not a retune to its preset's.
    if ((ps.flags & CASCADE_PRESET_KEEP_TUNED_ON_START) != 0u) {
        ps.frequencyHz = deviceCentreHz + vfoOffsetHz;
        ps.flags &= ~CASCADE_PRESET_DEVICE_CENTRE;
    }
    // THE IDENTICAL PATH THE BUTTON TAKES: mode, bandwidth, device rate, the
    // tune itself and the plugin's own windows. Starting a decoder (or
    // opening its window) is meant to feel like pressing its preset for it,
    // not a cut-down copy of doing so.
    applyPluginPreset(*found, ps, pin);

    char label[CASCADE_PRESET_LABEL_CHARS + 1];
    std::snprintf(label, sizeof(label), "%.*s", CASCADE_PRESET_LABEL_CHARS,
                  ps.label[0] != '\0' ? ps.label : found->name.c_str());
    cascade::core::diagLogf("plugin: %s %s - applied its preset %s", found->name.c_str(), verb,
                            label);
}

std::string Engine::pluginKeyForDisplayName(const std::string& displayName) const {
    if (displayName.empty()) { return {}; }
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        // LOADED ONLY, as the header says: the host keeps a name on the copy it turns off when two files declare one (resolveDuplicatePlugins), and that copy sorts
        // first by path after an update. Held equal to the table's re-expression, gui::moduleFileForName, by tests/test_module_file_for_name (batch B, finding 2).
        if (p.loaded && p.name == displayName) { return cascade::core::pluginKey(p); }
    }
    return {};
}

bool Engine::pluginMutes(const cascade::core::LoadedPlugin& p) const {
    return pluginMutesFor(p, cascade::core::pluginKey(p));
}

bool Engine::pluginMutesFor(const cascade::core::LoadedPlugin& p, const std::string& key) const {
    const bool def = cascade::core::muteDefaultForCaps(p.capabilities);
    if (key.empty()) { return def; }
    const bool overridden = std::find(pluginMuteOverride_.begin(),
                                      pluginMuteOverride_.end(),
                                      key) != pluginMuteOverride_.end();
    return overridden ? !def : def;
}

void Engine::setPluginMutes(const cascade::core::LoadedPlugin& p, bool mutes) {
    const std::string key = cascade::core::pluginKey(p);
    if (key.empty()) { return; }
    // Stored as a DIFFERENCE from the capability default (see the AppConfig
    // note): choosing the default removes the entry, so a config never carries
    // a redundant override that a later improvement to the default rule could
    // not reach.
    const bool wantOverride = (mutes != cascade::core::muteDefaultForCaps(p.capabilities));
    const auto it = std::find(pluginMuteOverride_.begin(), pluginMuteOverride_.end(), key);
    if (wantOverride && it == pluginMuteOverride_.end()) {
        pluginMuteOverride_.push_back(key);
    } else if (!wantOverride && it != pluginMuteOverride_.end()) {
        pluginMuteOverride_.erase(it);
    }
    rebuildMuteStates();
}

void Engine::rebuildMuteStates() {
    muteStates_.clear();
    // ONE READ OF WHAT IS BEING FED, not one a module (0.99.119): each read waits for the lock the signal thread holds while it decodes, and
    // this runs in the very pass that has just started decoders.
    std::size_t fedCount = 0;
    std::vector<std::string> fed;
    pluginRunner_.feedSnapshot(fedCount, fed);
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if (!p.loaded) { continue; }
        cascade::core::MutePlugin m;
        m.key = cascade::core::pluginKey(p);
        m.name = p.name;
        // RUNNING MEANS ACTUALLY DECODING, and both halves are needed.
        //
        // isFeeding alone would be right but LATE: the stop list is pushed
        // down before the runner is rebuilt (see recordPluginStopped, which
        // records without rebuilding at all on the preset path), so a plugin
        // stopped a moment ago still has its instances and would keep the
        // audio muted until the next rebuild - the exact opposite of what
        // stopping it was for.
        //
        // pluginIsStopped alone is what the audio mute used to ask, and it
        // cannot tell an idle plugin from a working one: with the generator at
        // 2 MS/s and the receiver on 162.000 MHz the Sinks panel read "Muted by
        // AIS" while the Plugins panel read that AIS needs 192 kHz raw I/Q and
        // was not being fed. Silence on behalf of a decoder the application
        // itself says is doing nothing is silence for a reason that is not a
        // reason.
        // (The mute machine is one latch with one popup and mutes the first radio: a plugin on another radio never mutes it - stage 6.)
        m.running = !pluginIsStopped(m.key) && radioOfPlugin(m.key) == 1u && std::find(fed.begin(), fed.end(), m.key) != fed.end();
        m.mutes = pluginMutes(p);
        m.ownSound = p.audioOut != nullptr;   // CASCADE_CAP_AUDIO_OUT (lane MU2): sound of its own, as opposed to a data decoder
        // THE SAME ENUMERATION drawPluginPresets and the preset bars use - one
        // walk of this plugin's table, capped and filtered once, rather than
        // this function repeating a second copy of the cap and the frequency
        // sanity test. This is also THE reason a bar never calls count()/get()
        // itself: this cache is rebuilt on every plugin-set change (see the
        // callers of rebuildMuteStates), and m.presets - with the RAW index
        // and the bounded label a bar needs to draw and to record a press by
        // - is everything cascade::gui::presetBarKeys needs afterwards.
        for (const cascade::gui::IndexedPreset& ip : validatedPresets(p)) {
            const CascadePreset& ps = ip.preset;
            cascade::core::MutePreset mp;
            mp.frequencyHz = ps.frequencyHz;
            mp.bandwidthHz = (ps.bandwidthHz > 0.0 && ps.bandwidthHz < 1e12)
                                 ? ps.bandwidthHz
                                 : 0.0;
            mp.deviceCentre = (ps.flags & CASCADE_PRESET_DEVICE_CENTRE) != 0u;
            mp.index = ip.index;
            mp.label = cascade::gui::presetLabel(ps.label, p.name);
            m.presets.push_back(mp);
        }
        // AND THE USER'S OWN (0.99.4), after the plugin's, recorded in their
        // own index range so a bar's key press says which table to re-read.
        // Being in this list is also what lets the audio mute treat a saved
        // channel exactly as it treats one of the plugin's.
        const std::vector<cascade::core::UserPreset> mine = userPresetsForPlugin(p);
        for (std::size_t i = 0; i < mine.size(); ++i) {
            m.presets.push_back(cascade::gui::userPresetToMutePreset(mine[i], i));
        }
        muteStates_.push_back(std::move(m));
    }
}

std::string Engine::muteNameList(const std::vector<std::string>& names) {
    // "A and B" for two, "A, B and C" beyond: core/tune_control.hpp, where the
    // mute banner's test measures the same sentence the banner draws.
    return cascade::gui::joinMuteNames(names);
}

std::string Engine::muteSubjectText() const {
    if (!rx().pipeline_.pluginAudioMuted()) { return {}; }
    return muteNameList(mutedBy_);
}

// WHICH OF THE PLUGINS NAMED IN mutedBy_ HAVE SOUND OF THEIR OWN (lane MU2): (module file, display name) for each, in the order of mutedBy_. A plugin that is not
// in the mute states any more (unloaded between two passes) counts as having sound of its own - the wording lane MU1 gave every holder.
// (muteHolderHasOwnSound allocates nothing: the lists' fingerprint, which a pass computes every time, asks it per holder - 0.99.120 gate, test_engine_publish_alloc case F.)
bool Engine::muteHolderHasOwnSound(std::size_t i) const {
    if (i >= mutedByKeys_.size()) { return true; }
    const std::string& key = mutedByKeys_[i];
    for (const cascade::core::MutePlugin& m : muteStates_) {
        if (m.key == key) { return m.ownSound; }
    }
    return true;
}

std::vector<std::pair<std::string, std::string>> Engine::muteHoldersOfKind(bool ownSound) const {
    std::vector<std::pair<std::string, std::string>> out;
    for (std::size_t i = 0; i < mutedBy_.size(); ++i) {
        const std::string key = i < mutedByKeys_.size() ? mutedByKeys_[i] : std::string();
        if (muteHolderHasOwnSound(i) == ownSound) { out.emplace_back(key, mutedBy_[i]); }
    }
    return out;
}

// ...as the two facts' text: "<module file><TAB><name>" a line (fact.mute.ownSound, fact.mute.dataOnly).
std::string Engine::muteHolderLines(bool ownSound) const {
    std::string text;
    for (const auto& h : muteHoldersOfKind(ownSound)) {
        if (h.first.empty()) { continue; }   // (a line needs its key)
        text += (text.empty() ? "" : "\n") + h.first + "\t" + h.second;
    }
    return text;
}

void Engine::updateAudioMute() {
    cascade::core::TunePoint tune;
    tune.deviceCentreHz = rx().pipeline_.activeSource().centerFrequencyHz();
    tune.tunedHz = tune.deviceCentreHz + rx().pipeline_.vfoOffsetHz();

    const cascade::core::MuteDecision d =
        cascade::core::muteActive(muteStates_, tune);

    // ARE THE PLUGINS THAT WERE MUTING STILL RUNNING? This is what separates
    // "the user tuned away" from "the user stopped the plugin" - both end the
    // mute, and only the first is worth a dialog. Asked about the specific
    // plugins named in mutedByKeys_ rather than about muting plugins in
    // general; see the note on cascade::core::anyStillRunning for the case
    // that proved the difference on the real application.
    const bool stillRunning =
        cascade::core::anyStillRunning(muteStates_, mutedByKeys_);

    // THE EDGE, evaluated before anything is changed.
    const bool edge = cascade::core::tuneAwayEdge(mutePrevOnPreset_, d.active);
    if (edge && stillRunning) {
        muteKeptRunning_ = true;  // the audio stays down until they answer
    }
    // WHAT THE DIALOG IS ABOUT is decided here, once, from the names that were
    // muting on the frame the user left the preset - and is withdrawn here too
    // when arriving on a preset makes the question moot, or when the plugins it
    // named stop. mutedBy_/mutedByKeys_ still hold the latched names at this
    // point (they are only recomputed below, and only while ON a preset), so
    // the edge captures the plugins the user actually tuned away from.
    const bool wasOpen = mutePopup_.open;
    mutePopup_ = cascade::core::advanceMutePopup(mutePopup_, d.active, edge,
                                                 stillRunning, mutedBy_, mutedByKeys_);
    if (mutePopup_.open && !wasOpen) {
        mutePopupQueued_ = true;
        // API 0.3 8.7: tell the interfaces that asked (FOXAPI_EVENT_MUTE_TUNE_AWAY), with how many plugins the
        // question is about. Sent by the next pass's endPass, after the publish that names them.
        api_->muteTuneAway(static_cast<std::uint32_t>(mutePopup_.names.size()));
    } else if (!mutePopup_.open) {
        // A withdrawal has to cancel a queue as well as an open window: the
        // queue is one frame long, and opening a dialog the frame after the
        // radio arrived on a preset would ask the question in the one place it
        // must never be asked.
        mutePopupQueued_ = false;
    }
    mutePrevOnPreset_ = d.active;

    // Coming BACK to a preset clears the latch, which is what re-arms the
    // popup: the user has to leave again to be asked again. So does the last
    // of those plugins stopping - there is then nothing to keep quiet for, and
    // a banner offering to stop a plugin that is not running would be a button
    // that does nothing.
    if (d.active || !stillRunning) { muteKeptRunning_ = false; }

    const bool muted = d.active || muteKeptRunning_;
    if (d.active) {
        mutedBy_ = d.names;
        mutedByKeys_ = d.keys;
    } else if (!muted) {
        mutedBy_.clear();
        mutedByKeys_.clear();
    }
    // ...and when the latch is holding, mutedBy_ deliberately KEEPS the names
    // from the frame the user tuned away on. They are the plugins the banner
    // is about, and recomputing them off-preset would empty the list and leave
    // a banner that could not say what was muting anything.

    // THE USER'S OWN MUTE IS OR'd IN HERE and nowhere else. It is deliberately
    // not folded into `muted` above: everything above is recomputed from the
    // tuning every frame, so a user mute stored in the same place would be
    // wiped the moment a decoder's preset decided anything, and the Mute key
    // would appear to stop working. The two mutes are separate facts about the
    // same audio. A data decoder suppresses only the demodulated carrier;
    // its own decoded programme must remain audible through that suppression.
    // AND THE THIRD FACT ABOUT THIS AUDIO: whether the radio is transmitting.
    // A receiver left unmuted on the frequency it is transmitting on is a
    // howl, and on a full-duplex board like the Pluto the receiver really is
    // still running while the key is down - which is the point of keeping it
    // running, but not the point of listening to it. The operator can turn
    // the monitor on (transmitMonitor_), which is what somebody working split
    // wants; off is the default and is what everybody else wants.
    //
    // Separate from the other two for the same reason they are separate from
    // each other: it is recomputed from the KEY every frame, and folding it
    // into either of the others would wipe whichever one it was folded into.
    const bool txMute = transmitter_.transmitting() && !transmitMonitor_;
    // THE SIMPLE VIEW'S QUIET PAGE: this one plugin counts as muting, without asking for its preset. Forgotten as soon as it stops or goes, so nobody is left in silence.
    bool quietPage = false;
    if (!quietPageKey_.empty()) {
        const auto it = std::find_if(muteStates_.begin(), muteStates_.end(), [&](const cascade::core::MutePlugin& m) { return m.key == quietPageKey_; });
        if (it == muteStates_.end() || pluginIsStopped(quietPageKey_)) {
            quietPageKey_.clear();
        } else {
            quietPage = !it->ownSound && radioOfPlugin(quietPageKey_) == 1u &&
                        std::find(pluginMuteOverride_.begin(), pluginMuteOverride_.end(), quietPageKey_) == pluginMuteOverride_.end();
        }
    }
    rx().pipeline_.setDemodAudioMuted(muted || quietPage);
    rx().pipeline_.setAudioMuted(rx().userMuted_ || txMute);
}

void Engine::stopMutingPlugins(const std::vector<std::string>& keys) {
    // EXACTLY THE PLUGINS THE MESSAGE NAMED, which is why the keys are an
    // ARGUMENT and not "every running plugin that mutes". Measured on the
    // running application: the wider rule also stopped AIS, which was running
    // 900 MHz away from its own preset and therefore muting nothing, from a
    // dialog whose sentence said "ADS-B". A button must do what the words above
    // it say - so the popup passes what it captured when it opened, and the
    // banner passes what it is displaying.
    //
    // COPIED FIRST because every caller's vector is one of the members cleared
    // below; iterating the caller's own storage while emptying it would be a
    // use-after-clear on the second plugin.
    //
    // All of them in one pass, with a SINGLE rebuild at the end: stopping one
    // at a time would rebuild every other plugin's instances once per plugin
    // stopped, and would leave the audio still muted after the first of what
    // the user read as one decision.
    const std::vector<std::string> copy = keys;
    for (const std::string& k : copy) { recordPluginStopped(k, true); }
    muteKeptRunning_ = false;
    mutedBy_.clear();
    mutedByKeys_.clear();
    mutePopup_ = cascade::core::MutePopupSubject{};
    mutePopupQueued_ = false;
    mutePrevOnPreset_ = false;
    refreshPluginRunner();
}

void Engine::refreshPrivatePlugins() {
    std::vector<std::string> names;
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        if ((p.capabilities & CASCADE_FLAG_PRIVATE_DATA) != 0u && !p.name.empty()) { names.push_back(p.name); }
    }
    names.insert(names.end(), testPrivatePlugins_.begin(), testPrivatePlugins_.end());
    std::sort(names.begin(), names.end());
    std::lock_guard<std::mutex> lk(privatePluginsMutex_);
    if (privatePlugins_ == nullptr || *privatePlugins_ != names) {
        privatePlugins_ = std::make_shared<const std::vector<std::string>>(std::move(names));
    }
}

bool Engine::pluginIsPrivate(const std::string& name) const {
    std::shared_ptr<const std::vector<std::string>> v;
    {
        std::lock_guard<std::mutex> lk(privatePluginsMutex_);
        v = privatePlugins_;
    }
    return v != nullptr && std::binary_search(v->begin(), v->end(), name);
}

void Engine::pumpDecoderOutput() {
    // Called from drawUi every frame, NOT from the panel. The runner's queue
    // is bounded and drops silently by design (the DSP thread must never
    // block on the GUI), so draining only while the Plugins section happened
    // to be expanded would quietly lose decodes the user never knew existed.
    std::vector<cascade::core::DecodedLine> drained = pluginRunner_.drainText();
    for (cascade::core::DecodedLine& l : drained) { l.radio = 1u; }
    for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
        if (!radioRunners_[slot]) { continue; }
        std::vector<cascade::core::DecodedLine> more = radioRunners_[slot]->drainText();
        for (cascade::core::DecodedLine& l : more) { l.radio = static_cast<std::uint32_t>(slot) + 1u; }
        drained.insert(drained.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
    }
    refreshPrivatePlugins();
    for (cascade::core::DecodedLine& l : drained) {
        // A PRIVATE PLUGIN'S LINE stays in this log for the host's own windows and is marked here, the one place that sees them all, so
        // the web mirror, a remote API session and the copied diagnostics can leave it out.
        l.privateData = pluginIsPrivate(l.plugin);
        // THE EVENT FEED (CascadeEvent, plugin_abi.h; docs/PLUGIN-API.md "Decode events"): every drained line is also an event of kind "text", so a plugin that
        // reads events sees what the host's panel shows - except a private plugin's, which only that plugin reads.
        if (pluginApi_) { pluginApi_->hostPostEvent(l.plugin, l.privateData, CASCADE_EVENT_KIND_TEXT, l.text, currentAbsoluteHz()); }
        // COUNTED HERE BECAUSE THIS IS THE ONLY PLACE THAT SEES THEM ALL.
        // decoderLog_ is a bounded tail and drops its oldest entries, so its
        // size is not a count of anything; the status column's rate card
        // differences this cumulative figure over a window instead.
        appendDecoderLine(std::move(l));
    }
    // (The track-info plugin's status lines ("cannot reach the registry") reach the same log as a COMMAND since the pump
    // move's step P2 - FOXAPP_OP_TRACK_INFO_LINE, sent by the window that owns the plugin's cache and polls its text on its
    // own thread; this pass used to ask the window for them through a host hook, on whichever thread it ran.)
    // THE PATCH'S DECODERS, drained every frame for the same reason the
    // runner's are: its queue is bounded and drops. A line is SHOWN only when
    // its node's Text output is wired to a Text sink - that wire is what the
    // Text out part is for, and a decoder wired to nothing is marked on the
    // canvas as having nobody listening. Tagged with the NODE's name, so two
    // POCSAG decoders on two frequencies read as two sources, not one.
    // Pictures: the newest per node, kept (takePatchImage) for the face an interface draws from read_image.
    // From the receiver's patch runner and from EVERY patch radio's own
    // (0.99.17) - a decoder runs on whichever radio it is wired to.
    std::vector<cascade::core::patch::Runner*> patchRunners{&rx().pipeline_.patchRunner()};
    for (auto& [rid, radio] : patchRadios_) {
        (void)rid;
        patchRunners.push_back(&radio->runner());
    }
    std::vector<cascade::core::patch::PatchLine> patchLines;
    for (cascade::core::patch::Runner* pr : patchRunners) {
        for (auto& [node, img] : pr->drainImages()) { takePatchImage(node, std::move(img)); }
        for (cascade::core::patch::PatchLine& pl : pr->drainText()) {
            patchLines.push_back(std::move(pl));
        }
    }
    for (cascade::core::patch::PatchLine& pl : patchLines) {
        {
            PatchDecoderFace& face = patchDecoderFaces_[pl.node];
            face.last = pl.text;
            face.privateData = pl.privateData;   // set with the line it describes
            ++face.lines;
        }
        if (patchFirstLineLogged_.insert(pl.node).second) {
            // THAT a decoder produced text, and how much - never the text.
            // It is decoded traffic (a pager message, an aircraft), which
            // PRIVACY.md says no report carries, and this line used to carry
            // the first 160 characters of it.
            cascade::core::diagLogf("patch: first line from decoder node %u%s (%zu characters)",
                                    static_cast<unsigned>(pl.node),
                                    patchDecoderIsShown(pl.node) ? "" : " (not wired to a Text out)",
                                    pl.text.size());
        }
        // A line is in the backlog only when its Text output reaches a Text out; WHICH Text outs show it is the
        // interface's to route (DECODER_LINES' value[0] names the decoder; the engine no longer keeps a copy per Text out).
        if (!patchDecoderIsShown(pl.node)) { continue; }
        cascade::core::DecodedLine l;
        l.node = pl.node;   // (API 0.3 8.12: DECODER_LINES value[0] - which patch decoder said it)
        // A PRIVATE PLUGIN'S LINE IS MARKED HERE TOO. It carries the NODE's name, so the loop above (which asks by the plugin's name) never saw it: until this
        // mark was added, a pager decoder on the patch reached the web page, a remote session and the copied diagnostics.
        l.privateData = pl.privateData;
        l.plugin = std::move(pl.source);
        l.text = std::move(pl.text);
        appendDecoderLine(std::move(l));
    }
    while (decoderLog_.size() > kDecoderLogMax) { decoderLog_.pop_front(); }
}

void Engine::openTransmitRadio() {
    transmitError_.clear();
    // SEEDED FROM THE RECEIVER when the receiver is a Pluto, because one board
    // doing both is the overwhelmingly common case and making the operator
    // retype an address they have already given is how a transmitter ends up
    // pointed at the wrong machine on a shared bench.
    if (transmitArgs_.empty()) { transmitArgs_ = transmitArgsSeed(); }
    if (txSinkForTest_ != nullptr && transmitArgs_ == "test:tx:dummy") {
        // TESTS ONLY: the table's dummy load (testHooks=1), no RF anywhere.
        transmitter_.setSink(txSinkForTest_());
        transmitter_.setMode(cascade::dsp::txModeFromIndex(transmitModeIndex_));
        transmitter_.setInput(cascade::core::TxInput::Tone);
        transmitter_.setDataFlat(txDataFlat_);
        if (txArmRefusal_.load(std::memory_order_seq_cst) == cascade::core::TxArming::Refusal::NoRadio) { txArmRefusal_.store(cascade::core::TxArming::Refusal::None, std::memory_order_seq_cst); }
        return;
    }
    // THE CONNECT RUNS ON A WORKER (freeze diagnosis P2; stack iiod::connectTcp < PlutoTx::open < Engine::controlLoop). The call is the same
    // PlutoTx::open with the same address and sends the same bytes; only the thread that waits for the network is not the control thread. The worker
    // captures nothing of the engine (the address, a flag and a function pointer), so an open that outlives the engine touches no freed state.
    txOpenPending_ = true;
    txOpenArgs_ = transmitArgs_;
    txOpenAbandon_ = std::make_shared<std::atomic<bool>>(false);
    try {
    if (txOpenNoThreadForTest_) { throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again)); }   // TESTS ONLY: "std::async could not start a thread"
    txOpenFuture_ = std::async(std::launch::async,
        [args = transmitArgs_, abandon = txOpenAbandon_, hook = txOpenForTest_]() -> TransmitOpenResult {
            TransmitOpenResult out;
            if (hook != nullptr) {
                out.sink = hook(args, out.error);
            } else {
                auto tx = std::make_unique<cascade::source::PlutoTx>();
                if (tx->open(args)) {
                    out.sink = std::move(tx);
                } else {
                    out.error = tx->lastError();
                }
            }
            // Nobody wants the answer any more (the transmitter was closed, or the program is leaving): the board is let go here, not on the pass.
            if (abandon->load()) { out.sink.reset(); }
            return out;
        });
    } catch (...) {
        // std::async could not start a thread: nothing is pending and nothing will ever answer, so the flag must not stay set (it would refuse every later TX_OPEN as busy until a
        // TX_CLOSE; review of 0e95c7e1, F10). The failure is published the way an open's own failure is.
        txOpenPending_ = false;
        txOpenArgs_.clear();
        txOpenAbandon_.reset();
        transmitError_ = "the transmit open could not be started";
        cascade::core::diagWarnf("tx: could not open %s - %s", transmitArgs_.c_str(), transmitError_.c_str());
    }
}

void Engine::pollTransmitOpen() {
    if (!txOpenPending_ || !txOpenFuture_.valid()) { return; }
    constexpr auto kNoWait = std::chrono::seconds(0);   // a poll, never a wait
    if (txOpenFuture_.wait_for(kNoWait) != std::future_status::ready) { return; }
    TransmitOpenResult r;
    try {
        r = txOpenFuture_.get();
    } catch (...) {
        r.error = "the transmit open failed unexpectedly";
    }
    txOpenPending_ = false;
    const std::string args = std::move(txOpenArgs_);
    txOpenArgs_.clear();
    txOpenAbandon_.reset();
    finishTransmitOpen(std::move(r), args);
}

void Engine::abandonTransmitOpen() {
    if (!txOpenPending_) { return; }
    if (txOpenAbandon_) { txOpenAbandon_->store(true); }
    // THE FUTURE OF A std::async TASK BLOCKS IN ITS DESTRUCTOR, so it is moved to a detached reaper that waits for the worker (the connect is bounded by
    // iiod::kConnectWait and the replies by kReplyWait) and lets the board go. Nothing here waits: close and exit stay inside their budgets.
    if (txOpenFuture_.valid()) {
        // THE ABANDONED WORKER IS COUNTED until it has ended: a new TX_OPEN is refused meanwhile (applyCommand), so two connects to the same board never overlap and the late
        // one's quieten writes (maximum attenuation, oscillator down) can never land on a board a newer open has just installed and keyed (review of 0e95c7e1, F10).
        // The counter is shared with the reaper, not reached through the engine.
        txOpenEnding_->fetch_add(1);
        std::thread([f = std::move(txOpenFuture_), ending = txOpenEnding_]() mutable {
            try { (void)f.get(); } catch (...) {}
            ending->fetch_sub(1);
        }).detach();
    }
    txOpenPending_ = false;
    txOpenArgs_.clear();
    txOpenAbandon_.reset();
}

void Engine::finishTransmitOpen(TransmitOpenResult r, const std::string& args) {
    if (!r.sink) {
        transmitError_ = r.error;
        cascade::core::diagWarnf("tx: could not open %s - %s", args.c_str(),
                                 transmitError_.c_str());
        return;
    }
    auto tx = std::move(r.sink);
    // A KEY NEVER SURVIVES A TRANSMITTER CHANGE (API 0.2), and the change is HERE, not where the open was accepted: TX_OPEN ended the key then, but a board that was already
    // installed stayed so until now. Key requests are refused while an open is pending (ApiHostImpl::apply, txPluginArmOp), and this ends whatever still stands - the
    // rules' hold or latch and the plugin's window - BEFORE the new board is installed, so no key given to the outgoing board is carried to the incoming one (review of
    // 0e95c7e1, F1: a board nobody keyed would otherwise be keyed one pass after it landed).
    api_->endKeyFromEngine("the transmitter was changed");
    // The board that opened is the one at THIS address: the box, the saved config and the facts say what is connected (review F2; SET_TRANSMIT_ARGS is refused meanwhile too).
    transmitArgs_ = args;
    // THE POWER IS WRITTEN BEFORE THE SINK IS INSTALLED, and it is written
    // through the driver's own clamp - so a config file carrying a number
    // from a board with a different range lands on that board's quiet end
    // rather than on its loud one (source/pluto_tx.hpp, clampTxGainDb).
    tx->setGainDb(transmitPowerDb_);
    transmitPowerDb_ = tx->gainDb();
    transmitter_.setSink(std::move(tx));
    transmitter_.setMode(cascade::dsp::txModeFromIndex(transmitModeIndex_));
    transmitter_.setInput(cascade::core::txInputFromIndex(transmitInputIndex_));
    transmitter_.setToneHz(transmitToneHz_);
    transmitter_.setDataFlat(txDataFlat_);
    // An ARM refusal that said "no transmitter is open" is answered by this (stub campaign B13).
    if (txArmRefusal_.load(std::memory_order_seq_cst) == cascade::core::TxArming::Refusal::NoRadio) { txArmRefusal_.store(cascade::core::TxArming::Refusal::None, std::memory_order_seq_cst); }
    followTransmitFrequency();
}

// (a radio that answers in whole hertz is on the frequency)
static constexpr double kSameDialHz = 1.0;

void Engine::closeTransmitRadio() {
    // setSink(nullptr) stops and destroys whatever is there, which silences
    // it: the driver's stop() and its destructor both do, and Transmitter
    // unkeys before either runs.
    transmitter_.setSink(nullptr);
    transmitError_.clear();
    // The radio is gone, and so is the operator's authorisation to key it: a window armed over one board does not carry over to the next one opened (stub campaign B13).
    txPluginEnd("the transmit radio was closed");
}

void Engine::followTransmitFrequency() {
    watchTransmitDial();   // (lane E20B: radio open or not - what one opens on is decided here too)
    if (!transmitter_.haveSink()) { return; }
    // THE RADIO THE TRANSMITTER FOLLOWS (stage 6): the Pluto's radio, else the first (transmitRadioSlot).
    const SlotScope followed(this, transmitRadioSlot());
    const double want = cascade::gui::txFrequencyHz(transmitSplit_, transmitSplitHz_,
                                                    std::max(0.0, transmitDialHz()));
    // SAID EVERY PASS, WRITTEN ONLY WHEN IT HAS MOVED. This runs every frame and a Pluto's retune is a WRITE on a socket; writing the same number a
    // thousand times a second would saturate the control connection and leave nothing for the controls a hand is actually operating - and retuneHz() writes
    // nothing for a radio already there. It is told what is wanted every time all the same (lane E14, 2026-11-30): key-down is judged
    // against it, and an early return here left it judging against a frequency the dial had since come back from.
    // THE FREQUENCY IS FROZEN WHILE KEYED (the owner's decision of 2026-11-02; core/transmitter.hpp retuneHz, docs/engine-stage4.md 6.31). This is the PASSIVE path
    // - it follows the dial, nobody asked for a frequency - so a held retune is simply not made: no error, nothing to say. The receiver went where the scanner, the
    // plugin, the page or the operator's hand took it; the transmitter follows once the key is up (the next pass that finds it so).
    switch (transmitter_.retuneHz(want)) {
        case cascade::core::Transmitter::Retune::Done:
            // A retune that succeeds takes back what the failed one said here - and only that.
            if (!transmitRetuneNote_.empty()) {
                if (transmitError_ == transmitRetuneNote_) { transmitError_.clear(); }
                transmitRetuneNote_.clear();
            }
            break;
        case cascade::core::Transmitter::Retune::Held:
            break;
        case cascade::core::Transmitter::Retune::Failed:
            transmitError_ = transmitter_.lastError();
            transmitRetuneNote_ = transmitError_;
            break;
    }
}

// --- outside programs and the transmitter (lanes E20 and E20B; core/tx_program_guard.hpp) ----------------------------------------------

cascade::core::TxProgramState Engine::txProgramState() {
    const ApiHost::TxFacts key = api_->txFacts();
    cascade::core::TxProgramState s;
    s.pageOpen = transmitOpen_;
    s.openPending = txOpenPending_;
    s.radioOpen = transmitter_.haveSink();
    s.pluginArmed = txArming_.armed();
    s.remoteAllowed = key.remoteArmed;
    s.keyed = key.owner != 0 || transmitter_.frequencyHeld() || transmitter_.pluginKeyRequested();
    return s;
}

const char* Engine::assistantChangeRefusal() { return cascade::core::txProgramRefusal(txProgramState()); }

const char* Engine::outsideChangeRefusal() { return cascade::core::txOutsideRefusal(txProgramState()); }

void Engine::noteAssistantTune(int radio, double hz) { noteOutsideTune(static_cast<std::uint32_t>(radio), hz, std::string()); }

void Engine::noteOutsideTune(std::uint32_t radio, double hz, const std::string& who) {
    assistantTune_.valid = true;
    assistantTune_.hz = hz;
    assistantTune_.radio = radio;
    assistantTune_.atMs = static_cast<std::int64_t>(steadyNowMs());
    assistantTune_.who = who;
}

void Engine::noteOutsideScanEnd(const std::string& who) {
    const std::uint32_t radio = static_cast<std::uint32_t>(scannerSlot_) + 1u;
    // (A tune of the person's since the scan started has taken the name away - applyCommand - and what the scan left is then not named: it may be where they tuned.)
    if (!assistantTune_.valid || !receiverLive(radio)) { return; }
    const SlotScope scanned(this, scannerSlot_);
    const std::optional<double> waiting = rx().retuneCoalescer_.pendingHz();
    const double centre = waiting ? *waiting : rx().pipeline_.activeSource().centerFrequencyHz();
    noteOutsideTune(radio, centre + rx().pipeline_.vfoOffsetHz(), who);
}

void Engine::noteOutsideCommand(const FoxCommand& c, std::uint32_t radio, const std::string& who) {
    if (!isTuningCommandOfLock(c) || !receiverLive(radio)) { return; }
    const SlotScope tuned(this, static_cast<std::size_t>(radio) - 1u);
    // WHERE THE DIAL IS GOING: a device's retune is paced, so the value waiting to be written is where it is about to be.
    const std::optional<double> waiting = rx().retuneCoalescer_.pendingHz();
    const double centre = waiting ? *waiting : rx().pipeline_.activeSource().centerFrequencyHz();
    const double hz = c.op == FOXAPI_OP_SET_FREQUENCY ? c.num[0] : centre + rx().pipeline_.vfoOffsetHz();
    noteOutsideTune(radio, hz, who);
}

// --- the dial the transmitter may follow (lane E20B; engine.hpp TxDial) ------------------------------------------------------------

void Engine::releaseTransmitDial(double dialHz, const cascade::source::ConverterView::CentreLook& look) {
    txDial_.held = false;
    txDial_.commandPending = false;
    txDial_.goodHz = dialHz;
    // Only a radio somewhere nobody asked for needs to be told that it counts now. One that is on what was asked is left alone: accepting its reading would
    // forget a tune it has not answered yet.
    if (!look.onAsked) { rx().pipeline_.receiveView().acceptCentre(look.radioHz); }
}

// THE FIGURE THE WATCH JUDGED, never a second read of the radio: a server's message can arrive between the two.
double Engine::transmitDialHz() { return txDial_.seen && scopedSlot() == txDial_.slot ? txDial_.goodHz : currentAbsoluteHz(); }

void Engine::watchTransmitDial() {
    if (api_ == nullptr || txDial_.choosing) { return; }
    const std::size_t slot = transmitRadioSlot();
    const SlotScope followed(this, slot);
    cascade::source::ConverterView& view = rx().pipeline_.receiveView();
    TxDial& d = txDial_;
    // EVERY TUNE STILL ON THE RADIO'S LANE COUNTS AS ASKED (lane E44, converter_view.hpp noteAsking); with nothing on the lane no tune is on its way, and one the lane merged
    // away (a newer tune replaced it while it waited) is never answered, so the record of what is on the lane is emptied before the look.
    if (!rx().radioOps_.busy()) { view.forgetLane(); }
    const cascade::source::ConverterView::CentreLook look = view.lookAtCentre();   // ONE look: everything below goes by it
    const bool onAsked = look.onAsked;
    double wentFromHz = 0.0;
    const bool strayed = view.takeStray(wentFromHz) || !onAsked;
    const double dial = std::max(0.0, look.airHz + rx().pipeline_.vfoOffsetHz());
    const bool first = !d.seen;
    // THE FOLLOWED RADIO CHANGES WHEN THE TRANSMITTER OPENS OR CLOSES (lane E44). transmitRadioSlot() answers radio 1 while no board is installed and the Pluto's own radio
    // once one is, so a board opened on a radio that is not radio 1 moves the followed slot on its own. That is the person pressing Open on THAT radio's transmit side, not
    // a radio that arrived with no command: read as one it held the transmitter at radio 1's dial and told the board radio 1's frequency (0.99.117 followed the Pluto
    // radio's own). The mirror is the same: closing the board hands the followed slot back to radio 1. Either way the transmitter takes the dial of the radio it now
    // follows, with no hold. Only a change that comes WITH the board's installing or leaving counts; a radio that arrives or is replaced on its own is still held.
    const bool sinkNow = transmitter_.haveSink();
    const bool byTransmitter = d.seen && sinkNow != d.sinkOpen && slot != d.slot;
    const bool newRadio = d.seen && !byTransmitter && (slot != d.slot || view.binds() != d.binds);
    d.seen = true;
    d.slot = slot;
    d.binds = view.binds();
    d.sinkOpen = sinkNow;
    // THE RADIO THEY CHOSE is the one in place when its open is over. Opening one closes the old one first, and the built-in generator stands in until the new
    // one answers: nobody chose that, so while the open is pending the choice is kept and the stand-in is a move like any other. An open that is over and
    // brought nothing new (it failed) ends the choice.
    // ...AND ITS DIAL IS TAKEN ONLY WHEN IT SHOWS A FREQUENCY THAT WAS ASKED OF IT (lane E42). The engine carries the old dial across to the new radio when the open
    // is over, and the first look can find that radio anywhere else: on a stale message of its server's (a SpyServer's start-up centre, which a message sent
    // before the tune puts back over the figure the tune stored: seen in the integration lane's suite run, the transmitter went to 100.0 MHz + the offset and
    // stayed there), or still on its start-up figure because it has not answered the tune yet. Taking that figure as the person's dial took the transmitter there,
    // and accepted it as asked, so the radio's real answer then read as a move. The choice stays open instead (pickLanded), the transmitter stays where it was,
    // held and said so (the page's "moved on its own" line, tx.dial.held), until the radio is on what was asked. A radio that is replaced again before that was
    // chosen by nobody, so the choice ends with it; and kTxDialPickFreshMs still ends a choice that waits for ever (the hold stands: a typed frequency ends it).
    bool picked = false;
    if (d.pickedAtMs != 0) {
        const bool fresh = static_cast<std::int64_t>(steadyNowMs()) - d.pickedAtMs <= kTxDialPickFreshMs;
        const bool opening = sourceOpenPending();
        if (d.pickLanded && view.binds() != d.pickBinds) {
            d.pickedAtMs = 0;   // another radio came in with no command of theirs: it is not the one they chose
            d.pickLanded = false;
        } else {
            if (fresh && newRadio && !opening) {
                d.pickLanded = true;
                d.pickBinds = view.binds();
            }
            picked = fresh && d.pickLanded && !opening && look.onAsked && !view.awaitingAnswer();
            if (picked || !fresh || (!newRadio && !opening && !d.pickLanded)) {
                d.pickedAtMs = 0;
                d.pickLanded = false;
            }
        }
    }
    if (!cascade::core::txProgramOpen(txProgramState())) {
        // Transmit closed: wherever the radio is counts, as after any outside tune - and a move nobody asked for is remembered, so the page can name it.
        if (!first && !newRadio && !byTransmitter && strayed && std::fabs(dial - d.goodHz) >= kSameDialHz) { noteOutsideTune(static_cast<std::uint32_t>(slot + 1u), dial, "radio-server"); }
        releaseTransmitDial(dial, look);
        return;
    }
    if (first || picked || byTransmitter) {
        releaseTransmitDial(dial, look);
        return;
    }
    if (!d.held) {
        if ((!newRadio && !strayed) || std::fabs(dial - d.goodHz) < kSameDialHz) {
            releaseTransmitDial(dial, look);   // asked for, or no move at all
            return;
        }
        d.held = true;
        d.commandPending = false;
        d.askedKnown = !newRadio;
        d.askedRadioHz = wentFromHz;
        cascade::core::diagLogf("transmit: the receiver's frequency moved with no command, so the transmitter was not moved");
    } else if (newRadio) {
        d.askedKnown = false;
        d.commandPending = false;
    }
    d.movedHz = dial;
    // WHAT ENDS A HOLD: the dial back where the transmitter is; the radio back on what had been asked of it; or a tune of the person's that either set the
    // centre (the radio is on what it asked) or named the frequency the dial is now on. A paced retune is judged when it has landed.
    if (std::fabs(dial - d.goodHz) < kSameDialHz || (d.askedKnown && view.sameCentre(look.radioHz, d.askedRadioHz))) {
        releaseTransmitDial(dial, look);
        return;
    }
    // ...AND NOT WHILE THE LANE STILL HOLDS A FREQUENCY CALL (lane E44): the person's tune is handed to the radio's lane and the radio has not answered it yet, so the
    // judgement below would find the dial where it was and drop the tune as one that changed nothing. It is judged once the lane's call is over.
    if (d.commandPending && !rx().retuneCoalescer_.pendingHz() && !view.awaitingAnswer() && !rx().radioOps_.holds("frequency")) {
        d.commandPending = false;
        if ((view.centreSets() != d.setsAtCommand && onAsked) || (d.commandHz >= 0.0 && std::fabs(dial - d.commandHz) < kSameDialHz)) { releaseTransmitDial(dial, look); }
    }
}

Engine::TxDialCommand Engine::transmitDialBeforeCommand(const FoxCommand& c) {
    watchTransmitDial();   // a move that came before this command is seen before it
    TxDialCommand t;
    t.pickedWas = txDial_.pickedAtMs;
    {
        const SlotScope followed(this, transmitRadioSlot());
        t.sets = rx().pipeline_.receiveView().centreSets();
    }
    t.pick = c.op == FOXAPI_OP_SELECT_SOURCE || c.op == FOXAPI_OP_RADIO_ADD || c.op == FOXAPI_OP_RADIO_REMOVE || c.op == FOXAPP_OP_RECORDINGS_OPEN ||
             c.op == FOXAPP_OP_RADIO_HANDOFF;
    txDial_.choosing = t.pick;
    return t;
}

void Engine::transmitDialAfterCommand(const FoxCommand& c, std::uint32_t radio, const TxDialCommand& before, bool applied) {
    if (before.pick) {
        txDial_.choosing = false;
        txDial_.pickedAtMs = applied ? static_cast<std::int64_t>(steadyNowMs()) : before.pickedWas;
        if (applied) { txDial_.pickLanded = false; }   // a new choice: nothing has landed for it yet
    }
    if (!applied) { return; }
    // (a step or a nudge is measured from where the radio went by itself, so it is no request for a frequency there)
    const bool relative = c.op == FOXAPI_OP_STEP_TUNE || c.op == FOXAPI_OP_SET_VFO_OFFSET || c.op == FOXAPP_OP_SET_VFO_OFFSET_FREE;
    // THE PERSON'S OWN VFO KEYS TUNE THE RECEIVER TOO (lane E44, review tx-safety finding 3): swapping to or selecting the other VFO, and going back from a retune, set the
    // centre as a tune does but are not in the lock's list (they are refused by their own lock checks), so a hold they should end stood: the receiver went to the VFO and the
    // transmitter stayed on the old frequency.
    const bool tunesTheCentre = isTuningCommandOfLock(c) || c.op == FOXAPP_OP_VFO_SWAP || c.op == FOXAPP_OP_VFO_SELECT || c.op == FOXAPP_OP_RETUNE_UNDO;
    if (txDial_.held && !relative && tunesTheCentre && static_cast<std::size_t>(radio) == txDial_.slot + 1u) {
        txDial_.commandPending = true;
        txDial_.setsAtCommand = before.sets;
        txDial_.commandHz = (c.op == FOXAPI_OP_SET_FREQUENCY || c.op == FOXAPP_OP_VFO_TO_ABSOLUTE) ? c.num[0] : -1.0;
    }
    watchTransmitDial();
}

// How close the transmit frequency must be to what was asked for to be called that asker's figure: a radio may settle a little way off a request. Any tuning
// command from anyone else takes the name away whatever the distance (applyCommand).
static constexpr double kOutsideSameHz = 1000.0;

void Engine::pollAssistantTxNote() {
    // Nothing of an outside program's to name - the ordinary case: every one of their servers is off by default - costs this one test a pass. No new tune of
    // theirs can be made while transmit is open, so there is no arm time to remember until there is a tune.
    if (!assistantTune_.valid) {
        txOpenedAtMs_ = 0;
        assistantTxHz_ = 0.0;
        outsideTxHz_ = 0.0;
        return;
    }
    const bool open = assistantChangeRefusal()[0] != '\0';
    if (!open) {
        txOpenedAtMs_ = 0;
    } else if (txOpenedAtMs_ == 0) {
        txOpenedAtMs_ = static_cast<std::int64_t>(steadyNowMs());   // ARM TIME: the minute is counted back from here, and from here outside programs tune no more
    }
    double named = 0.0;
    if (open && assistantTune_.valid && txOpenedAtMs_ - assistantTune_.atMs <= kAssistantTuneFreshMs && transmitter_.haveSink()) {
        const std::size_t slot = transmitRadioSlot();
        if (assistantTune_.radio == static_cast<std::uint32_t>(slot + 1u)) {
            const SlotScope followed(this, slot);
            const double want = cascade::gui::txFrequencyHz(transmitSplit_, transmitSplitHz_, std::max(0.0, transmitDialHz()));
            if (std::fabs(want - assistantTune_.hz) < kOutsideSameHz) { named = want; }
        }
    }
    const bool assistant = assistantTune_.who.empty();
    assistantTxHz_ = assistant ? named : 0.0;
    outsideTxHz_ = assistant ? 0.0 : named;
    if (outsideTxHz_ > 0.0 && outsideTxBy_ != assistantTune_.who) { outsideTxBy_ = assistantTune_.who; }   // (assigned only when it changes: no allocation a pass)
}

void Engine::removeBlockedPlugin(const std::string& fileName) {
    installError_.clear();
    installReport_.clear();

    // THROUGH detachAndUnloadPlugins(), NEVER unloadAll() DIRECTLY. This used
    // to call unloadAll() on its own, on the reasoning that a blocked plugin
    // was never loaded so there was nothing to detach - which is true of the
    // blocked plugin and false of every OTHER plugin, all of which unloadAll()
    // unmaps too, with their track-source, panel and decoder instances still
    // alive. A live handle is memory inside a module that has just been
    // unmapped, and a plugin whose static state owns a thread (Satellites
    // 1.0.1) reached std::terminate in its own CRT the moment that happened:
    // an abort() the crash handler never sees. The ordered sequence exists so
    // there is exactly one way to take a module down; this was the one caller
    // that did not use it.
    if (!detachAndUnloadPlugins()) {
        deferPluginUnload(PluginUnloadOp::RemoveBlocked, fileName);
        return;
    }
    pluginHost_.releaseStaged(fileName);
    std::string err;
    if (pluginRepo_.removeQuarantined(pluginDir_, fileName, pluginQuarantineSuffix(), err)) {
        // The same sentence removeInstalledPlugin() writes, and translated the
        // same way: it was the one install/remove report still joined in
        // English. Built as a string, since a file name has no set length.
        const char* fmt = tr("Removed %s");
        std::vector<char> buf(std::strlen(fmt) + fileName.size() + 8);
        cascade::core::formatUtf8(buf.data(), buf.size(), fmt, fileName.c_str());
        installReport_ = buf.data();
    } else {
        installError_ = err;
    }
    rescanPlugins();
}

void Engine::loadBandPlan() {
    // (bandPlanDirForTest_ is the test.bandPlanDir hook's: the shipped plans
    // sit beside cascade.exe, which no test executable is.)
    const std::string dir =
        bandPlanDirForTest_.empty() ? cascade::core::BandPlan::defaultDir() : bandPlanDirForTest_;
    std::error_code ec;
    // Existence is checked FIRST so the overwhelmingly common "no band plans
    // installed" case stays completely silent, per the feature's contract;
    // only a directory that is really there can produce an error worth
    // showing.
    if (!std::filesystem::is_directory(std::filesystem::path(dir), ec)) { return; }
    bandPlanChoices_ = cascade::core::BandPlan::available(dir);
    // Cleared before every attempt so that picking a working plan after a
    // failed one actually clears the red text — a stale error would outlive
    // the condition that caused it and make a healthy overlay look broken.
    bandPlanError_.clear();
    std::string err;
    if (!bandPlan_.loadSelection(dir, bandPlanSelection_, err)) { bandPlanError_ = err; }
}

void Engine::stopIqRecording() {
    // The recording's start, stop and arming are the scope `recorder` wherever they are called from (0.99.64, core/frame_timing.hpp; stub campaign B18).
    cascade::core::OwnedFrameScope recorderScope(cascade::core::FrameScope::Recorder);
    // A start still opening its file is withdrawn first: nothing is recording yet, so there is no tap to take out and no header to patch, and
    // nothing here waits for the disk (RecordStart::cancel only sets a flag - the file, when it arrives, is closed unused by
    // pollRecordStarts). A no-op when no open is out.
    rx().iqStart_.cancel();
    // Order per the Pipeline::setIqRecorder contract: after the setter returns no writeIq against this recorder is in flight or can begin
    // (the pointer swap serializes on the mutex the DSP thread holds across writes), so the finish - which patches the header and closes
    // the file - cannot overlap a write. Both calls are no-ops when already idle.
    //
    // THE FINISH IS NOT DONE HERE (0.99.65): finishTake detaches the file from the recorder without touching the disk and a worker flushes,
    // patches and closes it. A Record queued behind a finish still out is withdrawn too.
    rx().iqStartQueued_ = false;
    rx().pipeline_.setIqRecorder(nullptr);
    finishTake(true);
}

void Engine::stopAudioRecording() {
    cascade::core::OwnedFrameScope recorderScope(cascade::core::FrameScope::Recorder);
    rx().audioStart_.cancel();  // see stopIqRecording
    rx().audioStartQueued_ = false;
    rx().pipeline_.setAudioRecorder(nullptr);
    finishTake(false);
}

namespace {
// What the worker said, said once, in the log and nowhere else: the synchronous stop said nothing at all about a header that did not reach
// the file (it ignored every result), and this keeps the screen the same - a line the user cannot act on, about a file that still opens -
// while no longer losing the fact. Never names the file.
void collectFinish(std::shared_ptr<cascade::core::RecordFinisher::Ticket>& slot, const char* what) {
    if (!slot || !slot->done.load()) { return; }
    if (!slot->ok.load()) {
        cascade::core::health::noteRecovered(cascade::core::health::Recovered::TakeHeader);
        cascade::core::diagWarnf("recorder: the %s take's file could not be finalised - it keeps the header it was opened with", what);
    }
    slot.reset();
}
}  // namespace

void Engine::finishTake(bool iq) {
    cascade::core::Recorder& rec = iq ? rx().iqRecorder_ : rx().audioRecorder_;
    cascade::core::Recorder::FinishRequest req;
    // False when there is no open file: never started, already stopped, or ended by the size limit (which closed its own file). Nothing to
    // finish, nothing to wait for.
    if (!rec.stopForFinish(req)) { return; }
    // The breadcrumb trail (core/event_trail.hpp): a take ended - its file is handed to the finisher. Not noted when there was nothing to finish (never
    // started, already stopped).
    cascade::core::trail::note(cascade::core::trail::Event::RecStop);
    (iq ? rx().iqFinish_ : rx().audioFinish_) = cascade::core::RecordFinisher::submit(std::move(req));
}

bool Engine::takeFinishing(bool iq) const {
    const auto& slot = iq ? rx().iqFinish_ : rx().audioFinish_;
    return slot && !slot->done.load();
}

namespace {
// THE DISK COULD NOT KEEP UP (0.99.120, lane RC1): a take's queue (core/recorder.hpp) is full when the disk is slow, and the frames it had no room for are
// dropped and counted - the recording loses them, the radio does not. Said in the log, at most once every 10 s per take and once more when the take ends, with
// the running total and never a path. `said` is what the log has already told; a new take (the counter back at 0) starts the account again.
void noteRecorderDrops(const cascade::core::Recorder& rec, std::uint64_t& said, std::chrono::steady_clock::time_point& at, const char* what) {
    const std::uint64_t now = rec.droppedFrames();
    if (now < said) { said = 0; }
    if (now == said) { return; }
    const auto t = std::chrono::steady_clock::now();
    const bool ended = !rec.recording();
    if (!ended && said != 0 && t - at < std::chrono::seconds(10)) { return; }
    cascade::core::diagWarnf("recorder: the disk could not keep up with the %s take - %llu frames in %llu blocks were not recorded%s (the radio itself lost nothing)", what,
                             static_cast<unsigned long long>(now), static_cast<unsigned long long>(rec.droppedBlocks()), ended ? ", in all" : " so far");
    said = now;
    at = t;
}
}  // namespace

void Engine::pollRecordFinishes() {
    const auto service = [this](bool iq) {
        collectFinish(iq ? rx().iqFinish_ : rx().audioFinish_, iq ? "I/Q" : "audio");
        bool& queued = iq ? rx().iqStartQueued_ : rx().audioStartQueued_;
        if (queued && !takeFinishing(iq)) {
            queued = false;
            if (iq) {
                startIqRecording();
            } else {
                startAudioRecording();
            }
        }
    };
    service(true);
    service(false);
    noteRecorderDrops(rx().iqRecorder_, rx().iqDropSaid_, rx().iqDropSaidAt_, "I/Q");
    noteRecorderDrops(rx().audioRecorder_, rx().audioDropSaid_, rx().audioDropSaidAt_, "audio");
    collectFinish(rx().ifFinish_, "IF");
    collectFinish(rx().mpxFinish_, "multiplex");
}

bool Engine::drainRecordFinishes(std::chrono::steady_clock::time_point deadline) {
    // A Record queued behind a finish is not started at quit: the window is closing.
    forEachReceiver([this] {
        rx().iqStartQueued_ = false;
        rx().audioStartQueued_ = false;
    });
    const bool landed = cascade::core::RecordFinisher::drain(deadline);
    if (!landed) {
        cascade::core::diagLogf(
            "recorder: a take's file was still being closed at exit - the disk did not answer in time; it keeps the header it was opened with");
    }
    forEachReceiver([this] {
        collectFinish(rx().iqFinish_, "I/Q");
        collectFinish(rx().audioFinish_, "audio");
        collectFinish(rx().ifFinish_, "IF");
        collectFinish(rx().mpxFinish_, "multiplex");
    });
    return landed;
}

void Engine::pollRecordStarts(double nowS) {
    cascade::core::OwnedFrameScope recorderScope(cascade::core::FrameScope::Recorder);
    // Both takes, the same way: collect a finished open and act on it, then say in the log - once - if one is taking long. A no-op on every
    // pass nothing was requested, so it costs nothing to call unconditionally. `nowS` is the take's start time (the elapsed-time readout's
    // origin): the pass passes its own clock.
    const auto service = [this, nowS](bool iq, cascade::gui::RecordStart& start, const char* what) {
        cascade::gui::RecordStart::Result r;
        if (start.poll(r)) { finishRecordStart(iq, r, nowS); }
        // THE ONLY RECORD A REPORT WILL CARRY of a disk that was slow to open a recording: once when an open has been out for 5 s, once
        // when it comes back. Neither names the directory or the file, which are in the user's profile.
        double seconds = 0.0;
        switch (start.takeNotice(seconds)) {
            case cascade::gui::RecordStart::Notice::Stuck:
                cascade::core::diagWarnf(
                    "recorder: the %s file has not opened for %.0f s - the open is waiting on a worker thread, the pass is not", what, seconds);
                break;
            case cascade::gui::RecordStart::Notice::Recovered:
                cascade::core::diagLogf("recorder: the %s file opened after %.0f s", what, seconds);
                break;
            case cascade::gui::RecordStart::Notice::None:
                break;
        }
    };
    service(true, rx().iqStart_, "I/Q");
    service(false, rx().audioStart_, "audio");
    // A Record that was pressed behind a take's finish, started now its file is closed.
    pollRecordFinishes();
}

void Engine::finishRecordStart(bool iq, cascade::gui::RecordStart::Result& r, double nowS) {
    cascade::core::Recorder& rec = iq ? rx().iqRecorder_ : rx().audioRecorder_;
    const char* what = iq ? "I/Q" : "audio";
    if (r.cancelled) {
        // Stopped while the file was opening: RecordStart has already closed it, and nothing was armed or tapped. Silent on screen - the
        // user pressed Stop, and "the recording ended because you stopped" is not news.
        cascade::core::diagLogf("recorder: the %s take was stopped before its file finished opening", what);
        return;
    }
    if (!r.ok) {
        // The same words Recorder::start gave, a little later.
        rx().recordError_ = r.error;
        return;
    }
    if (iq && rx().pipeline_.inputRateHz() != rx().iqRecordRateHz_) {
        // THE RATE MOVED WHILE THE FILE WAS OPENING (a source switch, a SoapySDR rate change): the header on that file is for the old rate,
        // and a take whose header disagrees with its samples replays detuned - the reason an accepted rate change ends a take already
        // running. Not started, and said, because nothing went wrong that the user did not do.
        r.file = cascade::core::Recorder::OpenedFile{};  // closes it, unused
        // Translated where it is set, like the other notes the engine keeps in a member. The log line below is not.
        rx().recordNotice_ =
            tr("The I/Q recording was not started because the input rate changed while its "
               "file was opening; press Record to start a new one.");
        cascade::core::diagLogf("recorder: the I/Q take was dropped, the input rate changed while its file opened");
        return;
    }
    std::string err;
    // ARM FIRST, TAP SECOND - the Pipeline::set*Recorder contract: the tap must never feed a recorder that is not accepting, and begin() is
    // what makes it accept. No write can be in flight against it yet, because the pipeline has not been given it.
    if (!rec.begin(std::move(r.file), err)) {
        rx().recordError_ = err;
        return;
    }
    rx().recordError_.clear();
    rx().recordNotice_.clear();
    // The breadcrumb trail (core/event_trail.hpp): a take began - its file opened and the recorder is armed. Neither kind is told apart: a take is a take.
    cascade::core::trail::note(cascade::core::trail::Event::RecStart);
    if (iq) {
        rx().iqRecordStartS_ = nowS;
        rx().pipeline_.setIqRecorder(&rx().iqRecorder_);
    } else {
        recplayPreRoll(rec);   // screen lane S3: the replay buffer's audio goes first, when it is on
        rx().audioRecordStartS_ = nowS;
        rx().pipeline_.setAudioRecorder(&rx().audioRecorder_);
    }
}

bool Engine::endTakes(bool iq, bool audio, const char* why, bool asError) {
    const bool endIq = iq && rx().iqRecorder_.recording();
    const bool endAudio = audio && rx().audioRecorder_.recording();
    if (!endIq && !endAudio) { return false; }
    if (endIq) { stopIqRecording(); }
    if (endAudio) { stopAudioRecording(); }
    // Said, not left to be noticed: the Recorder section and the web page
    // both show it, and the next Record press clears it.
    const char* what = (endIq && endAudio) ? "I/Q and audio recordings" :
                       endIq               ? "I/Q recording"
                                           : "audio recording";
    // Plain English, like the source errors beside it: a tr() key here
    // would need an entry in every catalogue under resources/lang.
    const std::string line = std::string("The ") + what + " ended because " + why +
                             ((endIq && endAudio) ? ". The files are closed and complete"
                                                  : ". The file is closed and complete") +
                             "; press Record to start a new one.";
    // An ERROR (a fault) is kept beside whatever error was already showing -
    // a refused start, say - rather than written over it: the earlier one is
    // still true and may be the more useful of the two. A NOTICE (a source
    // the user chose to change) is not an error at all and must not light the
    // web page's FAIL lamp, which reads recordError; it has its own field.
    std::string& slot = asError ? rx().recordError_ : rx().recordNotice_;
    if (slot.empty()) {
        slot = line;
    } else if (slot.find(line) == std::string::npos) {
        slot += " " + line;
    }
    if (asError) {
        cascade::core::diagWarnf("recorder: %s ended because %s", what, why);
    } else {
        cascade::core::diagLogf("recorder: %s ended because %s", what, why);
    }
    return true;
}

void Engine::startReceiver() {
    // THE ONE WAY THE RECEIVER IS STARTED, and it exists for the fault edge.
    // endTakesOnFault acts once per fault, at the top of each frame; a start
    // clears the pipeline's latch. So a fault that lands after this frame's
    // check and is then cleared by a start in the same frame would never be
    // seen at all - and the take would carry on across it. Asked here, while
    // the latch is still up.
    endTakesOnFault();
    rx().usbDrop_.stopped = false;
    rx().pipeline_.start();
    // A start from a faulted, stopped pipeline clears the latch, so whatever
    // the latch does next is a NEW fault: forget the old edge. Without this a
    // second fault landing within a frame of the START (a file or radio that
    // is still broken) found faultSeen_ still true and was never acted on -
    // a take armed after the first fault ran straight on through it. A start
    // that found the pipeline already running changed nothing, and then the
    // latch is down and faultSeen_ already false.
    rx().faultSeen_ = false;
}

void Engine::holdAudioLockForTest() {
    // The seam of FOXSDR_HOLD_AUDIO_LOCK (0.99.68, bounded runs only, see holdAudioLockMs_ in the header): a thread of this process takes
    // the audio mutex - the one the DSP thread holds across a block - and keeps it for that many milliseconds, standing in for a plugin that
    // stretched a block. Once, and logged only when the mutex really is held, so the test can tell a hold that happened from one that did
    // not.
    holdAudioLockDone_ = true;
    holdAudioLockThread_ = std::thread([this] {
        rx().pipeline_.holdLockForTest(cascade::core::Pipeline::LockForTest::Audio, holdAudioLockMs_, &holdAudioLockAcquired_);
    });
    for (int i = 0; i < 250 && !holdAudioLockAcquired_.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (holdAudioLockAcquired_.load(std::memory_order_acquire)) {
        cascade::core::diagLogf("test: holding the audio lock for %d ms", holdAudioLockMs_);
    } else {
        cascade::core::diagLogf("test: the audio lock could not be taken");
    }
}

void Engine::stopReceiver(const char* who) {
    // THE PASS IS IN A RECEIVER STOP, which is made of bounded waits (core/stall_context.hpp kStopWaits): the control watchdog judges it against kStopThresholdMs, not 5 s
    // (report C9E6E94B, 0.99.112), and a report written meanwhile says `pass-phase: receiver-stop`.
    const cascade::core::stall::PassPhaseScope inStop(cascade::core::stall::PassPhase::Stop);
    // Play-stop while recording stops the recording cleanly (spec): taps
    // uninstalled and both WAVs finalized BEFORE the DSP threads join, so a
    // take can never outlive the sample flow it was taping. Only when the
    // receiver is running or faulted - see the header for why a stop that
    // stops nothing leaves an armed take alone. Silent, as it always was: the
    // user pressed Stop, and "the recording ended because you stopped" is
    // not news.
    //
    // ONLY A TAKE THAT IS RUNNING IS ENDED (0.99.68). Each recording stop swaps the pipeline's recorder pointer under audioMutex_, the mutex
    // the DSP thread holds across a whole block, so with nothing recording a stop still queued twice behind the block in progress - and a
    // plugin-heavy block runs for hundreds of milliseconds. The 0.99.65 fast-fail's log: a 740 ms frame, 701 ms of it in recorder, four
    // seconds in, nothing recording, eight seconds before the death. An idle recorder has no tap to take out and no file to finish, so that
    // wait is not spent. The stop still waits once, inside pipeline_.stop(), for the block in progress to end - that wait is the join's.
    const bool running = rx().pipeline_.running() || rx().pipeline_.faulted();
    // The breadcrumb trail (core/event_trail.hpp): the receiver is being stopped, which releases the open radio - by the driver's vocabulary word, never a name.
    if (running) { cascade::core::trail::noteSource(false, cascade::core::health::driverWord(rx().healthWatchKind_)); }
    const bool iq = running && (rx().iqRecorder_.recording() || rx().iqStart_.pending() || rx().iqStartQueued_);
    const bool audio = running && (rx().audioRecorder_.recording() || rx().audioStart_.pending() || rx().audioStartQueued_);
    // The two recording stops timed, for the log line below: the quantity the 0.99.65 report showed as 701 ms. tests/test_stop_ends_
    // recordings.cpp asserts on it.
    const auto recordersFrom = std::chrono::steady_clock::now();
    if (iq) { stopIqRecording(); }
    if (audio) { stopAudioRecording(); }
    if (rx().mpxRecorder_.recording()) { stopMpxRecording(); }
    if (rx().ifRecorder_.recording()) { stopIfRecording(); }
    const long long recordersMs = static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - recordersFrom).count());
    // WHO ASKED, in the log (0.99.68): that same report's log showed the stop's cost and nothing of its cause. One line, before the stop
    // itself, so it is there even if the stop is the last thing the session does. It ends with what the recorders' part of the stop cost.
    cascade::core::diagLogf("receiver: stop requested by %s; %s (recorders %lld ms)", who,
                            !running        ? "the receiver was not running"
                            : (iq && audio) ? "ending the I/Q and audio recordings"
                            : iq            ? "ending the I/Q recording"
                            : audio         ? "ending the audio recording"
                                            : "no recording to end",
                            recordersMs);
    // Unconditional, as the stop of a control request always was (the dome,
    // the key and POWER only ever call this on a running receiver): on a
    // faulted pipeline, run flag already down, it still joins the threads
    // the fault left behind. Joins within ~10 ms, an acceptable one-off hitch
    // on the GUI thread for a Stop.
    rx().pipeline_.stop();
    rx().usbDrop_.stopped = true;   // (a radio that dropped or stalled is not started again behind this Stop: see snapshotUsbDrop)
    // A stop leaves the sink open with nothing feeding it, so its last
    // callback starves - an expected cost of the user's own action, not the
    // machine falling behind. Counted for closeAudioMinute's discount (the
    // 2026-10-29 field report: three STOP presses in one minute = exactly the
    // three starved callbacks that raise the buffer; master 0.99.102,
    // bde914f6). Only a stop that stopped something: a stop of a stopped
    // receiver starves nobody, and counting it would hide a real starved
    // callback. This is the pass's thread, the one that closes minutes.
    if (running) { ++rx().receiverStops_; }
    // THE LAST THING THE STOP DOES, INSIDE THE PHASE: the control thread beats, so a watchdog poll that lands between the end of this scope (which puts the 5 s threshold back) and the next
    // beat at the top of the loop sees a fresh heartbeat, not a pass that has been stopped for 10 s (review of fix/freezes, must-fix 4a).
    controlWatchdog_.heartbeat();
}

void Engine::endTakesOnFault() {
    // On the EDGE, not the level: a take the user arms after seeing FAIL is
    // their choice (it waits for Play like any take armed while stopped), and
    // ending it every frame would make Record look broken while the lamp is
    // lit. Pipeline::start clears the latch, so the next fault is a new edge.
    const bool faulted = rx().pipeline_.faulted();
    if (faulted && !rx().faultSeen_) { endTakes(true, true, "the receiver stopped on a fault", true); }
    rx().faultSeen_ = faulted;
}

void Engine::installSource(std::unique_ptr<cascade::source::IqSource> src) {
    // A SOURCE SWITCH STOPS THE OLD SOURCE THE WAY A STOP DOES (Pipeline::setSource: the same bounded quiesce of the source thread, the old source's own stop): the same bounded waits, so the
    // same phase and threshold as stopReceiver (core/stall_context.hpp kStopWaits), and a beat at the end (review of fix/freezes, must-fix 4b).
    const cascade::core::stall::PassPhaseScope inStop(cascade::core::stall::PassPhase::Stop);
    // BEFORE the swap: setSource keeps the DSP thread running across it, so
    // a take ended afterwards would already hold the first blocks of the new
    // source.
    endTakes(true, false, "the source changed", false);
    // THE OLD RADIO'S SAMPLES WATCH ENDS HERE, before the swap: counted if they arrived; the new source's samples are never its.
    settleRadioSamples(rx());
    // A DRIVER CALL STILL INSIDE THE OLD RADIO (CF3): it is not destroyed under that call, and this thread does not wait for it. The radio is handed to the lane, which
    // releases it on the worker when the call returns; what was queued for it is dropped.
    const bool callInside = rx().radioOps_.busy();
    std::unique_ptr<cascade::source::IqSource> old;
    rx().pipeline_.setSource(std::move(src), callInside ? &old : nullptr);
    rx().radioOps_.abandon(std::shared_ptr<cascade::source::IqSource>(std::move(old)));
    controlWatchdog_.heartbeat();
}

bool Engine::startAudioRecording() {
    cascade::core::OwnedFrameScope recorderScope(cascade::core::FrameScope::Recorder);
    // A take that is recording, or whose file is still opening, is left exactly as it is: a second press of the button, the key or the
    // browser's Record changes nothing (RecordStart refuses a second open anyway, so two cannot race for one file name). One whose start was
    // withdrawn and has not yet come back is neither, and a Record in that gap is not a take.
    if (rx().audioRecorder_.recording() || rx().audioStart_.pending()) { return !rx().audioStart_.cancelled(); }
    // THE PREVIOUS TAKE'S FILE IS STILL BEING CLOSED (a worker's, 0.99.65): this press is remembered and the take starts on the pass that
    // file is closed (pollRecordFinishes). Not started now - a file name has a one-second resolution, and an open beside a file still being
    // finalised could truncate it - and not refused either, so a Stop followed by a Record in one breath (a script, the web remote) still
    // gives the take that was asked for.
    if (takeFinishing(false)) {
        rx().audioStartQueued_ = true;
        return true;
    }
    // THE DISK IS NOT TOUCHED HERE. This used to be Recorder::start, whose create_directories and fopen waited for the disk on this thread,
    // and a slow one froze it (see gui/record_start.hpp). The cheap half stays: a refusal that needs no disk is reported at once.
    std::string err;
    cascade::core::Recorder::OpenRequest req;
    if (!rx().audioRecorder_.prepare(cascade::core::RecordKind::Audio, recordDir_, cascade::core::Pipeline::kAudioRateHz, takePrefix(false), req,
                                err)) {
        rx().recordError_ = err;
        return false;
    }
    cascade::core::Recorder::Opener open = rx().audioRecorder_.opener();
    applyRecordName(req, open);   // (the file-name template, when one is set: engine_recname.cpp)
    rx().audioStart_.request(std::move(open), std::move(req));
    return true;
}

bool Engine::startIqRecording() {
    cascade::core::OwnedFrameScope recorderScope(cascade::core::FrameScope::Recorder);
    // The Record IQ key's body and the web remote's recordIq. Baseband at the DSP input rate through the pipeline's raw tap.
    // See startAudioRecording for the pending and withdrawn cases.
    if (rx().iqRecorder_.recording() || rx().iqStart_.pending()) { return !rx().iqStart_.cancelled(); }
    // See startAudioRecording: behind a finish still out, remembered.
    if (takeFinishing(true)) {
        rx().iqStartQueued_ = true;
        return true;
    }
    const double rate = rx().pipeline_.inputRateHz();
    std::string err;
    cascade::core::Recorder::OpenRequest req;
    if (!rx().iqRecorder_.prepare(cascade::core::RecordKind::BasebandIq, recordDir_, rate, takePrefix(true), req, err)) {
        rx().recordError_ = err;
        return false;
    }
    // The rate the file's header is being written for, kept to compare with the rate when the file arrives: a take is one rate, and a source
    // that changed it while the disk was slow must not get a header that lies (see finishRecordStart).
    rx().iqRecordRateHz_ = rate;
    cascade::core::Recorder::Opener open = rx().iqRecorder_.opener();
    applyRecordName(req, open);   // (the file-name template, when one is set: engine_recname.cpp)
    rx().iqStart_.request(std::move(open), std::move(req));
    return true;
}

void Engine::tuneToBookmark(const cascade::core::Bookmark& b) {
    const rre::SettingFromScope fromBookmark(rre::SettingFrom::Bookmark);   // (a scan of ticked rows is the scanner: its scope is outside this one and wins)
    // Click-to-tune on a bookmark row, and the web remote's bookmarkTune -
    // the DESKTOP's order, which is the one both take since stage 1:
    // frequency through the shared absolute-tune path (same as scanner
    // retunes), then mode and bandwidth. An unknown mode name - a newer
    // build's file, kept verbatim by FreqManager on purpose - leaves the
    // current mode untouched.
    // The band plan's mode first (a bookmark is a "take me there"), then the
    // bookmark's OWN mode over it: a bookmark saved in AM on a band whose
    // convention is USB plays in AM, as it always did.
    followBandModeOnTune(b.freqHz);
    tuneAbsoluteHz(b.freqHz);
    for (int m = 0; m < 8; ++m) {
        if (b.mode == kModeNames[m]) {
            commitModeIndex(m);
            break;
        }
    }
    // Same clamp as the config restore: [3 kHz, 90% of channel rate].
    const double bwHi = kVfoBwMaxChanFrac * rx().pipeline_.channelRateHz();
    const double bwBefore = rx().vfoBandwidthHz_;
    rx().vfoBandwidthHz_ = std::max(kVfoBwMinHz, std::min(b.bandwidthHz, bwHi));
    applyChannelBandwidth();
    // -1 for a bookmark saved at a bandwidth the list does not carry (one
    // taken while a preset had the VFO at 40 kHz, say): the combo letters the
    // real figure and ticks nothing.
    rx().bandwidthIndex_ = bandwidthStepIndex(rx().vfoBandwidthHz_);
    if (rx().vfoBandwidthHz_ != bwBefore) { logBandwidthChange("bookmark"); }
    WireA::of(*this).afterBookmarkTune(b);   // wire-a: the squelch and tone the bookmark carries
}

std::uint64_t Engine::addBookmarkHere(const std::string& name, const std::string& group) {
    cascade::core::Bookmark b;
    b.name = name;
    b.group = group;   // "" = ungrouped, as every bookmark was before master's 0.99.93
    if (b.name.empty()) {
        // A nameless row would render blank; default to the frequency.
        char def[32];
        std::snprintf(def, sizeof(def), "%.4f MHz", currentAbsoluteHz() / 1.0e6);
        b.name = def;
    }
    // "Current" is the tuned station: center readback + VFO offset (the band
    // the spectrum overlay marks), with the live mode and the REQUESTED
    // bandwidth (the overlay's value, pre any Vfo clamp).
    b.freqHz = currentAbsoluteHz();
    b.mode = kModeNames[rx().modeIndex_];
    b.bandwidthHz = rx().vfoBandwidthHz_;
    const int at = freqMgr_.add(std::move(b));
    saveBookmarks();
    return at >= 0 && static_cast<std::size_t>(at) < freqMgr_.list().size()
               ? freqMgr_.list()[static_cast<std::size_t>(at)].id
               : 0;
}

cascade::core::Scanner::Params Engine::scannerParams() const {
    // The stored parameters -> Params. Scanner::configure sanitizes (swap,
    // step floor, negative times), so the raw values can be handed over.
    cascade::core::Scanner::Params p;
    p.startHz = scanStartMhz_ * 1.0e6;
    p.stopHz = scanStopMhz_ * 1.0e6;
    p.stepHz = scanStepKhz_ * 1.0e3;
    p.dwellMs = scanDwellMs_;
    p.holdMs = scanHoldMs_;
    p.resumeMs = scanResumeMs_;
    p.listenMs = scanListenMs_;
    // LIST MODE (stub campaign B6): the ticked rows of the frequency list stand in for the range.
    if (scanTicked_) { p.list = tickedScanList(); }
    WireA::of(const_cast<Engine&>(*this)).adjustScannerParams(p);   // wire-a: the plan's list and the extras
    return p;
}

bool Engine::selectSourceById(const std::string& id) {
    // THE IDS (docs/engine-stage1.md): "siggen"; "<kind>:<args>" for a scanned
    // device (kind "soapy" or a native driver key); "row:iqfile" and
    // "row:soundcard" for the two rows that only show their panel;
    // "file:<path>" and "open-pluto:<args>" for the panels' Open keys; and
    // "soundcard:open" for the sound card panel's Open, which opens the card
    // the panel describes (its settings are not in the id - OPEN, see the
    // doc). Every scanned-device id is MATCHED against the enumerated lists,
    // never handed to a driver verbatim: a browser must not be able to pass
    // arbitrary kwargs to a vendor module.
    if (id == "siggen") {
        selectSource(0);
        return true;
    }
    if (id == "row:iqfile") {
        selectSource(1);
        return true;
    }
    if (id == "row:soundcard") {
        selectSource(kSoundCardRow);
        return true;
    }
    if (id == "soundcard:open") {
        rx().sourceError_.clear();
        launchSoundCardOpen(false, soundCard_);
        return true;
    }
    const std::size_t colon = id.find(':');
    if (colon == std::string::npos) { return false; }
    const std::string kind = id.substr(0, colon);
    const std::string args = id.substr(colon + 1);
    if (kind == "file") {
        openIqFile(args);
        return true;
    }
    if (kind == "file-raw") {   // screen lane S3: a file with no header; the person says its sample format and rate
        cascade::core::RawFileId rawId;
        if (!cascade::core::parseRawFileId(args, rawId)) {
            rx().sourceError_ = "that raw file's format, rate or path was not understood";
            return false;
        }
        openIqFile(rawId.path, args);
        return true;
    }
    if (kind == "open-pluto") {
        openPlutoAt(args);
        return true;
    }
    if (kind == "open-rtltcp") {
        openRtlTcpAt(args);
        return true;
    }
    if (kind == "open-kiwisdr") {
        openKiwiAt(args);
        return true;
    }
    if (kind == "open-rawiq") {
        openRawIqAt(args);
        return true;
    }
    // wire-b begin: "open-<key>:<arguments>" of the lane's source table
    if (const wireb::SourceKind* wb = wireb::findSourceByOpenWord(kind)) {
        openWireBSourceAt(*wb, args);
        return true;
    }
    // wire-b end
    // The KIND is matched too - a native row and a Soapy row for one dongle
    // carry the same serial.
    if (cascade::gui::isNativeSourceKind(kind)) {
        for (std::size_t i = 0; i < nativeDevices_.size(); ++i) {
            if (nativeDevices_[i].driver == kind && nativeDevices_[i].args == args) {
                selectSource(kNativeRowBase + static_cast<int>(i));
                return true;
            }
        }
    } else {
        // (a row left out beside its native radio is still there to be asked for by name)
        const auto named = [&args](const cascade::source::SoapyDeviceInfo& d) { return d.args == args; };
        if (std::any_of(soapyDevices_.begin(), soapyDevices_.end(), named) || std::any_of(soapyHidden_.begin(), soapyHidden_.end(), named)) {
            soapyAskedFor_.insert(args);
            applyOneRadioRowsAndFollow();
        }
        for (std::size_t i = 0; i < soapyDevices_.size(); ++i) {
            if (soapyDevices_[i].args == args) {
                selectSource(soapyRowBase() + static_cast<int>(i));
                return true;
            }
        }
    }
    rx().sourceError_ = "no scanned device matches those arguments; rescan and try again";
    // THE RADIO IS GONE SINCE THE LAST SCAN (unplugged, or never listed): an open that did not happen, filed like one that failed
    reportFailedOpen(kind, args, "the radio is not listed by the last scan: it may have been unplugged since", cascade::core::radioreport::Trigger::UserPick, /*superseded=*/false,
                     0.0, -1, /*seriesRetry=*/unattendedAttempt_ > 1);   // (vehicle mode's watchdog asking again and again: one report, the rest counted)
    return false;
}

std::vector<cascade::gui::RunnableDecoder> Engine::runnableDecoders() const {
    // Built from the runner rather than from the loaded list: "running" here
    // means BEING FED, which is the only sense in which a decoder is costing
    // this machine anything (running_view.hpp says why).
    std::vector<cascade::gui::RunnableDecoder> runnable;
    for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
        if (!lp.loaded) { continue; }
        const bool isDec = lp.decoder != nullptr || lp.iqDecoder != nullptr ||
                           lp.imageDecoder != nullptr;
        if (!isDec) { continue; }
        cascade::gui::RunnableDecoder rd;
        rd.name = lp.name;
        rd.key = cascade::core::pluginKey(lp);
        rd.stopped = pluginIsStopped(rd.key);
        rd.feeding = pluginFeedingAnywhere(rd.key);
        rd.idle = pluginIsIdle(rd.key);
        runnable.push_back(std::move(rd));
    }
    return runnable;
}

// THE ONE PLACE modeIndex_ IS ASSIGNED (0.99.62): the diagnostics context names the mode, so the write and the block's render are one
// step - a new writer that went round this would leave a crash report describing the wrong mode (tests/test_diag_context_app.cpp).
void Engine::commitModeIndex(int index) {
    if (index < 0 || index >= 8) { return; }
    rx().modeIndex_ = index;
    if (radioIsKiwi()) {
        // A KiwiSDR radio: the mode is the RECEIVER's (it sends audio demodulated in it); this radio's own demodulator passes the audio (RAW). A mode the receiver has no word
        // for (WFM, DSB, RAW) is kept as the user's pick and leaves the receiver in its last mode (the refusal sentence is in the source's lastError).
        if (auto* kiwi = dynamic_cast<cascade::source::KiwiSdrSource*>(rx().device_)) { (void)kiwi->setServerMode(static_cast<int>(kModeMap[index])); }
        rx().pipeline_.setDemodMode(cascade::dsp::DemodMode::RAW);
    } else {
        rx().pipeline_.setDemodMode(kModeMap[index]);
    }
    // The breadcrumb trail (core/event_trail.hpp): a demodulator change, by its fixed name.
    cascade::core::trail::noteMode(index);
    refreshDiagContext();
}

// THE LINE THAT WAS MISSING. Three 0.99.59 reports said the bandwidth control did nothing, and the log could not say whether it had ever
// been used: a mode change wrote "mode: AM, bandwidth 10000" and a bandwidth change wrote nothing at all. Bandwidth only, never a
// frequency (see setModeIndex).
void Engine::logBandwidthChange(const char* how) {
    cascade::core::diagLogf("bandwidth: %.0f Hz in %s (%s)", rx().vfoBandwidthHz_, kModeNames[rx().modeIndex_], how);
}

void Engine::setBandwidthIndex(int index) {
    if (index < 0 || index >= kBwCount) { return; }
    const double before = rx().vfoBandwidthHz_;
    rx().bandwidthIndex_ = index;
    rx().vfoBandwidthHz_ = kBwHz[index];
    applyChannelBandwidth();
    // A pick of the step already in force changes nothing and says nothing.
    if (rx().vfoBandwidthHz_ != before) { logBandwidthChange("bandwidth list"); }
}

// THE PASSBAND PER MODE (lane E18; AppConfig::modePassbandHz). A mode entered takes the width a hand last set in it, held inside what the channel can pass today
// (the memory keeps the hand's figure), or - never set - its own default, as before. The caller applies it (applyChannelBandwidth).
void Engine::takeModePassband(int index) {
    rx().bandwidthIndex_ = kModeDefaultBw[index];
    rx().vfoBandwidthHz_ = kBwHz[rx().bandwidthIndex_];
    const double kept = modePassbandHz_[static_cast<std::size_t>(index)];
    if (kept > 0.0) {
        rx().vfoBandwidthHz_ = std::max(kVfoBwMinHz, std::min(kept, kVfoBwMaxChanFrac * rx().pipeline_.channelRateHz()));
        rx().bandwidthIndex_ = bandwidthStepIndex(rx().vfoBandwidthHz_);
    }
}

// A HAND set the width in force: it is this mode's from now on.
void Engine::rememberHandPassband() { modePassbandHz_[static_cast<std::size_t>(std::clamp(rx().modeIndex_, 0, 7))] = rx().vfoBandwidthHz_; }

void Engine::setModeIndex(int index) {
    if (index < 0 || index >= 8) { return; }
    commitModeIndex(index);
    takeModePassband(index);
    applyChannelBandwidth();
    // The MODE and its bandwidth - a demodulator change, not a tuning change.
    // No frequency reaches the log, here or anywhere else.
    cascade::core::diagLogf("mode: %s, bandwidth %.0f", kModeNames[index], rx().vfoBandwidthHz_);
}

// THE TAIL OF AN IMPORT, on the pass that collects the worker's read (engine_disk_work.cpp): the rows join the list, the note and the log say what
// happened. `path` is the one the read was asked for (the quotes taken off), `readMs` the worker's time.
bool Engine::finishBookmarkImport(cascade::core::ImportResult r, const std::string& p, double readMs) {
    const auto t0 = std::chrono::steady_clock::now();
    if (!r.error.empty() && r.items.empty()) {
        // THE REASON IN THE USER'S LANGUAGE (0.99.80, stub campaign B8 - master's window said it so): the core's three reasons are English
        // sentences, which put an English tail on "Could not import: ..."; the log below keeps the core's own words. Anything else passes
        // through as it was.
        std::string reason = r.error;
        if (r.error.rfind("cannot open", 0) == 0) {
            reason = cascade::core::formatText(tr("the file \"%s\" could not be opened"), p.c_str());
        } else if (r.error.rfind("cannot read", 0) == 0) {
            reason = cascade::core::formatText(tr("the file \"%s\" could not be read"), p.c_str());
        } else if (r.error.rfind("no line had a usable frequency", 0) == 0) {
            reason = tr("no line of the file had a usable frequency");
        }
        bookmarkImportNote_ = cascade::core::formatText(tr("Could not import: %s"), reason.c_str());
        // The file's KIND, never its name or path: "never the name or path of
        // a file you opened" (PRIVACY.md), and a frequency list's name is
        // usually what is on it.
        // importFrequencyFile's "cannot open" names the path; the log does not.
        std::string why = r.error;
        for (std::size_t at = why.find(p); !p.empty() && at != std::string::npos;
             at = why.find(p, at)) {
            why.replace(at, p.size(), "(the file)");
        }
        // (The extension through a UTF-8 path: .string() of a path with a letter outside the ANSI page throws on Windows.)
        const auto extension = std::filesystem::path(std::u8string(p.begin(), p.end())).extension().u8string();
        const std::string kind(extension.begin(), extension.end());
        cascade::core::diagWarnf("bookmarks: an import (%s) failed: %s", kind.c_str(), why.c_str());
        return false;
    }
    const std::size_t found = r.items.size();
    const std::size_t added = freqMgr_.addMany(std::move(r.items));
    const double ms =
        readMs + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    char note[320];
    cascade::core::formatUtf8(note, sizeof(note),
                  "%s: %zu entries read, %zu added%s%s%s", r.format.c_str(), found, added,
                  found > added ? " (the rest were already here)" : "",
                  r.skipped > 0 ? ", some had no usable frequency" : "",
                  r.shifted > 0 ? ", converter Shift values were not applied" : "");
    bookmarkImportNote_ = note;
    cascade::core::diagLogf("bookmarks: imported a %s file - %zu read, %zu added, %zu skipped, %zu shifted, %.0f ms",
                            r.format.c_str(), found, added, r.skipped, r.shifted, ms);
    if (added > 0) { saveBookmarks(); }
    return true;
}

void Engine::saveBookmarks() {
    if (bookmarkPath_.empty()) { return; }  // hermetic run: never touch disk
    bookmarkSaveDirty_ = true;
    bookmarkSaveDueS_ = clockS() + 1.0;
}

void Engine::flushBookmarkSave(bool force) {
    // THE LAST SAVE'S ANSWER, whenever it has come back (0.99.64: the write is on a worker, so what it says is a pass or more late). A
    // failure is shown in the words the synchronous save gave; a success clears a stale error.
    {
        bool ok = false;
        std::string err;
        if (bookmarkSaver_.poll(ok, err)) {
            if (ok) {
                bookmarkError_.clear();  // a successful save clears a stale error
            } else {
                bookmarkError_ = err;
            }
        }
    }
    if (!bookmarkSaveDirty_ || bookmarkPath_.empty()) { return; }
    if (!force && clockS() < bookmarkSaveDueS_) { return; }
    bookmarkSaveDirty_ = false;
    // The snapshot is taken on this thread, so the worker never reads the list being edited; the write itself - the folder, the temp file, the
    // flush, the rename - is the worker's. NEVER WAITS FOR THE DISK.
    bookmarkSaver_.request(bookmarkPath_, freqMgr_.serialize());
}

void Engine::flushMarkerSave(bool force) {
    // The last save's answer first, as flushBookmarkSave does (0.99.64).
    {
        bool ok = false;
        std::string err;
        if (markerSaver_.poll(ok, err)) {
            if (ok) {
                markerError_.clear();
            } else {
                markerError_ = err;
            }
        }
    }
    if (markerPath_.empty()) { return; }  // hermetic run: never touch disk
    const unsigned v = freqMarkers_.version();
    if (v == markerSavedVersion_) {
        markerSaveDueS_ = -1.0;
        return;
    }
    const double now = clockS();
    if (!force) {
        // Half a second after a change is first seen: a note is typed a character at a time, and costs at most two writes a second rather
        // than one a keystroke.
        if (markerSaveDueS_ < 0.0) {
            markerSaveDueS_ = now + 0.5;
            return;
        }
        if (now < markerSaveDueS_) { return; }
    }
    // The text is taken here; the write is the worker's (see flushBookmarkSave).
    markerSaver_.request(markerPath_, freqMarkers_.serialize());
    // Recorded either way: a save that failed is reported, not retried every frame; the next change tries again.
    markerSavedVersion_ = v;
    markerSaveDueS_ = -1.0;
}

bool Engine::drainListSaves(std::chrono::steady_clock::time_point deadline) {
    // What is left of the one deadline, never negative: a write that has already finished is still collected at zero
    // (ConfigWriter::finishOrAbandon).
    const auto now = std::chrono::steady_clock::now();
    const auto left = now < deadline ? std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now) : std::chrono::milliseconds(0);
    bool landed = true;
    if (!bookmarkSaver_.finishOrAbandon(left)) {
        cascade::core::diagLogf("bookmarks: final save abandoned - the disk did not answer in time");
        landed = false;
    } else if (!bookmarkSaver_.lastOk() && bookmarkSaver_.completed() > 0) {
        bookmarkError_ = bookmarkSaver_.lastError();
        cascade::core::diagWarnf("bookmarks: the final save failed");
        landed = false;
    }
    if (!WireA::of(*this).drain(left)) { landed = false; }   // wire-a: the lane's files
    if (!markerSaver_.finishOrAbandon(left)) {
        cascade::core::diagLogf("markers: final save abandoned - the disk did not answer in time");
        landed = false;
    } else if (!markerSaver_.lastOk() && markerSaver_.completed() > 0) {
        markerError_ = markerSaver_.lastError();
        cascade::core::diagWarnf("markers: the final save failed");
        landed = false;
    }
    return landed;
}

void Engine::tuneAbsoluteHz(double absHz, bool isPluginPreset) {
    // The same setter + readback path the toolbar digit wheel uses, with the
    // VFO offset preserved: command the SOURCE center so the VFO band lands
    // on absHz. A refusal (a tune the driver rejects) needs no handling —
    // every display, and the scanner's user-tune baseline, follows the
    // readback, which simply won't move. isPluginPreset is only ever true from
    // applyPluginPreset, forwarded so a mismatch this produces can say which
    // plugin's button asked for it — see applyRetuneNow.
    // CENTRE TUNING (engine serial lane A, row T4; Receiver::ctun_): with it ON a tune that lands inside the span the radio is already showing moves the VFO and leaves the radio's centre (and so the
    // spectrum and waterfall) where they are; one that lands outside it moves the centre, as it always did, and keeps the offset. OFF is the old rule: the offset is kept and the centre follows.
    if (rx().ctun_ && !isPluginPreset) {
        const double centre = askedCentreHz();
        const double rate = rx().pipeline_.inputRateHz();
        const double off = absHz - centre;
        if (rate > 0.0 && std::fabs(off) + 0.5 * rx().vfoBandwidthHz_ <= 0.45 * rate) {
            rx().pipeline_.setVfoOffsetHz(off);
            if (scopedSlot() == 0u && rx().pipeline_.running() && !scanner_.active()) { audioOutputTunePending_ = true; }
            return;
        }
    }
    retuneSourceHz(absHz - rx().pipeline_.vfoOffsetHz(), isPluginPreset);
    // A MANUAL TUNE gives an audio-output decoder its first chance to play (an independent wake signal before it has an instance to
    // report as the playing plugin); the pass's lifecycle step consumes it (engine_plugin_run.cpp).
    if (scopedSlot() == 0u && rx().pipeline_.running() && !scanner_.active() && !isPluginPreset) { audioOutputTunePending_ = true; }
}

// The tuning commands the frequency lock refuses (the same set as the window's own lock, slint/gaps_logic.cpp isTuningCommand): the ones that move a radio's frequency.
bool Engine::isTuningCommandOfLock(const FoxCommand& c) {
    switch (c.op) {
        case FOXAPI_OP_SET_CENTRE:
        case FOXAPI_OP_SET_FREQUENCY:
        case FOXAPI_OP_SET_VFO_OFFSET:
        case FOXAPI_OP_STEP_TUNE:
        case FOXAPI_OP_BOOKMARK_TUNE:
        case FOXAPI_OP_PLUGIN_PRESET:
        case FOXAPP_OP_VFO_TO_ABSOLUTE:
        case FOXAPP_OP_SET_VFO_OFFSET_FREE:
        case FOXAPP_OP_USER_PRESET_APPLY: return true;
        case FOXAPP_OP_SCANNER_LIST: return c.ival[0] == 2;   // 2 = start a list scan (0 and 1 only choose the mode)
        case FOXAPP_OP_AIRBAND: return c.ival[0] == 1 || c.ival[0] == 2 || c.ival[0] == 6;   // listen, next block, tune one
        case FOXAPI_OP_SCANNER_RUN: return c.ival[0] != 0;
        default: return false;
    }
}

void Engine::retuneSourceHz(double centerHz, bool isPluginPreset) {
    // THE LOCK'S CHOKE POINT: the scanner's next step, a plugin's request_tune and every command that gets past the op-level refusal reach the source here.
    if (rx().tuneLocked_) { return; }
    // Hardware tunes are PACED (see the header declaration): a burst becomes
    // one device call per interval with the latest value. Everything without
    // a USB control path underneath applies immediately.
    //
    // The SCANNER also bypasses the pacing: tickScanner() reads the frequency
    // back synchronously after every commanded tune to set its user-wins
    // baseline, and a tune held by the coalescer would make that readback
    // stale — the scanner would then see its own deferred retune land a frame
    // later and stop itself, misreading it as the user's hand. The scanner is
    // a control loop paced by its own dwell, not a human gesture burst.
    //
    // pendingRetuneIsPreset_ carries isPluginPreset across the coalescer the
    // same way retuneCoalescer_ itself carries centerHz: overwritten on every
    // call, so whichever value was requested LAST is the one a deferred
    // apply sees — "latest wins" for the context, not just the frequency.
    rx().pendingRetuneIsPreset_ = isPluginPreset;
    rx().pendingRetuneFrom_ = rre::currentSettingFrom();
    // A SOURCE WITH NO TUNER (a sound card) is tuned by its VFO instead - see
    // gui::tuneWithFixedCentre.
    if (retuneFixedCentre(centerHz)) { return; }
    if (rx().device_ == nullptr || (scanner_.active() && scannerSlot_ == scopedSlot())) {
        applyRetuneNow(centerHz, isPluginPreset);
        return;
    }
    if (rx().retuneCoalescer_.request(centerHz, steadyNowMs())) {
        applyRetuneNow(centerHz, isPluginPreset);
    }
}

// THE STEREO SYSTEM (FOXAPP_OP_SET_STEREO_SYSTEM): automatic means OIRT polar modulation inside 65.8 to 74 MHz and the pilot-tone system everywhere else; the pipeline is told
// only when the answer changes (its setter is a post to the DSP thread).
void Engine::pollStereoSystem() {
    int want = rx().stereoSystem_;
    if (want == 0) {
        const double hz = currentAbsoluteHz();
        want = (hz >= 65.8e6 && hz <= 74.0e6) ? 2 : 1;
    }
    if (want != rx().stereoSystemApplied_) {
        rx().pipeline_.setStereoSystem(want);
        rx().stereoSystemApplied_ = want;
        ++stereoSystemVersion_;
    }
}

void Engine::pollPendingRetune() {
    if (const std::optional<double> hz = rx().retuneCoalescer_.due(steadyNowMs())) {
        const rre::SettingFromScope from(rx().pendingRetuneFrom_);   // the latest request's, as its preset flag is
        applyRetuneNow(*hz, rx().pendingRetuneIsPreset_);
    }
}

void Engine::applyRetuneNow(double centerHz, bool isPluginPreset) {
    // ONE place where the source centre moves. The pipeline cannot observe a
    // device retune (the source owns the tuner), so the RDS/stereo decoders
    // have to be told explicitly — otherwise the previous station's PS name
    // stays on screen over the new one, which is a wrong readout, not a
    // cosmetic lag. No-op when the tune does not actually move anything, so
    // a repeated command cannot keep the decoders permanently reset.
    cascade::source::IqSource& src = rx().pipeline_.activeSource();
    // (CF3: with a tune still on the radio's lane the readback is the old one, so "already there" says nothing - going back must still be sent.)
    if (!rx().radioOps_.busy() && src.centerFrequencyHz() == centerHz) { return; }
    // What the rate and the source's own error line were BEFORE the tune: a
    // tune can move the rate too (below).
    const double rateBeforeHz = src.sampleRateHz();
    const std::string errBefore = src.lastError();
    // Out-of-band applies (a device open's carry-across) pace the next burst
    // off this moment too, so the coalescer's clock never lags an apply.
    rx().retuneCoalescer_.noteApplied(steadyNowMs());
    if (!radioLeavesControlThread()) {
        g_tuneRefusalMark = rre::refusalSequence();   // noteTuneRefused reads it: a refusal the driver did not say is said there
        const bool applied = src.setCenterFrequencyHz(centerHz);
        finishRetune(centerHz, isPluginPreset, applied, rateBeforeHz, errBefore);
        return;
    }
    // A RADIO WHOSE CALLS MAY LEAVE THIS THREAD (SDRplay): the call is on its lane (CF3).
    const double beforeHz = src.centerFrequencyHz();
    // WHAT THE RADIO IS TO BE TOLD IS WORKED OUT HERE (converter, ppm), and the worker calls the radio itself. It does not go through the pipeline's view: a source
    // chosen before the worker had run re-bound that view, and the old radio's retune went to the new one, from the worker.
    const cascade::source::ConverterView::TunePlan plan = rx().pipeline_.planTune(centerHz);
    // (lane E20B: the transmitter follows only a receive dial that was ASKED for. This tune is asked for the moment it is handed to the lane, ahead of the radio's
    // answer, which is recorded by finishTune below: the radio's own readback may show the new figure first, and that is not the radio moving by itself.)
    rx().pipeline_.noteTuneAsking(plan);
    RadioCall rc;
    rc.key = "frequency";
    rc.what = "retune";
    rx().tuneAskedHz_ = centerHz;
    // (whether this tune is outside what the radio publishes, for the refusal below: asked of the radio by the worker, never by this thread - a readback here
    // waits behind a write that is still in the radio, once for each tune.)
    const cascade::core::ConverterSetting conv = rx().pipeline_.converter();
    const double radioHz = cascade::core::radioFromAir(conv, centerHz);
    const auto outside = std::make_shared<bool>(false);
    rc.call = [plan, radioHz, outside](cascade::source::DeviceSource& d) {
        double loHz = 0.0;
        double hiHz = 0.0;
        *outside = d.frequencyRangeHz(loHz, hiHz) && (radioHz < loHz || radioHz > hiHz);
        return plan.reachable && d.setCenterFrequencyHz(plan.toldHz);
    };
    rc.done = [this, plan, centerHz, isPluginPreset, rateBeforeHz, errBefore](bool applied, const std::string&, bool driverSaid) {
        rx().pipeline_.finishTune(plan, applied);
        // A refusal the driver already said is not said again (noteTuneRefused, on this thread's count).
        g_tuneRefusalMark = driverSaid ? rre::refusalSequence() - 1 : rre::refusalSequence();
        finishRetune(centerHz, isPluginPreset, applied, rateBeforeHz, errBefore);
    };
    // A REFUSAL AFTER THE RADIO HAS BEEN LEFT is still a report (noteTuneRefused is `done`'s, which will not run). What it says follows noteTuneRefused's own rule:
    // a refusal inside the published range with no converter is a busy driver and is not filed.
    rc.orphanedRefusal = [radio = static_cast<const void*>(rx().device_), outside, converted = cascade::core::converterActive(conv), kind = rx().sourceKind_]() {
        if (!*outside && !converted) { return; }
        rre::noteControlRefused(radio, kind.c_str(), rre::Control::Frequency, *outside ? "outside the range this radio can do" : "the radio refused the tune", *outside);
    };
    rc.undo = [back = rx().pipeline_.planTune(beforeHz)](cascade::source::DeviceSource& d) {
        if (back.reachable) { (void)d.setCenterFrequencyHz(back.toldHz); }  // (the view's memo is still that tune's: the cancelled one was never recorded)
    };
    rc.undone = [this]() {
        rx().pipeline_.resetRds();
        runner().retune(rx().pipeline_.activeSource().centerFrequencyHz());
        if (dynamic_cast<cascade::source::SdrPlaySource*>(rx().device_) != nullptr) { refreshDeviceGainMirrors(); }
    };
    (void)radioCall(std::move(rc));
}

void Engine::showDeviceRate() {
    rx().deviceRateIndex_ = nearestIndex(rx().deviceRatesHz_, rx().pipeline_.activeSource().sampleRateHz());
    followInputRate();
}

// What follows a tune once the source has answered: at once for the generator, a file or a healthy radio.
void Engine::finishRetune(double centerHz, bool isPluginPreset, bool applied, double rateBeforeHz, const std::string& errBefore) {
    cascade::source::IqSource& src = rx().pipeline_.activeSource();
    rx().pipeline_.resetRds();
    // I/Q decoders are told for the same reason: they work on the raw band and
    // several of them (ADS-B, AIS) report when the receiver is nowhere near
    // the frequency they need. Reading back from the source rather than
    // trusting the requested value, because a device may land on a nearby
    // tuning step and the decoder should be told where it actually is.
    const double landedHz = src.centerFrequencyHz();
    // (The decoders run on the first radio only until stage 6: another radio's retune is none of theirs.)
    runner().retune(landedHz);   // (the scoped radio's decoders - stage 6)
    // AN RSP's LNA RANGE FOLLOWS THE BAND IT IS TUNED TO, and a tune into a band with fewer states lowers the state to fit: show both.
    if (dynamic_cast<cascade::source::SdrPlaySource*>(rx().device_) != nullptr) { refreshDeviceGainMirrors(); }

    // SAY WHEN THE RADIO CANNOT TUNE THERE. Measured on a USRP B200: a request
    // for 7.000 MHz landed at 30.800 MHz with sourceError_, faultMessage and
    // the log all silent — the counter simply showed the wrong figure and the
    // plugin it was for looked broken instead of the hardware. The comparison
    // and the wording live in core/tune_control.hpp so they are testable
    // without an open device; this call site only supplies what the device
    // actually said.
    //
    // ONLY A TUNE THAT WAS APPLIED CAN HAVE BEEN COERCED. A source that
    // refused the call - the driver busy behind its control lock during a
    // fast VFO drag, a vendor fault, an exception - leaves its readback where
    // it was and says so through sourceError; comparing that stale readback
    // with the request logged "asked for 124.19 MHz, the B200 answered
    // 124.69 MHz", a coercion that never happened (seen on the desk the day
    // this check was added).
    if (applied) {
        noteTuneMismatch(centerHz, landedHz, isPluginPreset);
    } else {
        noteTuneRefused(centerHz, isPluginPreset);
    }

    // A TUNE THAT MOVED THE RATE. An RX888 tuned from HF into VHF at more than
    // 8 MS/s narrows its rate to what the tuner's IF allows, inside
    // setCenterFrequencyHz, and says so through lastError() on a call that
    // returned true. Through 0.99.34 nothing here looked: the chain kept
    // running at the old rate (a wrong span, every decoder on the wrong time
    // base), the Rate combo kept the old entry, and the reason was unread.
    if (applied) {
        const cascade::gui::RetuneRateOutcome moved =
            cascade::gui::rateAfterRetune(src, rateBeforeHz, errBefore, rx().sourceError_);
        if (moved.rateMoved) {
            rx().sourceError_ = moved.sourceError;
            if (rx().device_ != nullptr) {
                rx().deviceRateIndex_ = nearestIndex(rx().deviceRatesHz_, moved.rateHz);
            }
            followInputRate();
        }
    }
}

void Engine::noteTuneRefused(double requestHz, bool isPluginPreset) {
    // THE OTHER HALF OF "SAY WHEN THE RADIO CANNOT TUNE THERE": a radio that
    // refuses outright leaves the counter exactly where it was, and until this
    // existed nothing anywhere said why. Shown where the coerced-tune sentence
    // is shown and logged once per distinct request, for the same reason
    // noteTuneMismatch logs once. cascade::gui::tuneRefusedMessage answers
    // nothing for a refusal INSIDE the radio's range, which is a busy driver
    // and not a fact about the radio.
    double rangeLoHz = 0.0;
    double rangeHiHz = 0.0;
    const bool hasRange = rx().device_ != nullptr && rx().device_->frequencyRangeHz(rangeLoHz, rangeHiHz);
    // requestHz is an AIR frequency (activeSource() speaks air). With a
    // converter on, the sentence is the converter's, in air terms; without
    // one, air and radio are the same number and the plain sentence speaks.
    const cascade::core::ConverterSetting conv = rx().pipeline_.converter();
    // THE FIGURES THE SENTENCE PRINTS ARE THE DIAL'S (lane KM2, 0.99.121): requestHz is the radio's centre (air terms with a converter), and the person typed the dial, which is the
    // centre plus the tuning offset. 7.1 MHz typed with the program's 0.300 MHz offset is 6.800 MHz at the radio, and the sentence used to say 6.800 (20 of 20 on a real RTL-SDR).
    // Only what is PRINTED is shifted; what is judged (the range, the gap, the tolerance) is still the centre's.
    const double userShiftHz = rx().pipeline_.vfoOffsetHz();
    // A GAP IN THE RANGE (the E4000's, drivers finding 3 of the 0.99.118 review) is a fact about the radio like an out-of-range request, said the same way.
    double gapLoHz = 0.0;
    double gapHiHz = 0.0;
    const bool hasGap = rx().device_ != nullptr && rx().device_->frequencyGapHz(gapLoHz, gapHiHz);
    std::string note =
        cascade::core::converterActive(conv)
            ? converterTuneNote(requestHz, /*refused=*/true, 0.0, isPluginPreset, userShiftHz)
            : cascade::gui::tuneRefusedMessage(requestHz, hasRange, rangeLoHz, rangeHiHz,
                                               isPluginPreset, userShiftHz);
    if (note.empty() && !cascade::core::converterActive(conv)) {
        note = cascade::gui::tuneGapMessage(requestHz, hasGap, gapLoHz, gapHiHz, isPluginPreset, userShiftHz);
    }
    if (note.empty()) { return; }
    rx().tuneMismatchNote_ = note;
    if (requestHz == lastRefusedRequestHz_) { return; }
    lastRefusedRequestHz_ = requestHz;
    // WHERE the request fell against the range, never either frequency: what
    // somebody tunes to must not reach a report (PRIVACY.md), and "below its
    // range" diagnoses the refusal as well as the number did. Judged at the
    // RADIO, which is where the range is.
    const double radioHz = cascade::core::radioFromAir(conv, requestHz);
    const bool inGap = hasGap && radioHz > gapLoHz && radioHz < gapHiHz;
    const char* where = !cascade::core::airReachable(conv, requestHz)
                            ? "(beyond what the converter can deliver)"
                        : !hasRange             ? "(it publishes no range)"
                        : radioHz < rangeLoHz   ? "below its range"
                        : radioHz > rangeHiHz   ? "above its range"
                        : inGap                 ? "inside a gap in its range"
                                                : "inside its range";
    // THE RADIO REFUSED A TUNE it was asked for: said to the owner as a refusal of the frequency (the BAND is the only thing a refusal carries, never the number) unless the
    // driver already said it at the place it noticed. A request outside the range the radio publishes is the user's own value, with its own class.
    // (a source that is not a radio, the generator or a file, has no device_ and nothing to say: the all-ones mark reads as "already said")
    const bool outsideRange = (hasRange && (radioHz < rangeLoHz || radioHz > rangeHiHz)) || inGap;
    rre::noteRefusalIfSilentSince(rx().device_ != nullptr ? g_tuneRefusalMark : ~std::uint64_t{0}, rx().device_, rx().sourceKind_.c_str(), rre::Control::Frequency,
                                  outsideRange ? "outside the range this radio can do" : "the radio refused the tune", outsideRange);
    // A sound card is not named (its name() carries the card's own name).
    cascade::core::diagLogf("source: the %s refused a tune %s",
                            rx().sourceKind_ == "soundcard" ? "sound card" : rx().pipeline_.activeSource().name(),
                            where);
}

void Engine::noteTuneMismatch(double requestHz, double answeredHz, bool isPluginPreset) {
    double rangeLoHz = 0.0;
    double rangeHiHz = 0.0;
    // device_ is null for the generator and the IQ file — neither has a range
    // to ask about, and tuneMismatchMessage already knows what an absent one
    // means (drop the range sentence rather than print a sentinel as if it
    // were a fact).
    const bool hasRange = rx().device_ != nullptr && rx().device_->frequencyRangeHz(rangeLoHz, rangeHiHz);
    // Both figures are AIR frequencies; with a converter on the sentence says
    // so in the converter's terms (see noteTuneRefused).
    const cascade::core::ConverterSetting conv = rx().pipeline_.converter();
    // The figures printed are the DIAL's, not the radio's centre (see noteTuneRefused, lane KM2).
    const double userShiftHz = rx().pipeline_.vfoOffsetHz();
    rx().tuneMismatchNote_ =
        cascade::core::converterActive(conv)
            ? converterTuneNote(requestHz, /*refused=*/false, answeredHz, isPluginPreset, userShiftHz)
            : cascade::gui::tuneMismatchMessage(requestHz, answeredHz, hasRange, rangeLoHz,
                                                rangeHiHz, isPluginPreset, userShiftHz);
    if (rx().tuneMismatchNote_.empty()) { return; }
    // ONCE PER DISTINCT REQUEST. A repeated identical command (a user pressing
    // the same preset twice, or the scanner dwelling on a frequency the radio
    // refuses) lands on the same wrong answer every time; logging it again on
    // every occurrence would fill the diagnostics bundle with one repeated
    // line and push everything else out of it.
    if (requestHz == rx().lastMismatchRequestHz_ && answeredHz == rx().lastMismatchAnswerHz_) {
        return;
    }
    rx().lastMismatchRequestHz_ = requestHz;
    rx().lastMismatchAnswerHz_ = answeredHz;
    // HOW FAR OFF and whether the radio clamped to its range, never either
    // frequency (see noteTuneRefused). The error in ppm alone does not say
    // what was tuned.
    // At the RADIO: that is where the range and the synthesiser are.
    const double requestRadioHz = cascade::core::radioFromAir(conv, requestHz);
    const double answeredRadioHz = cascade::core::radioFromAir(conv, answeredHz);
    const bool atEdge = hasRange && (std::fabs(answeredRadioHz - rangeLoHz) < 1.0 ||
                                     std::fabs(answeredRadioHz - rangeHiHz) < 1.0);
    const double ppm = (requestRadioHz != 0.0)
                           ? (answeredRadioHz - requestRadioHz) / requestRadioHz * 1.0e6
                           : 0.0;
    cascade::core::diagLogf("source: the %s answered a tune somewhere else (%s, %+.0f ppm)",
                            rx().sourceKind_ == "soundcard" ? "sound card" : rx().pipeline_.activeSource().name(),
                            atEdge ? "at the edge of its range" : "not at a range edge", ppm);
}

double Engine::askedCentreHz() {
    if (rx().radioOps_.holds("frequency")) { return rx().tuneAskedHz_; }
    return rx().pipeline_.activeSource().centerFrequencyHz();
}

// WHERE THE RECEIVER IS TUNED: a step, the scanner's own check and the band a tune leaves all start here, so a retune still with the radio counts as made.
double Engine::currentAbsoluteHz() {
    return askedCentreHz() + rx().pipeline_.vfoOffsetHz();
}

// THE BAND PLAN'S MODE FOLLOWS A BAND SWITCH (a beta tester, an HF operator, 2026-11-09: "when switching bands the LSB/USB mode should
// be set automatically: 7 MHz should show LSB, 14 MHz USB; the operator stays free to change the mode for that band afterward"). The
// rule is core/band_mode.hpp's, which the ImGui window applied to its typed entry alone since 0.99.83 (field report a09fe097) and the
// Slint window not at all: the mode moves only when the retune CROSSES into a different entry of the plan (from a gap counts), never
// within one (an FT8 setup on 7.074 USB survives a retype to 7.040), never out of RAW, never without a convention. The band being
// LEFT is read here, so this runs BEFORE the tune it accompanies. THE PER-BAND MODE MEMORY IS NOTHING NEW: within a band the mode is
// whatever the hand last set - the rule's own "same entry, no change" - and the next switch applies the destination's convention
// again; nothing is stored per band. Where the plan has no entry for the destination (the default WORLD plan carries no 40 m or
// 80 m entry, since the three ITU regions disagree about their edges) nothing can follow: a regional plan has them.
std::string Engine::followBandModeOnTune(double toAbsHz) {
    if (!bandModeFollow_ || !std::isfinite(toAbsHz)) { return {}; }
    const cascade::core::BandEntry* to = bandPlan_.at(toAbsHz);
    if (to == nullptr) { return {}; }
    const cascade::core::BandEntry* from = bandPlan_.at(std::max(0.0, currentAbsoluteHz()));
    const char* want = cascade::core::conventionalModeForBand(to->service, toAbsHz);
    if (!cascade::core::modeFollowsTypedBandChange(from, to, kModeNames[rx().modeIndex_], want)) { return {}; }
    for (int m = 0; m < 8; ++m) {
        if (std::strcmp(kModeNames[m], want) == 0) {
            // setModeIndex logs the mode and bandwidth the change moves to; this line says WHY it moved. The band's NAME only,
            // never a frequency (core::scrubUploadLine).
            cascade::core::diagLogf("mode follows the band plan: %s", to->name.c_str());
            setModeIndex(m);
            return to->name;
        }
    }
    return {};
}

void Engine::scannerFrame() {
    if (!scanner_.active()) { return; }
    const rre::SettingFromScope fromScanner(rre::SettingFrom::Scanner);

    // User wins: any tune this frame that the scanner did not command —
    // digit wheel, VFO drag/slider (the offset is part of the absolute
    // frequency), bookmark click, source switch — leaves the readback off
    // the last commanded value, and the scan stops rather than fight the
    // user's hands. Checked BEFORE tick so the stale squelch state of a
    // just-abandoned frequency can never emit one more retune.
    if (scannerHasExpected_ &&
        std::fabs(currentAbsoluteHz() - scannerExpectedAbsHz_) > kScanUserTuneEpsHz) {
        scanner_.stop();
        return;
    }

    // Squelch-open per the squelch's own OPEN comparison (Squelch::process
    // opens at channel power > threshold; > , not >=): same power quantity,
    // same threshold value (squelchDb_ mirrors what setSquelchDb pushed).
    // Documented approximation: the reading comes from the pipeline's
    // S-meter snapshot — an EMA ~100x slower than the squelch's internal
    // meter — and the close-side hysteresis/hold are not replicated. For
    // the scan decision only "is a signal present now" matters, and the
    // S-meter is the one channel-power readout that is lock-free from the
    // GUI thread.
    // LIST MODE FOLLOWS THE TICKS (stub campaign B6): a row ticked or unticked while the scan runs re-reads the list (the reconfigure restarts at
    // the first entry, which is the Scanner's rule for new parameters). Any other edit - a star, a bookmark added elsewhere, a heard time written
    // - leaves the scan where it is, or it would be pulled off the signal it is holding. Nothing ticked: stop.
    if (scanTicked_ && freqMgr_.version() != scanListVersion_) {
        scanListVersion_ = freqMgr_.version();
        const std::vector<double> now = tickedScanList();
        if (now.empty()) {
            scanner_.stop();
            return;
        }
        if (now != scanList_) { configureScanner(); }
    }

    const bool squelchOpenRaw = rx().pipeline_.signalPowerDb() > rx().squelchDb_;
    // wire-a begin: the scan's own trigger (when it is on) replaces the squelch's answer; the level goes to the scanner for per-entry thresholds
    const bool squelchOpen = WireA::of(*this).scanOpen(squelchOpenRaw, scanner_.index(), rx().pipeline_.signalPowerDb());
    // wire-a end
    const std::optional<double> retune =
        scanner_.tick(clockS() * 1000.0, squelchOpen, rx().pipeline_.signalPowerDb());
    if (retune.has_value() && scanTicked_) {
        // THE ROW ITSELF, so its mode and bandwidth come with it - an airband row is AM at 10 kHz, a broadcast row WFM.
        cascade::core::Bookmark row;
        bool found = false;
        for (const cascade::core::Bookmark& b : freqMgr_.list()) {
            if (b.scan && b.freqHz == *retune) {
                row = b;
                found = true;
                break;
            }
        }
        if (found) {
            tuneToBookmark(row);
        } else {
            tuneAbsoluteHz(*retune);
        }
        scannerExpectedAbsHz_ = currentAbsoluteHz();
        scannerHasExpected_ = true;
    } else if (retune.has_value()) {
        WireA::of(*this).scanTune(*retune);   // wire-a: tuneAbsoluteHz, plus the mode and bandwidth of a plan range
        // Baseline from READBACK, not the request: a device that coerces
        // the tune must not read as a user action next frame.
        scannerExpectedAbsHz_ = currentAbsoluteHz();
        scannerHasExpected_ = true;
    }
}

double Engine::publishReceiverState() {
    // THE ONE PUBLISH (engine stage 2). Two reads are made once and handed to
    // both halves: the fault sentence (a string copy under the pipeline's
    // lock) and the RDS snapshot (likewise).
    // WHICH PART OF A SLOW PUBLISH (engine/slow_pass_step.hpp, lane E28): the pass's own line says "the publish step", and two field reports could not be taken
    // further than that.
    PassStepTimer part("publish, ", "");
    part.next("the receiver state");
    const std::string faultMessage = rx().pipeline_.faultMessage();
    // (test.rds stands in for the decoder's snapshot in a hermetic engine.)
    const cascade::core::RdsSnapshot rds = testRdsOn_ ? testRds_ : rx().pipeline_.rdsSnapshot();
    observeRdsForLog(1, rds);   // engine lane E1: the RDS log (core/rds_log.hpp), off unless the user switched it on
    cascade::core::PublishedState ps{};
    fillPublishedState(ps, faultMessage, rds);
    // The fault sentence the list block carries whole (API 0.3 8.10): the one the state's faultMessage cut. Assigned
    // into a string that keeps its room, so a settled pass allocates nothing.
    rx().apiFaultText_ = testFault_.empty() ? rx().withoutThreadWords(faultMessage) : testFault_;
    // The engine API's lists, handed over BEFORE the state whose listSeq
    // says they changed.
    part.next("the lists");
    ps.app.listsFingerprint = publishApiLists();
    lastListsFingerprint_ = ps.app.listsFingerprint;
    part.next("the web status");
    std::shared_ptr<cascade::net::RadioStatus> lists = std::make_shared<cascade::net::RadioStatus>();
    std::vector<std::uint64_t> bookmarkIds;
    fillStatusLists(*lists, faultMessage, rds, bookmarkIds);
    part.next("the snapshot");
    rx().receiverSnapshot_->publish(ps, std::move(lists), std::move(bookmarkIds));
    // (The spectrum the browser long-polls is the table's read_spectrum on the web server's session, filled by endPass - stage 5e; it was
    // the window's copy of what it drew until then.)
    return ps.rx.centreHz;
}

void Engine::fillStatusLists(cascade::net::RadioStatus& s, const std::string& faultMessage,
                                const cascade::core::RdsSnapshot& rds,
                                std::vector<std::uint64_t>& bookmarkIds) {
    // THE TEXT AND THE LISTS of /api/status, as the browser has always been
    // sent them: every std::string and std::vector member of RadioStatus, and
    // nothing else - the figures come from the PublishedState
    // (net::composeRadioStatus puts the two together on the reader's
    // thread). Everything read here is read on the GUI thread, which is the
    // contract activeSource() and its readbacks require.
    cascade::source::IqSource& src = rx().pipeline_.activeSource();
    s.faultMessage = faultMessage;
    s.sourceName = src.name();  // copied into a std::string here, deliberately
    // The frequency readout's face, as the NAME the page and the config file
    // both speak - see RadioStatus::tunerDisplayStyle.
    s.tunerDisplayStyle = frontEndFacts().tunerDisplayStyle;   // handed over (OPEN 4)
    s.sourceKind = rx().sourceKind_;
    // THE TRANSMITTER, AS THE BROWSER SEES IT (0.95.1): transmitting,
    // transmitAvailable and the hold are figures (fillPublishedState:
    // TX_KEYED, TX_REMOTE_ARMED, txHoldRemainingMs).
    //
    // transmitAvailable IS TWO CONDITIONS, and the second one is the point: a
    // radio has to be open AND the transmit page has to be on screen. Opening
    // a transmitter is already a deliberate act at this machine, and requiring
    // the page as well means a remote key can only ever be closed while the
    // operator has the transmitter in front of them - so the state the page
    // shows is the state somebody is looking at. Closing the page revokes the
    // remote key exactly as it releases the local PTT.
    s.soapyArgs = rx().deviceArgs_;
    s.antenna = rx().deviceAntenna_;
    s.antennas = rx().deviceAntennas_;
    s.sourceError = rx().sourceError_;
    // NATIVE ROWS FIRST, exactly as the desktop combo orders them, so the
    // browser's list and the application's list are the same list.
    for (const cascade::source::NativeDeviceInfo& d : nativeDevices_) {
        s.devices.push_back({d.label, d.args, d.driver});
    }
    for (const cascade::source::SoapyDeviceInfo& d : soapyDevices_) {
        s.devices.push_back({d.label, d.args, "soapy"});
    }
    // THE DEVICE THAT IS ALREADY OPEN MUST APPEAR IN THE LIST even when no
    // scan has run this session. soapyDevices_ is filled only by an explicit
    // scan (enumeration walks the USB bus, so it is never done automatically),
    // but a device restored from the config is open and receiving — and a
    // source list that omitted it showed only "Signal generator" while the
    // radio was plainly working, with no way to select it back after switching
    // away.
    if (rx().device_ != nullptr && !rx().deviceArgs_.empty()) {
        bool listed = false;
        for (const cascade::net::RadioStatus::SoapyDevice& d : s.devices) {
            if (d.args == rx().deviceArgs_ && d.kind == rx().sourceKind_) {
                listed = true;
                break;
            }
        }
        if (!listed) {
            s.devices.insert(s.devices.begin(), {s.sourceName, rx().deviceArgs_, rx().sourceKind_});
        }
    }
    for (std::size_t i = 0; i < rx().deviceGainNames_.size(); ++i) {
        const double db = (i < rx().deviceGainsDb_.size())
                              ? static_cast<double>(rx().deviceGainsDb_[i])
                              : 0.0;
        // WITH THE UNIT, so the browser can letter the number the same way
        // the desktop does. The value field keeps its name and its meaning -
        // a page written against an older build still reads it - and "unit"
        // says whether it is decibels or the radio's own steps.
        s.gains.push_back({rx().deviceGainNames_[i], db, cascade::gui::gainUnitWire(gainUnitAt(i))});
    }

    // The same names the Sinks panel shows, from the same source, so the two
    // clients cannot disagree about why the radio is quiet.
    s.audioMutedBy = muteSubjectText();
    if (!s.audioMutedBy.empty()) {   // which of those have sound of their own, and which are data decoders (lane MU2)
        for (const auto& h : muteHoldersOfKind(true)) { s.audioMutedOwnSound.push_back(h.second); }
        for (const auto& h : muteHoldersOfKind(false)) { s.audioMutedDataOnly.push_back(h.second); }
    }
    // WHO THE SPEAKERS BELONG TO, from the same runner the SINK card asks, so
    // the browser and the bench cannot tell different stories about what is
    // coming out of this radio. Empty is the ordinary case: the demodulated
    // audio is playing and the two gap counters (figures) have nothing to
    // report.
    s.audioSource = runner().publishPlayingPlugin();
    s.recordDir = recordDir_;
    s.recordError = rx().recordError_;
    s.recordNotice = rx().recordNotice_;

    // A FEW HUNDRED AT MOST go to the browser: an imported list of 33 000
    // would be copied every frame and serialised on every poll, for a page
    // that can only ever show a screenful. Favourites first, then the ones
    // nearest the tuned frequency; `bookmarkIds` maps the browser's row
    // numbers to the bookmarks' IDS for tune and remove - ids, not list
    // indices, because a desktop add, remove or star applied before the next
    // web request (the command drain runs first in a frame) shifts every index
    // after it, and a stale index names a different bookmark. The ids travel
    // IN THE PUBLISHED BLOCK with these rows (the web server's session reads
    // them from readFull() when a request is POSTED, stage 5d - it was the
    // pass at apply time before), so the map and the rows /api/status serves
    // are always from the same publish.
    {
        const std::vector<cascade::core::Bookmark>& all = freqMgr_.list();
        bookmarkIds.clear();
        for (const std::size_t i : freqMgr_.nearestSubset(currentAbsoluteHz(), 300, 100)) {
            const cascade::core::Bookmark& b = all[i];
            bookmarkIds.push_back(b.id);
            s.bookmarks.push_back({b.name, b.freqHz, b.mode, b.bandwidthHz});
        }
    }

    const std::shared_ptr<const TrackFeed> extras = trackFeed();
    // THE TRACKS ARE THE WINDOW'S POLL, AS IT HANDED THEM OVER (TrackFeed::polled; pump move step P3): the plugin UI is the
    // window's and its poll rewrites its vectors every frame, so this pass reads an immutable copy and never the vector itself.
    // With no window there is no feed, and no tracks (stage 7 decides whether a headless engine polls the plugin UI itself).
    static const std::vector<cascade::core::HostTrack> kNoTracks;
    for (const cascade::core::HostTrack& t : extras != nullptr ? extras->polled : kNoTracks) {
        // THE SAME STALENESS RULE THE DESKTOP MAP APPLIES, so the two views do
        // not disagree about what is still flying. A dropped target simply
        // stops appearing in the snapshot; ageMs is still published for the
        // ones that remain, so the web page is free to fade them on its own
        // terms - that presentation is the web UI's decision, not this one's.
        // (The WHOLE track, flags included - stub campaign B16, 0.99.78: an aircraft whose position the source carried forward stays for 180 s, here as on the map.)
        if (!cascade::core::trackPresentation(t.t).visible) { continue; }
        if (pluginIsPrivate(t.plugin)) { continue; }   // a private plugin's targets never reach the web page
        cascade::net::RadioStatus::Track w;
        w.id = t.t.id;
        w.label = t.t.label;
        w.plugin = t.plugin;
        w.latDeg = t.t.latDeg;
        w.lonDeg = t.t.lonDeg;
        w.altM = t.t.altM;
        w.courseDeg = t.t.courseDeg;
        w.speedMps = t.t.speedMps;
        w.ageMs = t.t.ageMs;
        w.kind = t.t.kind;
        w.flags = t.t.flags;
        // Enrichment from the track-info plugin, as the window handed it over (FrontEndFacts::trackFeed, pump move step P2):
        // the window asks the plugin's cache for every live target once a frame - which is what drives the lookups, the ask
        // being non-blocking, PENDING costing nothing and answers cached - and this pass only looks the answer up.
        if (extras != nullptr) { applyTrackFeedInfo(*extras, w); }
        s.tracks.push_back(std::move(w));
    }

    // The receiver plugins' decoded pictures (headers only; the pixels are served by the web server's own set). THE ENGINE'S OWN since stage
    // 5e (ServerHost's image feed polls the decoders and encodes the pictures): these are the headers of the set the server holds, published
    // after it - never ahead of the bitmap a page would fetch for the revision they name.
    if (const auto headers = servers_.images().headers(); headers != nullptr) {
        s.images.insert(s.images.end(), headers->begin(), headers->end());
    }

    s.basemap.attribution = frontEndFacts().basemap.attribution;   // handed over (OPEN 4)

    const std::vector<std::vector<cascade::gui::IndexedPreset>>& presets = fittedPresets();   // (kept: no module is called on the pass)
    std::size_t record = 0;
    for (const cascade::core::LoadedPlugin& p : pluginHost_.plugins()) {
        const std::size_t at = record++;
        cascade::net::RadioStatus::Plugin w;
        w.name = p.name;
        w.version = p.version;
        w.licence = p.licence;
        w.loaded = p.loaded;
        w.error = p.error;
        // Also the tune-grant key, and taken from the one place that computes
        // it so the two can never drift: the browser echoes this string back
        // to toggle the permission.
        w.fileName = cascade::core::PluginUi::tuneKey(p);
        // Keyed on the same file name, and read from the same durable list the
        // desktop row reads, so the browser cannot claim a stopped plugin is
        // running.
        w.stopped = pluginIsStopped(w.fileName);
        w.canRequestTune = (p.capabilities & CASCADE_CAP_HOST_CLIENT) != 0u;
        // Keyed on the module file (w.fileName), never on the display name:
        // the browser sends that same key back to toggle the grant, and a name
        // is the plugin's own to choose.
        w.tuneAllowed = std::find(pluginTuneAllowed_.begin(), pluginTuneAllowed_.end(),
                                  cascade::core::PluginUi::tuneKey(p)) !=
                        pluginTuneAllowed_.end();
        // Declared presets, from the SAME enumeration drawPluginPresets and
        // the preset bars use: capped, because a plugin is third-party code
        // and a list this long is not a menu, and each frequency positively
        // tested so a value that is not a frequency (NaN included) never
        // reaches the browser or, through it, a driver.
        for (const cascade::gui::IndexedPreset& ip : presets[at]) {
            const CascadePreset& ps = ip.preset;
            cascade::net::RadioStatus::Plugin::Preset wp;
            wp.label = cascade::gui::presetLabel(ps.label, p.name);
            wp.frequencyHz = ps.frequencyHz;
            wp.bandwidthHz = ps.bandwidthHz;
            wp.sampleRateHz = ps.sampleRateHz;
            w.presets.push_back(std::move(wp));
        }
        s.plugins.push_back(std::move(w));
    }

    s.catalogueStatus = catalogStatus_;
    s.catalogueError = catalogError_;
    s.installReport = installReport_;
    s.installError = installError_;
    for (int i = 0; i < static_cast<int>(catalog_.size()); ++i) {
        const cascade::core::PluginCatalogEntry& e = catalog_[static_cast<std::size_t>(i)];
        cascade::net::RadioStatus::CatalogEntry c;
        c.id = e.id;
        c.name = e.name;
        c.version = e.version;
        c.licence = e.licence;
        c.summary = e.summary;
        c.legalNotice = e.legalNotice;
        // THE COMPANION SHELF IS STILL LOOKED AT EVERY PASS (core/companion_state_cache.hpp): its worker reads the companion files again only while somebody
        // has looked in the last minute, and the install gate asked from here used to be that somebody. Without this look a companion fitted or removed outside
        // FoxSDR would go unnoticed after a quiet minute (tests/test_publish_cost.cpp, I). Memory only; the answer comes with the rebuild its change causes.
        if (e.companion.present && e.source.empty()) {
            cascade::core::companion::State seen{};
            (void)companionStates_.lookup(e.id, seen);
        }
        // THE SAME ANSWERS THE LISTS CARRY, from the rebuild that ran earlier in this pass (catalogInstalledListed_): this status is filled on every pass, and
        // asking both questions again here walked every fitted module twice a catalogue entry each time (lane E28).
        const std::size_t at = static_cast<std::size_t>(i);
        c.installed = at < catalogInstalledListed_.size() && catalogInstalledListed_[at] != 0u;
        // THE SAME predicate the desktop's Install button consults, asked as
        // "would this be installable if the notice were acknowledged" — so the
        // browser and the window can never disagree about what may be
        // installed, and the notice itself is still a separate, explicit act.
        if (at < catalogBlockedListed_.size()) { c.blockedReason = catalogBlockedListed_[at]; }
        // The browser is told what the install request would be told (0.99.74): a site's plugin is fitted from the desktop store only, so its
        // key is greyed with the same reason (and the request is refused with it: applyCommand's STORE_INSTALL).
        if (!e.source.empty()) { c.blockedReason = kSitePluginDesktopOnly; }
        s.catalogue.push_back(std::move(c));
    }

    // The tail of the decoder log. Bounded here rather than sending the whole
    // deque: this is a live readout, and the panel the desktop shows is a tail
    // too.
    {
        constexpr std::size_t kMaxWebDecoded = 60;
        const std::size_t total = decoderLog_.size();
        const std::size_t from = (total > kMaxWebDecoded) ? total - kMaxWebDecoded : 0;
        for (std::size_t i = from; i < total; ++i) {
            if (decoderLog_[i].privateData) { continue; }   // a private plugin's text never reaches the web page
            s.decoded.push_back({decoderLog_[i].plugin, decoderLog_[i].text});
        }
    }
    // RDS text; the RDS figures are in the PublishedState.
    s.rdsPs = rds.state.ps;
    s.rdsRadioText = rds.state.radioText;
}

void Engine::submitCommand(const FoxCommand& c) {
    cascade::core::cmd::QueuedCommand q;
    q.c = c;
    submitCommand(std::move(q));
}

void Engine::submitCommand(cascade::core::cmd::QueuedCommand q) {
    LocalCommand lc;
    lc.q = std::move(q);
    // The generation of the radio the command is addressed to (the first radio's for one that names none): the guard is per radio.
    lc.sourceGen = (lc.q.c.target >= 1u && lc.q.c.target != FOXAPI_TARGET_ALL_RADIOS && receiverLive(lc.q.c.target)) ? receiverSourceGen(lc.q.c.target)
                                                                                                                     : receivers_[0]->sourceGen_.load();
    {
        std::lock_guard<std::mutex> lk(localCommandsMutex_);
        localCommands_.push_back(std::move(lc));
    }
    // A SUBMIT WAKES THE CONTROL THREAD (pump move P4): with the pass on a thread of its own a command that waited for the next
    // period's pass would land up to one period late, which is the whole of the latency gate's allowance (the survey's 1.6 F). The
    // lock is not held: the pass that takes the wake finds the command in the queue because the push is done. A no-op with no
    // control thread (the pass is then the caller's frame).
    wakeControl();
}

void Engine::postToPass(std::function<void()> work) {
    if (!work) { return; }
    {
        std::lock_guard<std::mutex> lk(passWorkMutex_);
        passWork_.push_back(std::move(work));
    }
    wakeControl();
}

bool Engine::runOnPass(const std::function<void()>& work) {
    if (!work) { return true; }
    if (!controlThreadRunning() || controlStepped_.load() || onControlThread()) {
        work();
        return true;
    }
    // Free-running: posted, with a state the caller can cancel under the same lock the work runs under, so work that captures the
    // caller's locals can never run after the caller has left.
    struct Slot {
        std::mutex m;
        bool done = false;
        bool cancelled = false;
    };
    auto slot = std::make_shared<Slot>();
    postToPass([slot, &work] {
        std::lock_guard<std::mutex> lk(slot->m);
        if (slot->cancelled) { return; }
        work();
        slot->done = true;
    });
    while (true) {
        {
            std::lock_guard<std::mutex> lk(slot->m);
            if (slot->done) { return true; }
        }
        if (!runPassNow(std::chrono::milliseconds(2000))) {
            std::lock_guard<std::mutex> lk(slot->m);
            if (slot->done) { return true; }
            if (!controlThreadRunning()) {
                slot->cancelled = true;
                return false;
            }
        }
    }
}

void Engine::runPassWork() {
    std::vector<std::function<void()>> batch;
    {
        std::lock_guard<std::mutex> lk(passWorkMutex_);
        if (passWork_.empty()) { return; }
        batch.swap(passWork_);
    }
    for (const std::function<void()>& w : batch) {
        w();
        passWorkRan_.fetch_add(1);
    }
}

namespace {
// USER BUG A (2026-11-23): each manual gain write is one plain line in the diagnostics log ("source: gain LNA 16.3 dB"), at most one per 500 ms per stage, the last value of a burst winning
// (core/gain_write_log.hpp). One state for the process: the radio and the stage name are the key, and every engine thread that writes a gain shares it under its lock.
struct GainLogState {
    std::mutex mutex;
    cascade::core::GainWriteLog log;
};
GainLogState& gainLogState() {
    static GainLogState s;
    return s;
}
std::int64_t gainLogNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void noteGainWrite(const std::string& stage, double db, unsigned radio) {
    GainLogState& s = gainLogState();
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> lk(s.mutex);
        lines = s.log.note(stage, db, gainLogNowMs(), radio);
    }
    for (const std::string& l : lines) { cascade::core::diagLogf("%s", l.c_str()); }
}
void flushGainWrites() {
    GainLogState& s = gainLogState();
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> lk(s.mutex);
        if (!s.log.anyHeld()) { return; }
        lines = s.log.flush(gainLogNowMs());
    }
    for (const std::string& l : lines) { cascade::core::diagLogf("%s", l.c_str()); }
}
}  // namespace

void Engine::drainLocalCommands() {
    flushGainWrites();   // the last gain of a dragged slider reaches the log once its 500 ms gap has passed
    // TAKEN, THEN APPLIED: a command's own effects may queue more (none does
    // today); those wait for the next drain rather than extend this one. The
    // lock covers the swap only - a submit never waits for a command to be
    // applied.
    std::vector<LocalCommand> batch;
    {
        std::lock_guard<std::mutex> lk(localCommandsMutex_);
        if (localCommands_.empty()) { return; }
        batch.swap(localCommands_);
    }
    localCommandsTaken_ += batch.size();
    for (const LocalCommand& lc : batch) {
        // A radio command asked of a radio that has gone since (closed, or
        // replaced by one that opened in between - sourceGen_ moves with
        // every device_ change, including one made earlier in this batch) is
        // dropped: it was drawn for that radio, never for this one.
        {
            const std::uint32_t t = lc.q.c.target;
            const std::uint64_t gen = (t >= 1u && t != FOXAPI_TARGET_ALL_RADIOS && receiverLive(t)) ? receiverSourceGen(t) : receivers_[0]->sourceGen_.load();
            if (lc.sourceGen != gen && isDeviceScoped(lc.q.c.op)) { continue; }
        }
        const TxDialCommand dial = transmitDialBeforeCommand(lc.q.c);   // (lane E20B: the window's own queue is the person's hand)
        commandFromWindow_ = true;
        const FoxCommandResult done = applyCommand(lc.q.c, lc.q.longText);
        commandFromWindow_ = false;
        transmitDialAfterCommand(lc.q.c, lc.q.c.target >= 1u && lc.q.c.target != FOXAPI_TARGET_ALL_RADIOS ? lc.q.c.target : 1u, dial,
                                 done.status == FOXAPI_OK || done.status == FOXAPI_NO_CHANGE);
    }
}

// What follows a gain write the radio accepted (at once, or when a slow radio answers).
void Engine::finishGainWrite(const std::string& text, double asked, FoxCommandResult& res) {
    // A GAIN WRITTEN WHILE AUTOMATIC GAIN IS ON ENDS IT FOR THE SESSION (user bug A, owner's decision 2026-11-23): where the driver left automatic mode with the write (the RTL-SDR's
    // setGainDb does, for the aggregate and for every stage; so do rtl_tcp's and the Pluto's: this applies to every radio whose driver reports leaving automatic mode), the engine's own
    // flag, and so the control on screen, follow it. The user's REMEMBERED automatic-gain setting is NOT changed - the next start, and the next open of this radio, come back as the user
    // saved it - and neither is the radio's remembered manual gain (a figure somebody else chose is not the user's). The windows disable their gain sliders under automatic gain, so a write
    // that gets here is software's (a plugin with the radio-settings grant, the web remote, a script); the origin is not known at this point, so the line says "a control request".
    // An Airspy's two switches are its own (the readback below is their authority).
    bool endedAutoForSession = false;
    if (rx().deviceAgc_ && asAirspyDevice() == nullptr && !rx().device_->autoGain()) {
        rx().deviceAgc_ = false;
        manualGainsBeforeAgc_.clear();
        endedAutoForSession = true;
        cascade::core::diagLogf("source: automatic gain switched off for this session by a gain setting from a control request");
    }
    noteGainWrite(text, rx().device_->gainDb(text), static_cast<unsigned>(scopedSlot()));
    // THE READBACK, not the request: every one of these radios
    // quantises, and a slider left on the request would be a lie.
    for (std::size_t i = 0; i < rx().deviceGainNames_.size(); ++i) {
        if (rx().deviceGainNames_[i] == text && i < rx().deviceGainsDb_.size()) {
            rx().deviceGainsDb_[i] = static_cast<float>(rx().device_->gainDb(text));
            res.applied[0] = floatAsDecimal(rx().deviceGainsDb_[i]);
            // A gain somebody chose is remembered for this radio (0.99.75; not an Airspy's, not under auto gain, not one that ended automatic gain for the session only).
            if (!endedAutoForSession) { rememberManualGain(i); }
        }
    }
    if (res.applied[0] != asked) { res.flags |= FOXAPI_RESULT_CLAMPED; }
    // AN AIRSPY's gain list is its MODE's, and a name from another
    // mode switches to it - so the list itself may have changed, and
    // the memory with it.
    if (cascade::gui::asAirspy(rx().device_) != nullptr) {
        refreshDeviceGainMirrors();
        airspyRememberOpen();
    }
}

FoxCommandResult Engine::applyCommand(const FoxCommand& c, const std::string& longText) {
    namespace cmd = cascade::core::cmd;
    FoxCommandResult res = commandResultFor(c);
    // A refusal changes NOTHING and says why (the API's rule 2).
    const auto refuse = [&res](std::int32_t status, const char* why) {
        res.status = status;
        res.flags |= FOXAPI_RESULT_REFUSED;
        std::snprintf(res.message, sizeof(res.message), "%s", why);
        return res;
    };
    // NaN and infinity never reach a setter from any client: every numeric
    // slot an op does not use is zero, so all four are checked. Ranges stay
    // where they were enforced before stage 1 (the web and CAT parsers, the
    // plugin host API, the widgets' own spans) - see docs/engine-stage1.md.
    for (const double v : c.num) {
        if (!std::isfinite(v)) { return refuse(FOXAPI_BAD_ARGUMENT, "not a finite number"); }
    }
    // THE RADIO THE COMMAND IS FOR (multi-radio stage 3, engine/radio_scope.hpp): an op that addresses one radio, sent with a target that names no radio
    // the engine has, is refused NO_DEVICE here, for every way a command arrives (the API host has already said so at the submit, with the sender's own
    // focus; a local command has none, so it is the first radio's). Only slot 0 carries a receiver until RADIO_ADD (stage 4), and every handler below acts on it.
    // STAGE 4: the radio is the one the sender's focus names (commandFocus_, set by the API host for the length of the apply; 1 for a command with no
    // session), or - for a call made from inside another radio's work (the scanner's tune of the radio it is bound to) - the radio that work is on. The
    // handlers below then run under a RadioWork for that slot, so every rx() in them and in everything they call is that radio's. A target of ALL radios
    // (RUN alone) is applied to each radio there is, in order, each as the command it would be with that number as its target.
    RadioPick pick;
    {
        const std::uint32_t focus = tlsScopeEngine_ == this ? static_cast<std::uint32_t>(tlsScopeSlot_) + 1u : commandFocus_;
        pick = pickRadio(c.op, c.target, focus, [this](std::uint32_t n) { return receiverLive(n); });
        if (pick.status == FOXAPI_NO_DEVICE) { return refuse(FOXAPI_NO_DEVICE, "there is no radio with that number"); }
        if (pick.status != FOXAPI_OK) { return refuse(pick.status, "a target of all radios is for RUN alone"); }
    }
    if (pick.radio == FOXAPI_TARGET_ALL_RADIOS) {
        FoxCommandResult all = res;
        for (std::uint32_t n = 1; n <= kMaxReceivers; ++n) {
            if (!receiverLive(n)) { continue; }
            FoxCommand one = c;
            one.target = n;
            all = applyCommand(one, longText);
        }
        return all;
    }
    // THE AIRBAND TOOLS WORK ON THE RADIO THE USER HAS SELECTED (0.99.121, lane AB1): LISTEN goes to the sender's selected radio (FOXAPP_OP_AIRBAND is radio-scoped);
    // every other Airband action - and a channel's own settings - goes to the radio the one monitor is on, whichever radio is selected by then.
    std::size_t workSlot = isRadioScopedOp(c.op) ? static_cast<std::size_t>(pick.radio) - 1u : scopedSlot();
    if (c.op == FOXAPP_OP_AIRBAND || c.op == FOXAPP_OP_AIRBAND_CHANNEL) { workSlot = airbandCommandSlot(c, workSlot); }
    RadioWork radioWork(*this, workSlot);
    const bool on = c.ival[0] != 0;
    const std::string text = cmd::textOf(c, longText);
    // THE FREQUENCY LOCK (FOXAPP_OP_RADIO_LOCK): a tuning command aimed at a locked radio is refused whoever sent it - the window, a plugin, the web page, CAT.
    if (rx().tuneLocked_ && isTuningCommandOfLock(c)) { return refuse(FOXAPI_DENIED, "this radio's frequency is locked"); }
    // ANY OTHER TUNING COMMAND TAKES THE FREQUENCY BACK from the AI assistant, even one to the same figure (lane E20). The assistant's own tune comes through
    // here too, and is recorded again after it (engine/s4b_servers.cpp, noteAssistantTune).
    if (isTuningCommandOfLock(c) || c.op == FOXAPI_OP_TX_SET_FREQUENCY) { assistantTune_.valid = false; }
    // WHOSE SCAN IS RUNNING (lane E20B): every start is counted, so a scan an outside program started stops being theirs the moment anybody starts one again.
    if ((c.op == FOXAPI_OP_SCANNER_RUN && c.ival[0] != 0) || (c.op == FOXAPP_OP_SCANNER_LIST && c.ival[0] == 2)) { ++scanStartCount_; }
    // wire-a begin: settings a take that is open has frozen (core/record_lock.hpp)
    {
        std::string lockWhy;
        if (WireA::of(*this).recordGuard(c, lockWhy)) { return refuse(FOXAPI_DENIED, lockWhy.c_str()); }
    }
    // wire-a end
    // A HAND ON THE TUNE LETS THE WAY BACK GO (engine_retune_offer.cpp): this radio's only - another radio's tune is not this one's.
    if (retuneOffer_.have && retuneOffer_.slot == scopedSlot() && isHandTuneCommand(c)) { forgetRetuneOffer(); }
    // wire-a begin: every op of 0x8800-0x88FF is the tuning / recording / display wiring lane's (engine/wire_a*.cpp)
    if (c.op >= FOXAPP_OP_WIRE_A_FIRST && c.op <= FOXAPP_OP_WIRE_A_LAST) { return WireA::of(*this).apply(c, text, res); }
    // wire-a end

    // sessions (RB1): 0x8C00-0x8C0F (engine_session.cpp)
    if ((c.op & 0xFFF0u) == 0x8C00u) { return applySession(c, text, res); }
    // wire-c begin: the whole block 0x8A00-0x8AFF is wiring lane C's (engine_wire_c.cpp)
    if ((c.op & 0xFF00u) == 0x8A00u) {
        std::string why;
        const std::int32_t st = applyWireC(c, text, res, why);
        if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
        return res;
    }
    // wire-c end
    switch (c.op) {
        // --- the radios (multi-radio stage 4; engine_radios.cpp) ---------------
        case FOXAPI_OP_RADIO_ADD:
            if (!text.empty()) { ++sourcePicks_; }
            return radioAddOp(c, text, res);
        case FOXAPI_OP_RADIO_REMOVE:
            return radioRemoveOp(c, res);
        case FOXAPI_OP_RADIO_AUDIO:
            return radioAudioOp(c, res);
        case FOXAPI_OP_RADIO_SOLO:
            return radioSoloOp(c, res);
        case FOXAPI_OP_PLUGIN_RADIO:
            return pluginRadioOp(c, text, res);
        // --- the receiver ----------------------------------------------------
        case FOXAPI_OP_RUN:
            // The dome, the Start/Stop key, the scope's POWER, the web remote
            // and a plugin all stop through stopReceiver - recordings first
            // (0.99.36) - and start through startReceiver.
            if (on) {
                testFault_.clear();  // a fault latches until the next start (API.md 6.1)
                startReceiver();
            } else {
                // THE KEY NEVER SURVIVES A STOP (API 0.2): whoever asked -
                // the dome, a key binding, a browser, a remote session - a
                // stop opens any key and marks a latch's principal.
                // (The transmitter follows the first radio's device until the screen says otherwise: another radio's stop is not the key's end.)
                if (scopedSlot() == transmitRadioSlot()) { api_->endKeyFromEngine("the receiver was stopped"); }
                // THE TEST SEAM OF FOXSDR_HOLD_AUDIO_LOCK, taken HERE so that the stop below runs while the audio mutex is held - for a control
                // request's stop only (the web remote's and a plugin's), as it always was.
                if (!commandFromWindow_ && holdAudioLockMs_ > 0 && !holdAudioLockDone_ && rx().pipeline_.running()) { holdAudioLockForTest(); }
                stopReceiver(commandFromWindow_ ? "the window (the STOP dome, the Start/Stop key or the scope's POWER key)"
                                                : "a control request (the web remote or a plugin)");
            }
            res.applied[0] = rx().pipeline_.running() ? 1.0 : 0.0;
            return res;
        case FOXAPP_OP_SET_RECORD_NAME: {
            std::string why;
            const std::int32_t st = applyRecordNameOp(c, text, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }
        case FOXAPP_OP_FILE_SEEK: {
            cascade::source::IqFileSource* file = dynamic_cast<cascade::source::IqFileSource*>(&rx().pipeline_.rawSource());
            if (file == nullptr || file->totalFrames() == 0) { return refuse(FOXAPI_UNSUPPORTED, "this radio is not playing an I/Q file"); }
            const double rate = file->sampleRateHz();
            const double lengthSec = static_cast<double>(file->totalFrames()) / rate;
            double sec = c.num[0];
            if (c.ival[0] == 1) { sec *= lengthSec; }
            if (!std::isfinite(sec) || sec < 0.0 || sec >= lengthSec) { return refuse(FOXAPI_OUT_OF_RANGE, "the place is inside the recording"); }
            if (!file->seekFrame(static_cast<std::uint64_t>(std::llround(sec * rate)))) { return refuse(FOXAPI_OUT_OF_RANGE, "the place is inside the recording"); }
            res.applied[0] = sec;
            return res;
        }
        case FOXAPP_OP_FILE_LOOP: {
            cascade::source::IqFileSource* file = dynamic_cast<cascade::source::IqFileSource*>(&rx().pipeline_.rawSource());
            if (file == nullptr || file->totalFrames() == 0) { return refuse(FOXAPI_UNSUPPORTED, "this radio is not playing an I/Q file"); }
            if (c.ival[0] == 0) {
                file->clearLoop();
                return res;
            }
            const double rate = file->sampleRateHz();
            const double a = c.num[0], b = c.num[1];
            if (!std::isfinite(a) || !std::isfinite(b) || a < 0.0 || !(a < b) || !file->setLoopFrames(static_cast<std::uint64_t>(std::llround(a * rate)), static_cast<std::uint64_t>(std::llround(b * rate)))) {
                return refuse(FOXAPI_OUT_OF_RANGE, "the loop runs from a start to a later end, both inside the recording");
            }
            res.applied[0] = a;
            res.applied[1] = b;
            return res;
        }
        case FOXAPP_OP_SET_STEREO_SYSTEM:
            if (c.ival[0] < 0 || c.ival[0] > 2) { return refuse(FOXAPI_OUT_OF_RANGE, "the stereo system is 0 automatic, 1 pilot tone or 2 OIRT"); }
            if (rx().stereoSystem_ == static_cast<int>(c.ival[0])) { return refuse(FOXAPI_NO_CHANGE, "the stereo system is that already"); }
            rx().stereoSystem_ = static_cast<int>(c.ival[0]);
            pollStereoSystem();
            ++stereoSystemVersion_;
            res.applied[0] = static_cast<double>(rx().stereoSystem_);
            return res;
        case FOXAPP_OP_RADIO_LOCK:
            if (rx().tuneLocked_ == on) { return refuse(FOXAPI_NO_CHANGE, on ? "the frequency is locked already" : "the frequency is not locked"); }
            rx().tuneLocked_ = on;
            ++radioLockVersion_;
            res.applied[0] = on ? 1.0 : 0.0;
            return res;
        case FOXAPI_OP_SET_CENTRE:
            // The GUI's own absolute-tune path, so the RDS/stereo decoders are
            // told to forget the old station.
            retuneSourceHz(c.num[0]);
            res.applied[0] = askedCentreHz();
            return res;
        case FOXAPI_OP_SET_FREQUENCY: {
            // The counter's rule: the VFO offset kept, the centre follows. A
            // landing in another band of the plan takes that band's mode first
            // (followBandModeOnTune reads the band being LEFT, so it goes
            // before the tune). A mode that moved with it can be taken back
            // (engine_retune_offer.cpp), to where the radio was before this tune.
            // (ival[1] says where a window took the figure from, for the radio report of a tune the radio refuses as out of range: core/app_commands.hpp)
            const rre::SettingFromScope from(c.ival[1] == FOXAPP_TUNE_FROM_TYPED       ? rre::SettingFrom::Typed
                                             : c.ival[1] == FOXAPP_TUNE_FROM_BAND_LIST ? rre::SettingFrom::BandList
                                             : c.ival[1] == FOXAPP_TUNE_FROM_BOOKMARK  ? rre::SettingFrom::Bookmark
                                                                                       : rre::SettingFrom::Unsaid);
            const TunedState before = tunedStateNow();
            const std::string band = followBandModeOnTune(c.num[0]);
            tuneAbsoluteHz(c.num[0]);
            if (!band.empty()) { noteAutoRetune(before, band); }
            res.applied[0] = currentAbsoluteHz();
            return res;
        }
        case FOXAPI_OP_SET_VFO_OFFSET: {
            // Clamped against the LIVE rate: the whole band stays inside the
            // baseband (the web remote, a plugin and a spectrum drag).
            const double off = radioIsKiwi() ? 0.0   // (a KiwiSDR radio's offset stays 0: the receiver tunes itself)
                                             : cascade::gui::vfoOffsetInsideSpan(c.num[0], rx().pipeline_.inputRateHz(), rx().vfoBandwidthHz_);
            rx().pipeline_.setVfoOffsetHz(off);
            rx().vfoOffsetKhz_ = static_cast<float>(off / 1000.0);
            if (off != c.num[0]) { res.flags |= FOXAPI_RESULT_CLAMPED; }
            res.applied[0] = off;
            return res;
        }
        case FOXAPP_OP_SET_VFO_OFFSET_FREE:
            // The rail's VFO slider: its own +/-500 kHz span, never clamped to
            // the band (a divergence from SET_VFO_OFFSET kept as it was - see
            // docs/engine-stage1.md).
            rx().vfoOffsetKhz_ = radioIsKiwi() ? 0.0f : static_cast<float>(c.num[0] / 1000.0);
            rx().pipeline_.setVfoOffsetHz(1000.0 * static_cast<double>(rx().vfoOffsetKhz_));
            res.applied[0] = rx().pipeline_.vfoOffsetHz();
            return res;
        case FOXAPP_OP_VFO_TO_ABSOLUTE: {
            // Click-to-tune on the spectrum or the waterfall: the snap is to
            // the mode in force WHEN APPLIED, the offset against the centre
            // in force when applied. A click into another band takes that
            // band's mode (the tester's path after panning the waterfall by
            // hand, 2026-11-09) - before the snap, so the raster is the new
            // mode's.
            const TunedState before = tunedStateNow();
            const std::string band = followBandModeOnTune(c.num[0]);
            setVfoToAbsoluteHz(c.num[0], on);
            if (!band.empty()) { noteAutoRetune(before, band); }
            res.applied[0] = rx().pipeline_.vfoOffsetHz();
            return res;
        }
        case FOXAPI_OP_STEP_TUNE: {
            // The counter's wheel and switches, TUNE UP/DN and the tuning
            // keys: from where the receiver IS when this is applied, floored
            // at 0 Hz and at the counter's own floor (core::minTunedAirHz).
            if (c.ival[0] == 0) { return refuse(FOXAPI_OUT_OF_RANGE, "a step of zero steps"); }
            const double hz = std::max(0.0, currentAbsoluteHz());
            const double minTunedHz =
                cascade::core::minTunedAirHz(rx().pipeline_.converter(), rx().pipeline_.vfoOffsetHz());
            const double next = std::max(
                minTunedHz, std::max(0.0, hz + static_cast<double>(c.ival[0]) * c.num[0]));
            tuneAbsoluteHz(next);
            res.applied[0] = currentAbsoluteHz();
            return res;
        }
        case FOXAPI_OP_SET_MODE: {
            // FOXAPI_DEMOD_* is the mode keys' order, 1-based. The keys'
            // setModeIndex, so every client moves the bandwidth to the mode's
            // default and logs the change the same way.
            if (c.ival[0] < 1 || c.ival[0] > 8) { return refuse(FOXAPI_OUT_OF_RANGE, "no such mode"); }
            const TunedState before = tunedStateNow();
            setModeIndex(static_cast<int>(c.ival[0] - 1));
            noteAutoRetune(before, kModeNames[rx().modeIndex_]);   // (the mode took its own passband with it: there is a way back)
            res.applied[0] = static_cast<double>(rx().modeIndex_ + 1);
            res.applied[1] = rx().vfoBandwidthHz_;
            return res;
        }
        case FOXAPI_OP_SET_BANDWIDTH: {
            // [3 kHz, 90% of the channel rate]; -1 for a width the steps do
            // not carry, so the combo letters the real figure and ticks none.
            const double bwHi = kVfoBwMaxChanFrac * rx().pipeline_.channelRateHz();
            const double bwBefore = rx().vfoBandwidthHz_;
            rx().vfoBandwidthHz_ = std::max(kVfoBwMinHz, std::min(c.num[0], bwHi));
            applyChannelBandwidth();
            rx().bandwidthIndex_ = bandwidthStepIndex(rx().vfoBandwidthHz_);
            if (rx().vfoBandwidthHz_ != bwBefore) { logBandwidthChange("remote request"); }
            if (rx().vfoBandwidthHz_ != c.num[0]) { res.flags |= FOXAPI_RESULT_CLAMPED; }
            if (c.ival[0] != FOXAPP_BANDWIDTH_RECALLED) { rememberHandPassband(); }
            res.applied[0] = rx().vfoBandwidthHz_;
            return res;
        }
        case FOXAPP_OP_SET_BANDWIDTH_STEP:
            // The rail's combo: one of the steps, exactly, never clamped.
            if (c.ival[0] < 0 || c.ival[0] >= kBwCount) {
                return refuse(FOXAPI_OUT_OF_RANGE, "no such bandwidth step");
            }
            setBandwidthIndex(static_cast<int>(c.ival[0]));
            rememberHandPassband();
            res.applied[0] = rx().vfoBandwidthHz_;
            return res;
        case FOXAPP_OP_BANDWIDTH_DRAG_END:
            // The drag has SETTLED (the window sends this when the mouse is let go): one line for the width it ended on, if it moved it.
            if (rx().vfoBandwidthDragged_) {
                rx().vfoBandwidthDragged_ = false;
                logBandwidthChange("dragged on the spectrum");
            }
            return res;
        case FOXAPP_OP_SET_BANDWIDTH_DRAG: {
            // A band edge dragged on the spectrum: clamped like SET_BANDWIDTH,
            // but the combo's step is left where it was (as it always was).
            const double bwHi = kVfoBwMaxChanFrac * rx().pipeline_.channelRateHz();
            const double dragBefore = rx().vfoBandwidthHz_;
            rx().vfoBandwidthHz_ = std::max(kVfoBwMinHz, std::min(c.num[0], bwHi));
            applyChannelBandwidth();
            if (rx().vfoBandwidthHz_ != dragBefore) { rx().vfoBandwidthDragged_ = true; }   // logged once, when the drag settles (BANDWIDTH_DRAG_END)
            rememberHandPassband();
            if (rx().vfoBandwidthHz_ != c.num[0]) { res.flags |= FOXAPI_RESULT_CLAMPED; }
            res.applied[0] = rx().vfoBandwidthHz_;
            return res;
        }
        case FOXAPI_OP_SET_SQUELCH:
            rx().squelchDb_ = static_cast<float>(c.num[0]);
            rx().pipeline_.setSquelchDb(rx().squelchDb_);
            // A HAND ON THE THRESHOLD IS A MANUAL CHOICE (stub campaign B12): the top bar's dial, the Radio section's slider, the keys, a web page - they all
            // send this op - and AUTOMATIC squelch goes off. (AUTOMATIC's own writes are not this op.)
            squelchAutoOff("a hand set the threshold");
            res.applied[0] = rx().squelchDb_;
            return res;
        case FOXAPI_OP_SET_VOLUME:
            rx().volume_ = static_cast<float>(c.num[0]);
            rx().pipeline_.audio().setVolume(rx().volume_);
            res.applied[0] = rx().volume_;
            return res;
        case FOXAPI_OP_SET_MUTED:
            // The user's own mute (the MUTE key's flag); updateAudioMute
            // applies it with the rest of the mute policy.
            rx().userMuted_ = on;
            res.applied[0] = rx().userMuted_ ? 1.0 : 0.0;
            return res;
        case FOXAPI_OP_SET_DEEMPHASIS:
            if (c.ival[0] < 0 || c.ival[0] >= kDeemphCount) {
                return refuse(FOXAPI_OUT_OF_RANGE, "no such de-emphasis");
            }
            rx().deemphIndex_ = static_cast<int>(c.ival[0]);
            rx().pipeline_.setDeemphasisUs(kDeemphUs[rx().deemphIndex_]);
            res.applied[0] = rx().deemphIndex_;
            return res;
        case FOXAPI_OP_SET_STEREO:
            rx().stereoEnabled_ = on;
            rx().pipeline_.setStereoEnabled(rx().stereoEnabled_);
            return res;
        case FOXAPI_OP_SET_BAND_FOLLOW:
            // The Radio section's "Follow the band plan's mode when retuning"
            // (both windows). Read back as fact.bandPlan.followMode, which is
            // in the lists' fingerprint, so the checkbox follows on the next
            // publish.
            bandModeFollow_ = on;
            return res;
        case FOXAPI_OP_SET_NR:
            rx().nrEnabled_ = on;
            rx().pipeline_.setNoiseReductionEnabled(rx().nrEnabled_);
            if (c.ival[1] == 1) {
                rx().nrStrength_ = static_cast<float>(c.num[0]);
                rx().pipeline_.setNoiseReductionStrength(rx().nrStrength_);
            }
            res.applied[0] = rx().nrStrength_;
            return res;
        case FOXAPI_OP_SET_AGC: {
            // RECEIVER-SCOPED (radio_scope.hpp): the receiver the command names (applyCommand's RadioWork has selected it: rx()), and its state in the Receiver struct (no Engine alias).
            if (c.ival[0] < 0 || c.ival[0] > static_cast<long long>(FOXAPI_AGC_OFF)) { return refuse(FOXAPI_OUT_OF_RANGE, "no such AGC mode"); }
            Receiver& rxs = rx();
            // THE MODE FIRST, THE FIXED GAIN AFTER IT: entering Off freezes the gain the loop held, which a fixed gain set earlier would not survive.
            rxs.agcMode_ = static_cast<int>(c.ival[0]);
            rxs.pipeline_.setAgcMode(static_cast<cascade::dsp::Agc::Mode>(rxs.agcMode_));
            if (c.ival[1] == 1) {
                float db = static_cast<float>(c.num[0]);
                if (db < cascade::dsp::Agc::kFixedGainMinDb) { db = cascade::dsp::Agc::kFixedGainMinDb; res.flags |= FOXAPI_RESULT_CLAMPED; }
                if (db > cascade::dsp::Agc::kFixedGainMaxDb) { db = cascade::dsp::Agc::kFixedGainMaxDb; res.flags |= FOXAPI_RESULT_CLAMPED; }
                rxs.agcFixedGainDb_ = db;
                rxs.pipeline_.setAgcFixedGain(db);
            }
            res.applied[0] = floatAsDecimal(agcFixedGainShown(rxs));
            return res;
        }
        case FOXAPI_OP_SET_NB: {
            Receiver& rxs = rx();
            rxs.nbEnabled_ = on;
            rxs.pipeline_.setNoiseBlankerEnabled(rxs.nbEnabled_);
            if (c.ival[1] == 1) {
                float db = static_cast<float>(c.num[0]);
                if (db < cascade::dsp::NoiseBlanker::kMinThresholdDb) { db = cascade::dsp::NoiseBlanker::kMinThresholdDb; res.flags |= FOXAPI_RESULT_CLAMPED; }
                if (db > cascade::dsp::NoiseBlanker::kMaxThresholdDb) { db = cascade::dsp::NoiseBlanker::kMaxThresholdDb; res.flags |= FOXAPI_RESULT_CLAMPED; }
                rxs.nbThresholdDb_ = db;
                rxs.pipeline_.setNoiseBlankerThresholdDb(db);
            }
            res.applied[0] = floatAsDecimal(rxs.nbThresholdDb_);
            return res;
        }
        case FOXAPI_OP_SET_TONE_SQUELCH: {
            Receiver& rxs = rx();
            namespace tone = cascade::dsp::tone;
            if (c.ival[0] < 0 || c.ival[0] > static_cast<long long>(FOXAPI_TONE_DCS)) { return refuse(FOXAPI_OUT_OF_RANGE, "no such tone squelch"); }
            // The values come with the op (ival[1] = 1) or are the radio's last choice.
            double hz = rxs.toneHz_;
            int code = rxs.toneCode_;
            int pol = rxs.tonePol_;
            if (c.ival[1] == 1) {
                hz = c.num[0];
                code = static_cast<int>(std::llround(c.num[1]));
                pol = static_cast<int>(std::llround(c.num[2]));
                if (!tone::validCtcssHz(hz)) { return refuse(FOXAPI_OUT_OF_RANGE, "that is not one of the 50 CTCSS tones"); }
                if (!tone::validDcsDigits(code)) { return refuse(FOXAPI_OUT_OF_RANGE, "that is not one of the 83 standard DCS codes"); }
                if (!tone::validPolarity(pol)) { return refuse(FOXAPI_OUT_OF_RANGE, "a DCS polarity is any, normal or inverted"); }
            }
            const int kind = static_cast<int>(c.ival[0]);
            if (!rxs.pipeline_.setToneSquelch(kind, hz, code, pol)) { return refuse(FOXAPI_OUT_OF_RANGE, "that tone squelch is not one the detectors know"); }
            rxs.toneKind_ = kind;
            rxs.toneHz_ = hz;
            rxs.toneCode_ = code;
            rxs.tonePol_ = pol;
            res.applied[0] = kind == tone::kCtcss ? hz : static_cast<double>(code);
            return res;
        }
        case FOXAPI_OP_SET_EQ_BAND: {
            Receiver& rxs = rx();
            if (c.ival[0] < 0 || c.ival[0] > 7) { return refuse(FOXAPI_OUT_OF_RANGE, "an equaliser band is 0 to 7"); }
            double db = c.num[0];
            if (!std::isfinite(db)) { return refuse(FOXAPI_OUT_OF_RANGE, "that gain is not a number"); }
            if (db < -12.0) { db = -12.0; res.flags |= FOXAPI_RESULT_CLAMPED; }
            if (db > 12.0) { db = 12.0; res.flags |= FOXAPI_RESULT_CLAMPED; }
            if (!rxs.pipeline_.setEqBand(static_cast<int>(c.ival[0]), db)) { return refuse(FOXAPI_OUT_OF_RANGE, "that equaliser setting is not one the audio chain takes"); }
            rxs.eqDb_[static_cast<std::size_t>(c.ival[0])] = db;
            res.applied[0] = db;
            return res;
        }
        case FOXAPI_OP_SET_AUDIO_FILTERS: {
            Receiver& rxs = rx();
            if (!rxs.pipeline_.setAudioFilters(static_cast<int>(c.ival[0]), static_cast<int>(c.ival[1]))) {
                return refuse(FOXAPI_OUT_OF_RANGE, "the high-pass is off, 100 or 300 Hz and the low-pass off, 2400, 3000 or 6000 Hz");
            }
            rxs.audioHpHz_ = static_cast<int>(c.ival[0]);
            rxs.audioLpHz_ = static_cast<int>(c.ival[1]);
            return res;
        }
        case FOXAPI_OP_SET_NOISE_SQUELCH: {
            Receiver& rxs = rx();
            double thr = rxs.noiseSquelchThresholdDb_, tail = rxs.noiseSquelchTailMs_;
            if (c.ival[1] == 1) {
                thr = c.num[0];
                tail = c.num[1];
            }
            if (!rxs.pipeline_.setNoiseSquelch(on, thr, tail)) { return refuse(FOXAPI_OUT_OF_RANGE, "the noise squelch threshold is -90 to 0 dB and its tail 0 to 2000 ms"); }
            rxs.noiseSquelchOn_ = on;
            rxs.noiseSquelchThresholdDb_ = thr;
            rxs.noiseSquelchTailMs_ = tail;
            res.applied[0] = thr;
            res.applied[1] = tail;
            return res;
        }
        case FOXAPI_OP_SET_SPECTRUM: {
            Receiver& rxs = rx();
            if (!rxs.pipeline_.setSpectrum(static_cast<std::size_t>(c.ival[0]), static_cast<int>(c.ival[1]), c.num[0])) {
                return refuse(FOXAPI_OUT_OF_RANGE, "the spectrum FFT size is a power of two from 1024 to 131072, the window 0 to 4 and the frame rate 0 (automatic) or 1 to 120 a second");
            }
            rxs.spectrumFft_ = static_cast<int>(c.ival[0]);
            rxs.spectrumWindow_ = static_cast<int>(c.ival[1]);
            rxs.spectrumFps_ = c.num[0];
            res.applied[0] = static_cast<double>(c.ival[0]);
            res.applied[1] = c.num[0];
            return res;
        }
        case FOXAPI_OP_SET_IQ_CORRECT: {
            Receiver& rxs = rx();
            if (!rxs.pipeline_.setIqCorrection(static_cast<int>(c.ival[0]))) { return refuse(FOXAPI_OUT_OF_RANGE, "the I/Q correction is a sum of 1 (DC removal), 2 (balance) and 4 (swap I and Q)"); }
            rxs.iqCorrect_ = static_cast<int>(c.ival[0]);
            res.applied[0] = static_cast<double>(c.ival[0]);
            return res;
        }
        case FOXAPI_OP_SET_AFC: {
            Receiver& rxs = rx();
            double pull = rxs.afcPullInHz_;
            if (c.ival[1] == 1) { pull = c.num[0]; }
            if (!rxs.pipeline_.setAfc(on, pull)) { return refuse(FOXAPI_OUT_OF_RANGE, "the AFC pull-in range is 50 to 20000 Hz"); }
            rxs.afcOn_ = on;
            rxs.afcPullInHz_ = pull;
            res.applied[0] = pull;
            return res;
        }
        case FOXAPI_OP_SET_CW_PEAK: {
            Receiver& rxs = rx();
            double width = rxs.cwPeakWidthHz_, boost = rxs.cwPeakBoostDb_;
            if (c.ival[1] == 1) {
                width = c.num[0];
                boost = c.num[1];
            }
            if (!rxs.pipeline_.setCwPeak(on, width, boost)) { return refuse(FOXAPI_OUT_OF_RANGE, "the CW peak filter is 30 to 500 Hz wide and boosts 0 to 24 dB"); }
            rxs.cwPeakOn_ = on;
            rxs.cwPeakWidthHz_ = width;
            rxs.cwPeakBoostDb_ = boost;
            res.applied[0] = width;
            res.applied[1] = boost;
            return res;
        }
        case FOXAPP_OP_SET_PASSBAND: {   // screen lane S1, G1-35 and G1-34: the edges of the channel filter set apart, and the band shifted
            Receiver& rxs = rx();
            double lo = rxs.passbandLowHz_, hi = rxs.passbandHighHz_, shift = rxs.passbandShiftHz_;
            if (c.ival[1] == 1) {
                lo = c.num[0];
                hi = c.num[1];
                shift = c.num[2];
            }
            if (on == rxs.passbandOn_ && lo == rxs.passbandLowHz_ && hi == rxs.passbandHighHz_ && shift == rxs.passbandShiftHz_) { return refuse(FOXAPI_NO_CHANGE, "the passband is so already"); }
            if (!rxs.pipeline_.setPassband(on, lo, hi, shift)) { return refuse(FOXAPI_OUT_OF_RANGE, "the passband's cuts are 0 to 24000 Hz and its shift -6000 to +6000 Hz"); }
            rxs.passbandOn_ = on;
            rxs.passbandLowHz_ = lo;
            rxs.passbandHighHz_ = hi;
            rxs.passbandShiftHz_ = shift;
            res.applied[0] = lo;
            res.applied[1] = hi;
            return res;
        }
        case FOXAPP_OP_SET_AM_DETECTOR: {   // screen lane S1, G1-19: the envelope detector, or a synchronous one on both sidebands, the upper or the lower
            Receiver& rxs = rx();
            if (c.ival[0] < 0 || c.ival[0] > 3) { return refuse(FOXAPI_OUT_OF_RANGE, "the AM detector is 0 envelope, 1 synchronous (both sidebands), 2 synchronous upper sideband or 3 synchronous lower sideband"); }
            if (static_cast<int>(c.ival[0]) == rxs.amDetector_) { return refuse(FOXAPI_NO_CHANGE, "the AM detector is so already"); }
            if (!rxs.pipeline_.setAmDetector(static_cast<int>(c.ival[0]))) { return refuse(FOXAPI_OUT_OF_RANGE, "that AM detector is not one the receiver has"); }
            rxs.amDetector_ = static_cast<int>(c.ival[0]);
            res.applied[0] = static_cast<double>(rxs.amDetector_);
            return res;
        }
        case FOXAPI_OP_SET_STEREO_PLACE: {
            Receiver& rxs = rx();
            if (!rxs.pipeline_.setStereoPlace(static_cast<int>(c.ival[0]), c.num[0])) {
                return refuse(FOXAPI_OUT_OF_RANGE, "stereo placement is 0 off, 1 pan (-1 to 1), 2 pseudo-stereo (0 to 1) or 3 binaural (-90 to 90 degrees)");
            }
            rxs.stereoPlaceMode_ = static_cast<int>(c.ival[0]);
            rxs.stereoPlaceValue_ = c.num[0];
            res.applied[0] = c.num[0];
            return res;
        }
        case FOXAPP_OP_SET_FM_WIDTH: {
            Receiver& rxs = rx();
            if (c.ival[0] < 0 || c.ival[0] >= kFmWidthCount) { return refuse(FOXAPI_OUT_OF_RANGE, "the FM widths are 0 narrow, 1 medium, 2 medium-wide, 3 broadcast and 4 super-wide"); }
            if (rxs.modeIndex_ != 0 && rxs.modeIndex_ != 1) { return refuse(FOXAPI_UNSUPPORTED, "the FM widths are for NFM and WFM"); }
            const double want = kFmWidthHz[c.ival[0]];
            const double hi = kVfoBwMaxChanFrac * rxs.pipeline_.channelRateHz();
            const double before = rxs.vfoBandwidthHz_;
            rxs.vfoBandwidthHz_ = std::max(kVfoBwMinHz, std::min(want, hi));
            applyChannelBandwidth();
            rxs.bandwidthIndex_ = bandwidthStepIndex(rxs.vfoBandwidthHz_);
            if (rxs.vfoBandwidthHz_ != before) { logBandwidthChange("FM width preset"); }
            rememberHandPassband();   // (this radio's: the command's scope)
            if (rxs.vfoBandwidthHz_ != want) { res.flags |= FOXAPI_RESULT_CLAMPED; }
            res.applied[0] = rxs.vfoBandwidthHz_;
            return res;
        }
        case FOXAPP_OP_CHANNEL_CLAIM: return claimChannel(c);
        case FOXAPP_OP_CHANNEL_RELEASE: return releaseChannel(c);
        case FOXAPP_OP_RADIO_HANDOFF:
            if (!handoffAnswer(c.ival[0] != 0)) { return refuse(FOXAPI_NO_CHANGE, "no radio question is open"); }
            return res;
        case FOXAPP_OP_SET_IF_ZOOM: {
            Receiver& rxs = rx();
            const std::int64_t size = c.ival[0];
            if (size < 0 || size > 16384 || (size != 0 && (size < 256 || (size & (size - 1)) != 0))) { return refuse(FOXAPI_OUT_OF_RANGE, "the zoom FFT size is 0 (off) or a power of two from 256 to 16384"); }
            if (size == 0) {
                if (rxs.pipeline_.ifZoomFftSize() == 0) { return refuse(FOXAPI_NO_CHANGE, "the IF zoom is off already"); }
                (void)rxs.pipeline_.setIfZoom(0, 0.0);
                rxs.ifZoomSpanHz_ = 0.0;
                res.applied[0] = 0.0;
                ++ppmAutoVersion_;
                return res;
            }
            const double chan = rxs.pipeline_.channelRateHz();
            if (!(c.num[0] >= 100.0) || c.num[0] > chan) { return refuse(FOXAPI_OUT_OF_RANGE, "the zoom width is 100 Hz up to the channel rate"); }
            if (rxs.pipeline_.ifZoomFftSize() == static_cast<std::size_t>(size) && rxs.ifZoomSpanHz_ == c.num[0]) { return refuse(FOXAPI_NO_CHANGE, "the IF zoom is so already"); }
            if (!rxs.pipeline_.setIfZoom(static_cast<std::size_t>(size), c.num[0])) { return refuse(FOXAPI_OUT_OF_RANGE, "the zoom was refused"); }
            rxs.ifZoomSpanHz_ = c.num[0];
            ++ppmAutoVersion_;
            res.applied[0] = chan / std::max(1.0, std::floor(chan / c.num[0] + 0.5));
            return res;
        }
        case FOXAPP_OP_PPM_MEASURE: {
            Receiver& rxs = rx();
            if (on == rxs.ppmAuto_.active()) { return refuse(FOXAPI_NO_CHANGE, on ? "a ppm measurement is running already" : "no ppm measurement is running"); }
            if (!on) {
                rxs.ppmAuto_.cancel();
                ++ppmAutoVersion_;
                return res;
            }
            if (rxs.modeIndex_ != 1) { return refuse(FOXAPI_UNSUPPORTED, "the 19 kHz pilot is a WFM station's: tune a broadcast station in WFM"); }
            if (!(c.num[0] >= 0.0) || c.num[0] > 300.0) { return refuse(FOXAPI_OUT_OF_RANGE, "the measurement time is 10 to 300 seconds (0 = 30)"); }
            rxs.ppmAuto_.start(c.num[0] == 0.0 ? 30.0 : c.num[0], clockS());
            rxs.ppmAutoLastReadS_ = -1.0;
            ++ppmAutoVersion_;
            res.applied[0] = rxs.ppmAuto_.seconds();
            return res;
        }
        case FOXAPP_OP_IF_RECORD: {
            Receiver& rxs = rx();
            if (on == rxs.ifRecorder_.recording()) { return refuse(FOXAPI_NO_CHANGE, on ? "the IF is being recorded already" : "the IF is not being recorded"); }
            if (!on) {
                stopIfRecording();
                res.applied[0] = 0.0;
                return res;
            }
            (void)rxs.ifRecorder_.setSampleFormat(cascade::core::RecordKind::BasebandIq, rxs.recordIqFormat_);
            const double rate = rxs.pipeline_.channelRateHz();
            std::string why;
            if (!rxs.ifRecorder_.start(cascade::core::RecordKind::BasebandIq, recordDir_, rate, why, "if")) { return refuse(FOXAPI_FAILED, why.c_str()); }
            rxs.ifRecordRateHz_ = rate;
            rxs.pipeline_.setIfRecorder(&rxs.ifRecorder_);
            ++mpxVersion_;
            res.applied[0] = rate;
            return res;
        }
        case FOXAPP_OP_MPX_RECORD: {
            Receiver& rxs = rx();
            if (on == rxs.mpxRecorder_.recording()) { return refuse(FOXAPI_NO_CHANGE, on ? "the multiplex is being recorded already" : "the multiplex is not being recorded"); }
            if (!on) {
                stopMpxRecording();
                res.applied[0] = 0.0;
                return res;
            }
            if (rxs.modeIndex_ != 1) { return refuse(FOXAPI_UNSUPPORTED, "the multiplex exists only in WFM"); }
            (void)rxs.mpxRecorder_.setSampleFormat(cascade::core::RecordKind::Audio, cascade::core::kRecordAudioFloat32);
            std::string why;
            if (!rxs.mpxRecorder_.start(cascade::core::RecordKind::Audio, recordDir_, cascade::core::Pipeline::kMpxRateHz, why, "mpx")) { return refuse(FOXAPI_FAILED, why.c_str()); }
            rxs.pipeline_.setMpxRecorder(&rxs.mpxRecorder_);
            ++mpxVersion_;
            res.applied[0] = 1.0;
            return res;
        }
        case FOXAPP_OP_VFO_SELECT: {
            Receiver& rxs = rx();
            if (c.ival[0] != 0 && c.ival[0] != 1) { return refuse(FOXAPI_OUT_OF_RANGE, "the VFOs are A (0) and B (1)"); }
            if (rxs.vfoActive_ == static_cast<int>(c.ival[0])) { return refuse(FOXAPI_NO_CHANGE, "that VFO is in use already"); }
            if (rxs.tuneLocked_) { return refuse(FOXAPI_DENIED, "the frequency is locked"); }
            vfoExchange();
            rxs.vfoActive_ = static_cast<int>(c.ival[0]);
            res.applied[0] = static_cast<double>(rxs.vfoActive_);
            return res;
        }
        case FOXAPP_OP_VFO_SWAP: {
            Receiver& rxs = rx();
            if (!rxs.vfoOther_.set) { return refuse(FOXAPI_NO_CHANGE, "the other VFO has not been set"); }
            if (rxs.tuneLocked_) { return refuse(FOXAPI_DENIED, "the frequency is locked"); }
            vfoExchange();
            res.applied[0] = rxs.vfoOther_.hz;
            return res;
        }
        case FOXAPP_OP_VFO_STORE: {
            Receiver& rxs = rx();
            if (c.ival[0] == 0) {
                rxs.vfoOther_ = {currentAbsoluteHz(), rxs.modeIndex_, rxs.vfoBandwidthHz_, true};
            } else if (c.ival[0] == 1) {
                if (c.ival[1] < 1 || c.ival[1] > 8 || !(c.num[0] > 0.0) || c.num[0] > 1e12 || !(c.num[1] >= 0.0) || c.num[1] > 1e9 || (c.num[2] != 0.0 && c.num[2] != 1.0)) {
                    return refuse(FOXAPI_OUT_OF_RANGE, "a VFO register is a frequency, a mode 1 to 8 and a bandwidth");
                }
                rxs.vfoOther_ = {c.num[0], static_cast<int>(c.ival[1] - 1), c.num[1], true};
                rxs.vfoActive_ = static_cast<int>(c.num[2]);
            } else {
                return refuse(FOXAPI_OUT_OF_RANGE, "VFO_STORE copies (0) or sets (1)");
            }
            res.applied[0] = rxs.vfoOther_.hz;
            return res;
        }
        case FOXAPI_OP_SET_RECORD_FORMAT: {
            Receiver& rxs = rx();
            if (!cascade::core::validRecordSampleFormat(cascade::core::RecordKind::BasebandIq, static_cast<int>(c.ival[0])) ||
                !cascade::core::validRecordSampleFormat(cascade::core::RecordKind::Audio, static_cast<int>(c.ival[1]))) {
                return refuse(FOXAPI_OUT_OF_RANGE, "I/Q takes are 0 (32-bit float) or 1 (16-bit integer), audio takes 0 (16-bit), 1 (24-bit) or 2 (32-bit float)");
            }
            rxs.recordIqFormat_ = static_cast<int>(c.ival[0]);
            rxs.recordAudioFormat_ = static_cast<int>(c.ival[1]);
            (void)rxs.iqRecorder_.setSampleFormat(cascade::core::RecordKind::BasebandIq, rxs.recordIqFormat_);
            (void)rxs.audioRecorder_.setSampleFormat(cascade::core::RecordKind::Audio, rxs.recordAudioFormat_);
            res.applied[0] = static_cast<double>(rxs.recordIqFormat_);
            res.applied[1] = static_cast<double>(rxs.recordAudioFormat_);
            return res;
        }
        case FOXAPI_OP_SET_CTUN: {
            Receiver& rxs = rx();
            if (rxs.ctun_ == on) { return refuse(FOXAPI_NO_CHANGE, on ? "centre tuning is on already" : "centre tuning is off already"); }
            rxs.ctun_ = on;
            res.applied[0] = on ? 1.0 : 0.0;
            return res;
        }
        case FOXAPI_OP_SET_FILTER_SHAPE: {
            Receiver& rxs = rx();
            if (!rxs.pipeline_.setChannelShape(static_cast<int>(c.ival[0]))) { return refuse(FOXAPI_OUT_OF_RANGE, "the filter shape is 0 default, 1 sharp, 2 medium or 3 soft"); }
            rxs.filterShape_ = static_cast<int>(c.ival[0]);
            res.applied[0] = static_cast<double>(c.ival[0]);
            return res;
        }
        case FOXAPI_OP_SET_CW_PITCH: {
            Receiver& rxs = rx();
            if (!rxs.pipeline_.setCwPitchHz(c.num[0])) { return refuse(FOXAPI_OUT_OF_RANGE, "the CW pitch is 300 to 1200 Hz"); }
            rxs.cwPitchHz_ = c.num[0];
            res.applied[0] = rxs.cwPitchHz_;
            return res;
        }
        case FOXAPI_OP_SET_NOTCH_SLOT: {
            const long long slot = std::llround(c.num[2]);
            if (slot < 0 || slot > 9 || std::fabs(c.num[2] - static_cast<double>(slot)) > 1e-9) { return refuse(FOXAPI_OUT_OF_RANGE, "a notch slot is 0 to 9"); }
            Receiver& rxs = rx();
            Receiver::ManualNotchSlot& ns = rxs.manualNotch_[static_cast<std::size_t>(slot)];
            double hz = ns.hz, width = ns.widthHz;
            if (c.ival[1] == 1) {
                hz = c.num[0];
                width = c.num[1];
                if (!std::isfinite(hz) || !std::isfinite(width)) { return refuse(FOXAPI_OUT_OF_RANGE, "that notch frequency or width is not a number"); }
                if (hz < 20.0) { hz = 20.0; res.flags |= FOXAPI_RESULT_CLAMPED; }
                if (hz > 21600.0) { hz = 21600.0; res.flags |= FOXAPI_RESULT_CLAMPED; }
                if (width < 1.0) { width = 1.0; res.flags |= FOXAPI_RESULT_CLAMPED; }
                if (width > 2000.0) { width = 2000.0; res.flags |= FOXAPI_RESULT_CLAMPED; }
            }
            if (!rxs.pipeline_.setManualNotch(static_cast<int>(slot), hz, width, on)) { return refuse(FOXAPI_OUT_OF_RANGE, "that notch is not one the bank can take"); }
            ns.hz = hz;
            ns.widthHz = width;
            ns.on = on;
            res.applied[0] = hz;
            res.applied[1] = width;
            return res;
        }
        case FOXAPI_OP_SET_NR_METHOD: {
            if (c.ival[0] < 0 || c.ival[0] > static_cast<long long>(FOXAPI_NR_LINE)) { return refuse(FOXAPI_OUT_OF_RANGE, "no such noise-reduction method"); }
            Receiver& rxs = rx();
            if (!rxs.pipeline_.setNoiseReductionMethod(static_cast<int>(c.ival[0]))) { return refuse(FOXAPI_OUT_OF_RANGE, "no such noise-reduction method"); }
            rxs.nrMethod_ = static_cast<int>(c.ival[0]);
            res.applied[0] = static_cast<double>(rxs.nrMethod_);
            return res;
        }
        case FOXAPI_OP_SET_METER_UNITS: {
            if (c.ival[0] < 0 || c.ival[0] > static_cast<long long>(FOXAPI_METER_DBM)) { return refuse(FOXAPI_OUT_OF_RANGE, "no such meter unit"); }
            rx().meterUnits_ = static_cast<int>(c.ival[0]);
            res.applied[0] = static_cast<double>(rx().meterUnits_);
            return res;
        }
        case FOXAPP_OP_CAL_MEASURE:
        case FOXAPP_OP_CAL_CLEAR: {
            std::string why;
            const std::int32_t st = applySmeterOp(c, res, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }
        case FOXAPI_OP_SET_TONE_REMOVE: {
            Receiver& rxs = rx();
            rxs.toneRemove_ = on;
            rxs.pipeline_.setToneRemove(on);
            res.applied[0] = on ? 1.0 : 0.0;
            return res;
        }
        case FOXAPP_OP_SET_NR_STRENGTH:
            rx().nrStrength_ = static_cast<float>(c.num[0]);
            rx().pipeline_.setNoiseReductionStrength(rx().nrStrength_);
            res.applied[0] = rx().nrStrength_;
            return res;
        case FOXAPI_OP_SET_NOTCH:
            rx().notchEnabled_ = on;
            rx().pipeline_.setNotchEnabled(rx().notchEnabled_);
            if (c.ival[1] == 1) {
                rx().notchFreqHz_ = static_cast<float>(c.num[0]);
                rx().pipeline_.setNotchFrequencyHz(static_cast<double>(rx().notchFreqHz_));
                rx().notchQ_ = static_cast<float>(c.num[1]);
                rx().pipeline_.setNotchQ(static_cast<double>(rx().notchQ_));
            }
            res.applied[0] = rx().notchFreqHz_;
            res.applied[1] = rx().notchQ_;
            return res;
        case FOXAPP_OP_SET_NOTCH_FREQUENCY:
            rx().notchFreqHz_ = static_cast<float>(c.num[0]);
            rx().pipeline_.setNotchFrequencyHz(static_cast<double>(rx().notchFreqHz_));
            res.applied[0] = rx().notchFreqHz_;
            return res;
        case FOXAPP_OP_SET_NOTCH_Q:
            rx().notchQ_ = static_cast<float>(c.num[0]);
            rx().pipeline_.setNotchQ(static_cast<double>(rx().notchQ_));
            res.applied[0] = rx().notchQ_;
            return res;
        case FOXAPI_OP_SET_AUTO_NOTCH:
            rx().autoNotch_ = on;
            rx().pipeline_.setAutoNotchEnabled(rx().autoNotch_);
            return res;

        // --- the display -------------------------------------------------------
        // The minimum span is kept by pushing back the end that MOVED, so the
        // other one does not shift under the user; with both given, dbMin
        // yields. A degenerate or inverted span is a divide-by-zero where dB
        // is mapped to pixels.
        case FOXAPI_OP_SET_DISPLAY_RANGE:
        case FOXAPP_OP_SET_DISPLAY_MIN:
        case FOXAPP_OP_SET_DISPLAY_MAX: {
            const bool maxOnly = c.op == FOXAPP_OP_SET_DISPLAY_MAX;
            float lo = (c.op == FOXAPP_OP_SET_DISPLAY_MAX) ? rx().dbMin_ : static_cast<float>(c.num[0]);
            float hi = (c.op == FOXAPI_OP_SET_DISPLAY_RANGE) ? static_cast<float>(c.num[1])
                       : maxOnly                              ? static_cast<float>(c.num[0])
                                                              : rx().dbMax_;
            if (lo > hi - kMinDbSpan) {
                if (maxOnly) {
                    hi = lo + kMinDbSpan;
                } else {
                    lo = hi - kMinDbSpan;
                }
                res.flags |= FOXAPI_RESULT_CLAMPED;
            }
            rx().dbMin_ = lo;
            rx().dbMax_ = hi;
            res.applied[0] = rx().dbMin_;
            res.applied[1] = rx().dbMax_;
            return res;
        }
        case FOXAPI_OP_SET_BAND_PLAN:
            if (text == bandPlanSelection_) { return refuse(FOXAPI_NO_CHANGE, "already that plan"); }
            bandPlanSelection_ = text;
            loadBandPlan();
            return res;

        // --- the source and the radio ------------------------------------------------
        case FOXAPI_OP_SCAN_DEVICES:
            // The native list always refreshes (it opens nothing); the
            // SoapySDR scan goes through its own gate, which defers while a
            // radio is open and says why once.
            scanNative();
            startNetworkRadioSearch(/*userAsked=*/true);   // lane F2: the key "Look for radios again" and the Refresh key look on the local network too (unless the switch is off)
            scanSoapy(/*userRefresh=*/c.ival[0] == 1);   // only the Source panel's own Refresh key sends 1 (cmd::makeUserRefresh)
            return res;
        case FOXAPP_OP_SCAN_DEVICES_ON_OPEN:
            // The Source list opening: the lazy first SoapySDR scan, or the
            // whole scan a partial one left owed.
            scanNative();
            // KM2 (row 120, the Slint window): ival[0] = 1 is the window's OWN search at start (cmd::makeScanOnStart), not the person looking: it lists the radios, but the
            // network broadcast goes out only where a radio of that kind is saved or open. Every other sender (ival[0] = 0) is a person opening the Source list.
            startNetworkRadioSearch(/*userAsked=*/c.ival[0] != 1);   // lane F2
            if (!soapyScanned_ || (soapyScanPartial_ && !soapyScanGated())) { scanSoapy(); }
            return res;
        case FOXAPP_OP_SCAN_NATIVE_ONLY:
            // A Radio part added to the patch (0.99.40): it starts on a free
            // radio, so it needs the native list - which opens nothing - and
            // never the SoapySDR vendor probe (that is a Radio's own device
            // list opened, or "Look for radios").
            scanNative();
            return res;
        case FOXAPP_OP_PATCH_RADIO_LIST_OPENED:
            // A Radio's device list opening (0.99.40). The native walk runs
            // every time the list opens - it opens nothing, so nothing to
            // defer for. The SoapySDR probe is different: asked for ONCE
            // EVER (patchListsWanted_ guards it, exactly as
            // drawPatchRadioInspector did before the engine extraction), and
            // even then only as a WISH (patchScanWanted_) - patchReconcile
            // runs it on the first frame the scan plan can vouch for every
            // radio this process has open, never here, because a radio may
            // still be opening under this very call. Engine/stage3b-pre B2:
            // the branch used to reuse FOXAPP_OP_SCAN_DEVICES_ON_OPEN here,
            // which ran the probe IMMEDIATELY on every first open and never
            // retried a deferral - patchScanWanted_ was dead code as a
            // result (nothing ever set it).
            if (!patchListsWanted_) {
                patchListsWanted_ = true;
                if (!soapyScanned_ || soapyScanPartial_) { patchScanWanted_ = true; }
            }
            scanNative();
            return res;
        case FOXAPP_OP_PATCH_SET_GRAPH: {
            // THE PATCH PAGE'S EDIT, the whole graph at once (engine/stage3b-pre,
            // docs/engine-stage3.md OPEN 6, Design A). Read with the same
            // parse the config load trusts, ids kept; refused whole if any of
            // it cannot be honoured, so the graph the patch runs is always the
            // one the page drew or the one it had - never a repaired half.
            cascade::core::patch::Graph g;
            std::string why;
            if (!cascade::core::patch::graphFromCommandText(text, g, why)) {
                cascade::core::diagWarnf("patch: %s", why.c_str());
                return refuse(FOXAPI_BAD_ARGUMENT, why.c_str());
            }
            const bool document = (c.ival[0] & FOXAPP_PATCH_GRAPH_DOCUMENT) != 0;
            if (c.ival[1] < 0) { return refuse(FOXAPI_BAD_ARGUMENT, "a negative graph version"); }
            // THE VERSION THE SENDER EDITED FROM (API 0.3 8.12). Whatever the
            // pass has already changed in the graph - START's switches, a
            // centre the runtime learnt, an earlier session's edit in this very
            // pass - is noticed NOW, so the graph this command would replace is
            // the graph it is compared with. A draft whose base is not the
            // current version is MERGED over the current graph (what the
            // sender changed wins, everything else is the engine's), never put
            // over it: the sender cannot have seen what happened since.
            syncPatchGraphVersion();
            bool merged = false;
            const auto base = static_cast<std::uint64_t>(c.ival[1]);
            if (!document && base != 0 && base != patchGraphVersion_) {
                const PatchGraphRecord* from = nullptr;
                for (const PatchGraphRecord& r : patchGraphHistory_) {
                    if (r.version == base) { from = &r; }
                }
                if (from == nullptr) {
                    return refuse(FOXAPI_FAILED,
                                  "the patch graph moved on since this edit was started; it was not applied");
                }
                g = cascade::core::patch::rebaseDraft(from->graph, g, patchGraph_);
                merged = true;
            }
            // Ids are never handed out twice, across replacements too.
            g.reserveIds(patchGraph_.nextId());
            // No window hook: an interface that wants to know the graph moved
            // reads fact.patch.version (the same block as the graph and the
            // epoch), whoever moved it.
            patchGraph_ = std::move(g);
            if (document) {
                // A NEW PATCH: its own epoch, and no edit of the old one is
                // ever merged into it (the history goes; a sender still
                // holding an old version is refused "moved on").
                ++patchGraphEpoch_;
                ++patchGraphVersion_;
                patchGraphHistory_.clear();
                patchGraphHistory_.push_back({patchGraphVersion_, patchGraph_});
            } else {
                syncPatchGraphVersion();
            }
            res.applied[0] = static_cast<double>(patchGraphVersion_);
            res.applied[1] = merged ? 1.0 : 0.0;
            if (merged) { res.flags |= FOXAPI_RESULT_CLAMPED; }
            return res;
        }
        case FOXAPP_OP_SET_PATCH_PAGE_OPEN:
            // THE STANDARD WINDOW'S PATCH VIEW IS SHOWING (API 0.3 8.12): the
            // engine's pass runs the patch runtime while it is (pumpPatch) and
            // stops the patch when it goes - the window's frame drives none
            // of it.
            patchPageOpen_ = on;
            patchKeepRunning_ = c.ival[1] != 0;   // (lane E38) this window shows a running patch wherever the person is, so leaving the view does not stop it
            return res;
        case FOXAPP_OP_PATCH_LIST_RECORDINGS:
            // THE RADIO'S RECORDINGS, listed on the engine's own pass (API 0.3 8.12): the Radio part's device list
            // opening, or "Look for radios", asks. The files are read through the probe cache, a bounded number of
            // headers a listing; PATCH_DEVICES and RECORDINGS change as the answer.
            patchListRecordings();
            return res;
        case FOXAPP_OP_SOUND_CARDS_WANTED:
            // The sound card row is showing (OPEN 2): list the cards once,
            // on the worker - never again while a list is being taken or a
            // card is opening, and not at all once they are listed.
            if (!soundCardListed_ && !soundCardScanPending_ && !soundCardOpenPending_) { scanSoundCards(); }
            return res;
        case FOXAPP_OP_PATCH_LOOK_FOR_RADIOS:
            // "Look for radios" pressed (0.99.40, engine/stage3b-pre
            // fields-to-commands round 2): unconditional, unlike the combo-open
            // case above - the operator asked outright, so the SoapySDR
            // probe's own "asked once" gate is bypassed by the unconditional
            // FOXAPI_OP_SCAN_DEVICES the window submits right after this.
            patchListsWanted_ = true;
            return res;
        case FOXAPP_OP_SET_NETWORK_USRP_SCAN:
            lookForNetworkUsrps_ = on;
            if (lookForNetworkUsrps_) { scanSoapy(); }
            return res;
        case FOXAPI_OP_SELECT_SOURCE:
            if (text.empty()) { return refuse(FOXAPI_BAD_ARGUMENT, "no source named"); }
            if (unattendedAttempt_ == 0) { ++sourcePicks_; }   // a choice, whether or not it can be had (fact.source.picks)
            // The sound card is the Source section's one shared card (its list, its open and its live state are the engine's): the first radio's.
            if (scopedSlot() != 0u && (text == "row:soundcard" || text == "soundcard:open")) {
                return refuse(FOXAPI_UNSUPPORTED, "the sound card is the first radio's source");
            }
            // A DEVICE ANOTHER RADIO HOLDS IS REFUSED BY NAME (multi-radio stage 4): the ledger knows every open radio, receivers and patch radios, and who has
            // which; a scanned device's id is "<kind>:<args>", the same spelling its key has.
            if (const std::size_t colon = text.find(':'); colon != std::string::npos) {
                const std::string kind = text.substr(0, colon);
                if (kind != "file" && kind != "open-pluto" && kind != "open-rtltcp" && kind != "open-kiwisdr" && kind != "open-rawiq" && kind != "row" && kind != "soundcard" && wireb::findSourceByOpenWord(kind) == nullptr /* wire-b */) {
                    const std::string key = cascade::core::patch::makeDeviceKey(kind, text.substr(colon + 1));
                    rebuildDeviceLedger();
                    // WHO HOLDS IT AGAINST A RECEIVER (radio holder fix, 0.99.114): a patch part that is not open - the patch is stopped, or the part's switch is off - only names the
                    // radio and does not hold it; an open part, another radio, the transmitter and an open still in flight do. THE FIRST RADIO WHILE A PATCH RUNS keeps the stricter
                    // answer: the running patch takes whatever radio the first radio holds on its next pass (the loan, engine_patch_radios.cpp), so a part that names the radio
                    // holds it for the first radio open or not.
                    const DeviceHolder holder = (scopedSlot() == 0u && patchRunning_) ? deviceLedger_.holderOf(key) : deviceLedger_.blockerOf(key);
                    if (!holder.none() && holder != DeviceHolder::receiver(scopedSlot())) {
                        // A REFUSED CHOICE SAYS WHY (0.99.113, core/radio_refusal.hpp). The API answer and its text are unchanged (remote clients and tests read them); the person is told on the
                        // Source section's error line, in both windows and for remote clients, in the neighbouring branches' own way (a sentence through tr() written to sourceError_, which the
                        // next accepted choice clears like any other); one log line per refusal; and the answer carries WHO holds the radio as data (applied[0] kind, applied[1] number), so a
                        // window can offer more without reading a sentence. NOTHING here counts a failed open, files a report or raises the hand-off question: the radio never failed to open.
                        RefusalHolder who = refusalHolderOf(holder);
                        // THE PATCH IS RUNNING and the window that is asking shows it wherever the person is (lane E38): the answer is "the running patch", which the window turns into one question
                        // ("Stop the patch to use it here?") with two keys. Not for a window that does not say: it keeps the old sentence.
                        if (who.kind == cascade::core::refusal::kHolderPatchPart && patchRunning_ && patchKeepRunning_) { who.kind = cascade::core::refusal::kHolderPatchRunning; }
                        const std::string args = text.substr(colon + 1);
                        const DeviceHolder owner = holder.owner();   // (an open still in flight is named as whoever asked for it)
                        const cascade::core::patch::Node* holdingPart = owner.kind == DeviceHolder::Kind::PatchNode ? patchGraph_.find(static_cast<cascade::core::patch::NodeId>(owner.id)) : nullptr;   // named by its caption: what the Patch page shows
                        rx().sourceError_ = cascade::core::refusal::sourceSentence(who.kind, who.number, holdingPart != nullptr ? holdingPart->name : std::string());
                        std::string label = (kind == "soapy") ? cascade::core::sanitiseDevice(args) : modelFromNativeLabel(nativeLabelFor(kind, args));
                        if (label.empty() || label == args) { label = kind; }
                        const std::string last4 = cascade::core::handoff::lastFour(cascade::core::handoff::serialOfKey(cascade::core::handoff::radioKey(kind, args)));
                        cascade::core::diagLogf("source: choosing %s%s%s%s was refused: the radio is held by %s", label.c_str(), last4.empty() ? "" : " (serial ending ", last4.c_str(),
                                                last4.empty() ? "" : ")", holder.describe().c_str());
                        res.applied[0] = static_cast<double>(who.kind);
                        res.applied[1] = static_cast<double>(who.number);
                        return refuse(FOXAPI_BUSY, ("in use by " + holder.describe()).c_str());
                    } else if (scopedSlot() == 0u && patchRunning_ && patchKeepRunning_ && !patchRadios_.empty()) {
                        // ANY OTHER DEVICE FOR THE FIRST RADIO WHILE A KEPT PATCH RUNS (review R3, engine 3). No part names this radio, so the ledger has no holder - but the running patch takes
                        // whatever device the first radio holds on its next pass (the loan, engine_patch_radios.cpp), so the radio would open, be taken away a pass later, and the Source would fall
                        // back to the generator with only a log line (and STOP would hand the receiver the radio it had picked, not the one the patch lent). The same answer as for a radio a
                        // part names: "the running patch", which the window turns into "Stop the patch to use it here?". Nothing is opened, counted or reported: the radio never failed.
                        const cascade::core::patch::NodeId part = patchRadios_.begin()->first;
                        const cascade::core::patch::Node* partNode = patchGraph_.find(part);
                        rx().sourceError_ = cascade::core::refusal::sourceSentence(cascade::core::refusal::kHolderPatchRunning, static_cast<int>(part), partNode != nullptr ? partNode->name : std::string());
                        cascade::core::diagLogf("source: choosing a %s radio was refused: the running patch has the first radio", kind.c_str());
                        res.applied[0] = static_cast<double>(cascade::core::refusal::kHolderPatchRunning);
                        res.applied[1] = static_cast<double>(part);
                        return refuse(FOXAPI_BUSY, "in use by the running patch");
                    }
                }
            }
            if (!selectSourceById(text)) {
                return refuse(FOXAPI_NOT_FOUND, "no scanned device matches that id");
            }
            if (scopedSlot() != 0u) {
                // This radio now names the device it opens (the ledger reads it): the id's own key, or none when it went to the generator.
                const std::size_t colon = text.find(':');
                rx().claimedKey_ = (colon != std::string::npos && text.compare(0, colon, "file") != 0 && text.compare(0, colon, "row") != 0 &&
                                    text.compare(0, colon, "soundcard") != 0)
                                       ? cascade::core::patch::makeDeviceKey(text.substr(0, colon), text.substr(colon + 1))
                                       : std::string();
            }
            return res;
        case FOXAPI_OP_SET_SAMPLE_RATE: {
            if (rx().device_ == nullptr) { return refuse(FOXAPI_NO_DEVICE, "no radio is open"); }
            // The refusal's reason, or a coercion's, lands on the line; the
            // Rate combo follows the READBACK. (CF3: the driver call is on the radio's lane.)
            auto out = std::make_shared<FoxCommandResult>(res);
            const double asked = c.num[0];
            const bool answered = radioSetRate(asked, /*explicitRequest=*/false, [this, out, asked](bool ok, const std::string& note) {
                rx().sourceError_ = note;
                if (!ok) {
                    refuseResult(*out, FOXAPI_FAILED, "the radio refused the rate");
                    return;
                }
                // A STATION THE NEW SPAN NO LONGER HOLDS IS KEPT (0.99.122). A person who tuned beside the centre and then chose a narrower rate was left with a screen
                // that did not reach the station and a status still naming it. It is measured here, on the person's rate command alone (the rate lists, the API, the
                // browser): a preset or a saved set-up sends its own frequency with its rate and is left as it was. While it still fits whole, nothing moves. When
                // not, the offset is brought inside the middle 90 % of the new span (clear of the filter's roll-off, on the same side of the centre spike) and the
                // centre moves so that the frequency stays: the ordinary tune's path, so converters, pacing and a refusal are as for any tune. A locked radio is
                // not moved.
                const double offsetHz = rx().pipeline_.vfoOffsetHz();
                const double tunedHz = askedCentreHz() + offsetHz;
                showDeviceRate();
                const double rateHz = rx().pipeline_.inputRateHz();
                if (!rx().tuneLocked_ && !radioIsKiwi() && rateHz > 0.0 && cascade::gui::vfoOffsetInsideSpan(offsetHz, rateHz, rx().vfoBandwidthHz_) != offsetHz) {
                    const double kept = cascade::gui::vfoOffsetInsideSpan(offsetHz, 0.9 * rateHz, rx().vfoBandwidthHz_);
                    rx().pipeline_.setVfoOffsetHz(kept);
                    rx().vfoOffsetKhz_ = static_cast<float>(kept / 1000.0);
                    retuneSourceHz(tunedHz - kept);
                }
                out->applied[0] = rx().pipeline_.activeSource().sampleRateHz();
                // The radio coerces a rate it does not offer to one it does: what
                // landed is the answer, and the API says it moved (stage 4).
                if (out->applied[0] != asked) { out->flags |= FOXAPI_RESULT_CLAMPED; }
            });
            if (answered) { return *out; }
            res.applied[0] = asked;  // accepted: the radio has not answered yet
            return res;
        }
        case FOXAPI_OP_SET_GAIN: {
            if (rx().device_ == nullptr) { return refuse(FOXAPI_NO_DEVICE, "no radio is open"); }
            // A stage the radio does not list is NOT_FOUND (API.md 8), never
            // handed to the driver - but for an AIRSPY, whose list is its
            // gain MODE's, a stage of another mode is a mode switch (the web
            // remote naming "LNA" from Linearity mode), not an unknown name.
            static const char* const kAirspyStages[] = {"LNA", "MIXER", "VGA", "LINEARITY", "SENSITIVITY"};
            const bool airspyStage =
                asAirspyDevice() != nullptr &&
                std::any_of(std::begin(kAirspyStages), std::end(kAirspyStages),
                            [&](const char* n) { return text == n; });
            if (!airspyStage &&
                std::find(rx().deviceGainNames_.begin(), rx().deviceGainNames_.end(), text) == rx().deviceGainNames_.end()) {
                return refuse(FOXAPI_NOT_FOUND, "no gain stage by that name");
            }
            auto out = std::make_shared<FoxCommandResult>(res);
            const double asked = c.num[0];
            const bool offThread = radioLeavesControlThread();
            // (what Cancel puts back is READ BY THE WORKER, just ahead of the write: a readback on this thread waits behind a write that is still in the radio,
            // once for each command. A radio whose calls stay on this thread has no Cancel and is asked nothing it was not asked at 0.99.117.)
            const auto before = std::make_shared<double>(0.0);
            RadioCall rc;
            rc.key = "gain:" + text;
            rc.what = "gain change";
            rc.control = static_cast<int>(rre::Control::Gain);
            rc.remember = [text, before](cascade::source::DeviceSource& d) { *before = d.gainDb(text); };
            rc.call = [text, asked](cascade::source::DeviceSource& d) { return d.setGainDb(text, asked); };
            rc.done = [this, out, text, asked, offThread](bool ok, const std::string& err, bool) {
                if (!ok) {
                    rx().sourceError_ = err;
                    if (offThread) { showDeviceGain(text); }  // (the control was left on the request while the radio had not answered)
                    refuseResult(*out, FOXAPI_FAILED, "the radio refused the gain");
                    return;
                }
                finishGainWrite(text, asked, *out);
            };
            rc.undo = [text, before](cascade::source::DeviceSource& d) { (void)d.setGainDb(text, *before); };
            rc.undone = [this, text]() { showDeviceGain(text); };
            if (radioCall(std::move(rc))) { return *out; }
            // Accepted, not answered: the control stays where the hand put it until the radio says.
            for (std::size_t i = 0; i < rx().deviceGainNames_.size() && i < rx().deviceGainsDb_.size(); ++i) {
                if (rx().deviceGainNames_[i] == text) { rx().deviceGainsDb_[i] = static_cast<float>(asked); }
            }
            res.applied[0] = asked;
            return res;
        }
        case FOXAPP_OP_QUIET_PAGE_PLUGIN: {
            if (text != quietPageKey_) {
                quietPageKey_ = text;
                cascade::core::diagLogf("simple view: quiet page plugin '%s'", quietPageKey_.c_str());
            }
            return res;
        }
        case FOXAPP_OP_SET_GAIN_NO_READBACK: {
            // The radar scope's GAIN knob: the knob keeps the figure it asked
            // for (a divergence from SET_GAIN kept as it was).
            if (rx().device_ == nullptr) { return refuse(FOXAPI_NO_DEVICE, "no radio is open"); }
            for (std::size_t i = 0; i < rx().deviceGainNames_.size() && i < rx().deviceGainsDb_.size(); ++i) {
                if (rx().deviceGainNames_[i] != text) { continue; }
                rx().deviceGainsDb_[i] = static_cast<float>(c.num[0]);
                const double asked = static_cast<double>(rx().deviceGainsDb_[i]);
                const auto before = std::make_shared<double>(0.0);  // (for Cancel; read by the worker, as SET_GAIN's is)
                RadioCall rc;
                rc.key = "gain:" + text;
                rc.what = "gain change";
                rc.control = static_cast<int>(rre::Control::Gain);
                rc.remember = [text, before](cascade::source::DeviceSource& d) { *before = d.gainDb(text); };
                rc.call = [text, asked](cascade::source::DeviceSource& d) { return d.setGainDb(text, asked); };
                rc.done = [this, text, asked](bool ok, const std::string& err, bool) {
                    if (!ok) {
                        rx().sourceError_ = err;
                        return;
                    }
                    airspyRememberOpen();  // a no-op for any radio but an Airspy
                    noteGainWrite(text, asked, static_cast<unsigned>(scopedSlot()));
                };
                rc.undo = [text, before](cascade::source::DeviceSource& d) { (void)d.setGainDb(text, *before); };
                rc.undone = [this, text]() { showDeviceGain(text); };
                (void)radioCall(std::move(rc));
                res.applied[0] = rx().deviceGainsDb_[i];
                return res;
            }
            return refuse(FOXAPI_NOT_FOUND, "no such gain stage");
        }
        case FOXAPI_OP_SET_DEVICE_AGC:
            if (rx().device_ == nullptr) { return refuse(FOXAPI_NO_DEVICE, "no radio is open"); }
            if (!rx().deviceAgcSupported_) { return refuse(FOXAPI_UNSUPPORTED, "no automatic gain"); }
            // The box's own path (changeAutoGain): on acceptance the mirror follows and the radio's memory is written (0.99.73); on a
            // refusal the driver's words go to sourceError_.
            if (!changeAutoGain(on)) { return refuse(FOXAPI_FAILED, "the radio refused"); }
            return res;
        case FOXAPI_OP_SET_ANTENNA: {
            if (rx().device_ == nullptr) { return refuse(FOXAPI_NO_DEVICE, "no radio is open"); }
            auto out = std::make_shared<FoxCommandResult>(res);
            const auto before = std::make_shared<std::string>();  // (for Cancel; read by the worker, as SET_GAIN's is)
            const auto showAntenna = [this]() {
                rx().deviceAntenna_ = rx().device_->antenna();  // readback, not the request
                // An RSP's gain ranges can follow its input (the RSPduo's Hi-Z has fewer LNA states).
                if (dynamic_cast<cascade::source::SdrPlaySource*>(rx().device_) != nullptr) { refreshDeviceGainMirrors(); }
            };
            RadioCall rc;
            rc.key = "antenna";
            rc.what = "antenna change";
            rc.control = static_cast<int>(rre::Control::Antenna);
            rc.remember = [before](cascade::source::DeviceSource& d) { *before = d.antenna(); };
            rc.call = [text](cascade::source::DeviceSource& d) { return d.setAntenna(text); };
            rc.done = [this, out, showAntenna](bool ok, const std::string& err, bool) {
                if (!ok) {
                    rx().sourceError_ = err;
                    refuseResult(*out, FOXAPI_FAILED, "the radio refused the antenna");
                    // An RSP's change of input is more than one step: show where it stopped.
                    if (dynamic_cast<cascade::source::SdrPlaySource*>(rx().device_) != nullptr) { showAntenna(); }
                    return;
                }
                showAntenna();
            };
            rc.undo = [before](cascade::source::DeviceSource& d) { (void)d.setAntenna(*before); };
            rc.undone = showAntenna;
            if (radioCall(std::move(rc))) { return *out; }
            return res;
        }
        case FOXAPI_OP_SET_BIAS_TEE:
            // The Source panel's box and the deck's key both end here, after
            // the key's own question has been answered (biasKeyPressed).
            //
            // API 0.3 (8.3/9): the radio the sender was ASKED about may ride in
            // the text. The key asked about radio A, the person said yes, and
            // by the time this runs B may be the open one: the answer was not
            // given for B, so nothing is switched. No text, no check - the
            // Source panel's box and every other sender are as they were.
            if (!text.empty() && text != biasKeyRadioNow()) {
                return refuse(FOXAPI_NOT_FOUND, "the radio changed");
            }
            switchBiasTee(on);
            return res;
        case FOXAPI_OP_SET_DEVICE_OPTION: {
            // The RSP's notches and HDR, the RX888's ADC pair: request, then
            // show the driver's READBACK.
            if (rx().device_ == nullptr) { return refuse(FOXAPI_NO_DEVICE, "no radio is open"); }
            // ONE SWITCH, SENT (CF3: on the radio's lane). `with` finds the radio that has it, `set` asks, `show` reads back what the radio now has. False only when
            // the driver refused before this returned; a slow one is accepted and answered later.
            const auto sendSwitch = [this, &text](auto with, auto set, auto show, auto want, auto before, rre::Control control) {
                auto took = std::make_shared<bool>(true);
                const auto showNow = [this, with, show]() {
                    with(rx().device_, [&](auto& d) {
                        show(d);
                        return true;
                    });
                };
                RadioCall rc;
                rc.key = "switch:" + text.substr(0, text.find('='));
                rc.what = "setting change";
                rc.control = static_cast<int>(control);
                rc.call = [with, set, want](cascade::source::DeviceSource& dev) {
                    bool ok = true;
                    with(&dev, [&](auto& d) {
                        ok = set(d, want);
                        return true;
                    });
                    return ok;
                };
                rc.done = [this, took, showNow](bool ok, const std::string& err, bool) {
                    if (!ok) {
                        rx().sourceError_ = err;
                        *took = false;
                    }
                    showNow();
                };
                rc.undo = [with, set, before](cascade::source::DeviceSource& dev) {
                    with(&dev, [&](auto& d) {
                        (void)set(d, before);
                        return true;
                    });
                };
                rc.undone = showNow;
                (void)radioCall(std::move(rc));
                return *took;
            };
            using Dev = cascade::source::DeviceSource;
            if (text == "rf_notch" && rx().deviceRfNotchPresent_) {
                const bool before = rx().deviceRfNotch_;
                rx().deviceRfNotch_ = on;
                (void)sendSwitch([](Dev* r, auto&& f) { withRfNotch(r, f); }, [](auto& d, bool v) { return d.setRfNotch(v); },
                                 [this](auto& d) { rx().deviceRfNotch_ = d.rfNotch(); }, on, before, rre::Control::Other);
            } else if (text == "dab_notch" && rx().deviceDabNotchPresent_) {
                const bool before = rx().deviceDabNotch_;
                rx().deviceDabNotch_ = on;
                (void)sendSwitch([](Dev* r, auto&& f) { withDabNotch(r, f); }, [](auto& d, bool v) { return d.setDabNotch(v); },
                                 [this](auto& d) { rx().deviceDabNotch_ = d.dabNotch(); }, on, before, rre::Control::Other);
            } else if (text == "direct_sampling" && rx().deviceDirectPresent_) {
                // ival[0] is the choice here, not a switch: 0 automatic, 1 never, 2 the I branch, 3 the Q branch (R11)
                if (c.ival[0] < 0 || c.ival[0] > 3) { return refuse(FOXAPI_OUT_OF_RANGE, "direct sampling is 0 automatic, 1 never, 2 the I branch or 3 the Q branch"); }
                const int choice = static_cast<int>(c.ival[0]);
                if (!sendSwitch([](Dev* r, auto&& f) { withDirectSampling(r, f); }, [](auto& d, int v) { return d.setDirectSamplingChoice(v); },
                                [this](auto& d) { rx().deviceDirectChoice_ = d.directSamplingChoice(); }, choice, rx().deviceDirectChoice_, rre::Control::DirectSampling)) {
                    return refuse(FOXAPI_FAILED, rx().sourceError_.c_str());
                }
                res.applied[0] = static_cast<double>(rx().deviceDirectChoice_);
            } else if (text == "if_bandwidth" && rx().deviceIfBwPresent_) {
                // ival[0] is the bandwidth in Hz, 0 = automatic (the sample rate); the driver's own range (300 kHz to 8 MHz) judges it (G1-14)
                if (c.ival[0] < 0 || c.ival[0] > 100000000) { return refuse(FOXAPI_OUT_OF_RANGE, "the analogue IF bandwidth is 0 (automatic) or 300 kHz to 8 MHz"); }
                const int hz = static_cast<int>(c.ival[0]);
                if (!sendSwitch([](Dev* r, auto&& f) { withIfBandwidth(r, f); }, [](auto& d, int v) { return d.setIfBandwidthHz(v); },
                                [this](auto& d) { rx().deviceIfBw_ = d.ifBandwidthHz(); }, hz, static_cast<int>(rx().deviceIfBw_), rre::Control::Bandwidth)) {
                    return refuse(FOXAPI_FAILED, rx().sourceError_.c_str());
                }
                res.applied[0] = static_cast<double>(rx().deviceIfBw_);
            } else if (text == "offset_tuning" && rx().deviceOffsetTuningPresent_) {
                const bool before = rx().deviceOffsetTuning_;
                rx().deviceOffsetTuning_ = on;
                (void)sendSwitch([](Dev* r, auto&& f) { withOffsetTuning(r, f); }, [](auto& d, bool v) { return d.setOffsetTuning(v); },
                                 [this](auto& d) { rx().deviceOffsetTuning_ = d.offsetTuning(); }, on, before, rre::Control::Other);
            } else if (text == "hdr" && rx().deviceHdrPresent_) {
                const bool before = rx().deviceHdr_;
                rx().deviceHdr_ = on;
                (void)sendSwitch([](Dev* r, auto&& f) { withHdrMode(r, f); }, [](auto& d, bool v) { return d.setHdrMode(v); },
                                 [this](auto& d) {
                                     rx().deviceHdr_ = d.hdrMode();
                                     // (an RSPdx's HDR mode has its own LNA range below 2 MHz)
                                     if (dynamic_cast<cascade::source::SdrPlaySource*>(rx().device_) != nullptr) { refreshDeviceGainMirrors(); }
                                 }, on, before, rre::Control::Other);
            } else if (text == "dither" && rx().deviceAdcSwitchesPresent_) {
                const bool before = rx().deviceDither_;
                rx().deviceDither_ = on;
                (void)sendSwitch([](Dev* r, auto&& f) { withAdcSwitches(r, f); }, [](auto& d, bool v) { return d.setDither(v); },
                                 [this](auto& d) { rx().deviceDither_ = d.dither(); }, on, before, rre::Control::Other);
            } else if (text == "sdrplay_lowif" && dynamic_cast<cascade::source::SdrPlaySource*>(rx().device_) != nullptr) {
                // The SDRplay's low-IF choice (G1-13, screen lane S5b): ival[0] 1 on, 0 off. OFF by default and never saved; unproven on a real radio. The first stream is checked and falls back to zero-IF (fact radio.N.sdrplay.lowIfNote).
                const auto withSdr = [](Dev* r, auto&& f) {
                    if (auto* sp = dynamic_cast<cascade::source::SdrPlaySource*>(r)) { f(*sp); }
                };
                auto* sp = dynamic_cast<cascade::source::SdrPlaySource*>(rx().device_);
                if (!sendSwitch(withSdr, [](auto& d, bool v) { return d.setLowIf(v); }, [](auto&) {}, c.ival[0] != 0, sp->lowIfChosen(), rre::Control::Other)) {
                    return refuse(FOXAPI_FAILED, rx().sourceError_.c_str());
                }
                res.applied[0] = sp->lowIfChosen() ? 1.0 : 0.0;
            } else if (text == "soapy_bandwidth" && rx().deviceSoapyPresent_) {
                // The driver's own bandwidth in Hz (num[0]); the driver's range judges it and its readback is what comes back (G1-15a)
                if (!(c.num[0] > 0.0)) { return refuse(FOXAPI_OUT_OF_RANGE, "the bandwidth must be a positive number of Hz"); }
                auto applied = std::make_shared<double>(0.0);
                if (!sendSwitch([](Dev* r, auto&& f) { withSoapyDriver(r, f); }, [applied](auto& d, double v) { return v <= 0.0 || d.setBandwidthHz(v, applied.get()); },
                                [this](auto& d) { soapyFacts(d, rx().deviceSoapyFacts_); }, c.num[0], 0.0, rre::Control::Bandwidth)) {
                    return refuse(FOXAPI_FAILED, rx().sourceError_.c_str());
                }
                res.applied[0] = rx().radioOps_.busy() ? c.num[0] : *applied;
            } else if (text.rfind("soapy:", 0) == 0 && rx().deviceSoapyPresent_) {
                // "soapy:<key>=<value>": one setting of the driver's own list (G1-15b). The driver's type, range and options judge it; its readSetting comes back in the answer's message.
                const std::string body = text.substr(6);
                const std::size_t eq = body.find('=');
                if (eq == std::string::npos || eq == 0) { return refuse(FOXAPI_BAD_ARGUMENT, "a driver setting is written as soapy:<name>=<value>"); }
                auto readback = std::make_shared<std::string>();
                const std::string name = body.substr(0, eq);
                if (!sendSwitch([](Dev* r, auto&& f) { withSoapyDriver(r, f); },
                                [readback, name](auto& d, const std::optional<std::string>& v) { return !v.has_value() || d.writeSetting(name, *v, readback.get()); },
                                [this](auto& d) { soapyFacts(d, rx().deviceSoapyFacts_); }, std::optional<std::string>(body.substr(eq + 1)), std::optional<std::string>(), rre::Control::Other)) {
                    return refuse(FOXAPI_FAILED, rx().sourceError_.c_str());
                }
                if (!rx().radioOps_.busy()) { std::snprintf(res.message, sizeof(res.message), "%s", readback->c_str()); }
            } else if (text == "randomiser" && rx().deviceAdcSwitchesPresent_) {
                const bool before = rx().deviceRandomiser_;
                rx().deviceRandomiser_ = on;
                (void)sendSwitch([](Dev* r, auto&& f) { withAdcSwitches(r, f); }, [](auto& d, bool v) { return d.setRandomiser(v); },
                                 [this](auto& d) { rx().deviceRandomiser_ = d.randomiser(); }, on, before, rre::Control::Other);
            } else {
                return refuse(FOXAPI_UNSUPPORTED, "this radio has no such switch");
            }
            return res;
        }
        case FOXAPP_OP_SET_CONVERTER: {
            if (c.ival[0] < 0 || c.ival[0] > 2) { return refuse(FOXAPI_OUT_OF_RANGE, "no such converter mode"); }
            // Not while a radio is being opened: the setting would land on
            // whichever radio happened to be installed at that instant (the
            // panel greys its controls for the same reason).
            if (rx().deviceOpenPending_) { return refuse(FOXAPI_BUSY, "a radio is still opening"); }
            cascade::core::ConverterSetting s;
            s.mode = static_cast<cascade::core::ConverterMode>(c.ival[0]);
            s.loHz = c.num[0];
            s.inverted = c.ival[1] != 0;
            changeConverter(s);
            return res;
        }
        case FOXAPP_OP_SOUNDCARD_IQ_CENTRE:
            // The sound card panel's I/Q centre: only a record of where the
            // external receiver is tuned, so a card already running IN I/Q
            // MODE takes it at once and the whole receiver follows it; one
            // running in real mode keeps it for the next Open (the panel's
            // form holds it).
            if (!cascade::gui::soundCardCentreAppliesLive(rx().sourceKind_ == "soundcard", soundCardOpenPending_,
                                                          soundCardLive_.format)) {
                return refuse(FOXAPI_NO_CHANGE, "no I/Q sound card is running");
            }
            soundCardLive_.iqCentreHz = c.num[0];
            applyRetuneNow(c.num[0], false);
            return res;
        case FOXAPP_OP_SOUND_CARD_FORM: {
            // THE SOUND CARD PANEL'S WHOLE FORM (engine/stage3b-pre fields-to-
            // commands round 2, docs/engine-stage3.md OPEN item 1): every
            // widget in drawSoundCardControls used to write soundCard_ in
            // place; each now builds the CURRENT form (a local copy read from
            // this same field) with its one changed value and applies the
            // whole thing here, in the same frame - so nothing else in the
            // panel (the rate list, the "Receives..." preview) reads a stale
            // value later in the same draw pass. ival[0] is a bitmask
            // (1 = IqStereo, 2 = channel right, 4 = swapIq, 8 = pickedFromList);
            // num[0] cardRateHz, num[1] iqCentreHz; text "device<0x1F>hostApi" -
            // decoded by the same header that encodes it (soundcard_panel.hpp).
            const cascade::source::SoundCardSettings form = cascade::gui::soundCardFormFromCommand(c, text);
            // THE FIELD MASK (API 0.3 8.10, ival[1]): 0 is the whole form, as before. A set bit names a field the
            // command CARRIES; the others keep the engine's own value - so a control that changed one field cannot
            // write back a stale copy of another a pass changed since it last looked (a worker's open result
            // sets the whole form).
            const std::int64_t mask = c.ival[1];
            if (mask < 0 || mask > FOXAPP_SOUND_CARD_FIELDS_ALL) {
                return refuse(FOXAPI_OUT_OF_RANGE, "no such sound card form field");
            }
            if (mask == 0 || mask == FOXAPP_SOUND_CARD_FIELDS_ALL) {
                soundCard_ = form;
                return res;
            }
            if ((mask & FOXAPP_SOUND_CARD_FIELD_DEVICE) != 0) {
                soundCard_.device = form.device;
                soundCard_.hostApi = form.hostApi;
            }
            if ((mask & FOXAPP_SOUND_CARD_FIELD_FORMAT) != 0) { soundCard_.format = form.format; }
            if ((mask & FOXAPP_SOUND_CARD_FIELD_CHANNEL) != 0) { soundCard_.channel = form.channel; }
            if ((mask & FOXAPP_SOUND_CARD_FIELD_SWAP_IQ) != 0) { soundCard_.swapIq = form.swapIq; }
            if ((mask & FOXAPP_SOUND_CARD_FIELD_PICKED) != 0) { soundCard_.pickedFromList = form.pickedFromList; }
            if ((mask & FOXAPP_SOUND_CARD_FIELD_RATE) != 0) { soundCard_.cardRateHz = form.cardRateHz; }
            if ((mask & FOXAPP_SOUND_CARD_FIELD_CENTRE) != 0) { soundCard_.iqCentreHz = form.iqCentreHz; }
            return res;
        }
        case FOXAPP_OP_SOUND_CARD_PICK: {
            // A CARD CHOSEN FROM THE LIST (API 0.3 8.10; the Source section's Device combo): ival[0] is the
            // SOUND_CARDS entry's id, index + 1. What the pick handler in the window did, now the engine's: the
            // card's name and host API go in and are marked as chosen from this list (so they name exactly this
            // entry, even beside an identical card), the "not connected" line is cleared, and the rate is kept when
            // the new card offers it in the form's format - otherwise the card's own default, otherwise the
            // highest it has.
            if (!soundCardListed_) { return refuse(FOXAPI_NOT_FOUND, "the sound cards have not been listed"); }
            if (c.ival[0] < 1 || c.ival[0] > static_cast<std::int64_t>(soundCardDevices_.size())) {
                return refuse(FOXAPI_NOT_FOUND, "no such sound card entry");
            }
            const cascade::source::SoundCardDevice& d = soundCardDevices_[static_cast<std::size_t>(c.ival[0] - 1)];
            soundCardMissing_.clear();
            soundCard_.device = d.name;
            soundCard_.hostApi = d.hostApi;
            soundCard_.pickedFromList = true;
            const std::vector<cascade::source::SoundCardRate> rates =
                cascade::source::soundCardRatesFor(d, soundCard_.format);
            const bool offered = std::any_of(rates.begin(), rates.end(), [&](const cascade::source::SoundCardRate& r) {
                return r.hz == soundCard_.cardRateHz;
            });
            if (!offered && !rates.empty()) {
                soundCard_.cardRateHz = rates.back().hz;
                for (const cascade::source::SoundCardRate& r : rates) {
                    if (r.hz == d.defaultRateHz) { soundCard_.cardRateHz = r.hz; }
                }
            }
            return res;
        }

        // --- the recorder ----------------------------------------------------------
        case FOXAPI_OP_RECORD_IQ:
            if (on) {
                if (rx().iqRecorder_.recording()) { return refuse(FOXAPI_NO_CHANGE, "already recording"); }
                if (!startIqRecording()) { return refuse(FOXAPI_FAILED, "the recording could not start"); }
            } else {
                stopIqRecording();
            }
            return res;
        case FOXAPI_OP_RECORD_AUDIO:
            if (on) {
                if (rx().audioRecorder_.recording()) { return refuse(FOXAPI_NO_CHANGE, "already recording"); }
                if (!startAudioRecording()) { return refuse(FOXAPI_FAILED, "the recording could not start"); }
            } else {
                stopAudioRecording();
            }
            return res;

        // --- bookmarks ------------------------------------------------------------------
        case FOXAPI_OP_BOOKMARK_ADD:
            // The new bookmark's id, as the API's result carries it (stage 4).
            res.applied[0] = static_cast<double>(addBookmarkHere(text));
            return res;
        case FOXAPI_OP_BOOKMARK_TUNE:
        case FOXAPI_OP_BOOKMARK_REMOVE:
        case FOXAPI_OP_BOOKMARK_FAVOURITE: {
            // BY ID, re-found in the LIVE list: the list may have moved since
            // the command was made (an import, a browser's add).
            const std::size_t i = freqMgr_.indexOfId(static_cast<std::uint64_t>(c.ival[0]));
            if (i >= freqMgr_.list().size()) { return refuse(FOXAPI_NOT_FOUND, "no such bookmark"); }
            if (c.op == FOXAPI_OP_BOOKMARK_TUNE) {
                const cascade::core::Bookmark b = freqMgr_.list()[i];
                tuneToBookmark(b);
            } else if (c.op == FOXAPI_OP_BOOKMARK_REMOVE) {
                freqMgr_.removeAt(i);
                saveBookmarks();
            } else {
                cascade::core::Bookmark b = freqMgr_.list()[i];
                b.favourite = c.ival[1] != 0;
                freqMgr_.updateAt(i, b);
                saveBookmarks();
            }
            return res;
        }
        case FOXAPI_OP_BOOKMARK_REMOVE_GROUP: {
            // A group nothing is in is NOT_FOUND, and changes nothing (stage 4).
            bool any = false;
            for (const cascade::core::Bookmark& b : freqMgr_.list()) { any = any || b.group == text; }
            if (!any) { return refuse(FOXAPI_NOT_FOUND, "no bookmark is in that group"); }
            // THE MONITOR IS PLAYING THIS PRESET (0.99.66 review, stub campaign B6): with its group gone the next pass would cut the blocks
            // again from "every ticked row" of the WHOLE list - a different set of channels from the one the user chose - or, with none
            // ticked, stop it with no reason. It stops here instead, saying why, BEFORE the rows go (the heard time goes into them first).
            if ((airbandListening_ || airbandStartPending_) && airbandGroup_ == text) {
                airbandStop(tr("Stopped: the preset was removed."));
            }
            if (airbandGroup_ == text) { airbandGroup_.clear(); }
            const std::size_t n = freqMgr_.removeGroup(text);
            bookmarkImportNote_ = cascade::core::formatText(tr("Removed %zu from \"%s\""), n, text.c_str());
            saveBookmarks();
            res.applied[0] = static_cast<double>(n);
            return res;
        }
        case FOXAPP_OP_BOOKMARK_IMPORT_FILE:
            if (text.empty()) { return refuse(FOXAPI_BAD_ARGUMENT, "no file named"); }
            // THE READ IS A WORKER'S (stub campaign B19): the answer is that it is under way. What it found - rows, or the sentence of a file
            // that would not open - is the note and fact.bookmarks.import.* when the worker has answered, a pass or more later. (Stub campaign B8
            // answered FAILED here, from a read on the pass, and the window opened its "Import a frequency list" window on that answer; it opens
            // it on fact.bookmarks.import.ok "0" now.)
            importBookmarkFile(text);
            return res;
        case FOXAPP_OP_BOOKMARK_EXPORT: {
            // ival[0] 0: the ids of the bookmarks the section shows, by the long-text channel; 1: the name of a preset (a bookmark group), whose
            // rows go out as a CSV (stub campaign B19). The engine writes the file, ON A WORKER (see exportBookmarks): the answer is that it is
            // under way, and the note - or, for a preset, fact.bookmarks.export.* - says where it went, or that it could not.
            if (c.ival[0] != 0 && c.ival[0] != 1) { return refuse(FOXAPI_OUT_OF_RANGE, "ival[0] is 0 (SDR# for ids) or 1 (a preset as CSV)"); }
            const bool preset = c.ival[0] == 1;
            const std::int32_t st = exportBookmarks(text, preset);
            if (st == FOXAPI_BAD_ARGUMENT) { return refuse(st, preset ? "no preset named" : "no bookmark ids named"); }
            if (st == FOXAPI_NOT_FOUND) { return refuse(st, preset ? "that preset has no rows" : "none of those bookmarks exists"); }
            if (st == FOXAPI_NO_CHANGE) { return refuse(st, "an export is already being written"); }
            if (st != FOXAPI_OK) { return refuse(st, "the file could not be written"); }
            return res;
        }

        // --- the scanner -------------------------------------------------------------------
        case FOXAPI_OP_SCANNER_RUN:
            if (on) {
                // The range travels with the command and is kept as the
                // scanner's stored range; configure() sanitizes it (swaps a
                // reversed range, floors the step) whoever sent it.
                scanStartMhz_ = c.num[0] / 1.0e6;
                scanStopMhz_ = c.num[1] / 1.0e6;
                scanStepKhz_ = c.num[2] / 1.0e3;
                // A RANGE SCAN leaves list mode (the range travelled with the command: it is what was asked), and one radio takes one plan -
                // the Airband monitor stands down (stub campaign B6).
                scanTicked_ = false;
                WireA::of(*this).planOff();   // wire-a: a range scan ends plan mode
                if ((airbandListening_ || airbandStartPending_) && airbandSlot_ == scopedSlot()) { airbandStop(std::string()); }   // (0.99.121: the monitor on another radio is left alone)
                // ONE SCANNER, BOUND TO THE RADIO IT WAS STARTED ON: started on another radio, it moves there (it stops first, so it does not tune the
                // radio it left).
                if (scanner_.active() && scannerSlot_ != scopedSlot()) { scanner_.stop(); }
                scannerSlot_ = scopedSlot();
                configureScanner();
                scanner_.start(clockS() * 1000.0);
            } else {
                scanner_.stop();
            }
            return res;
        case FOXAPI_OP_SCANNER_SKIP:
            if (!scanner_.active()) { return refuse(FOXAPI_NO_CHANGE, "the scanner is not running"); }
            scanner_.skip();
            scannerHasExpected_ = false;
            return res;
        case FOXAPI_OP_SCANNER_CONFIG:
            scanDwellMs_ = c.num[0];
            scanHoldMs_ = c.num[1];
            scanResumeMs_ = c.num[2];
            scanListenMs_ = c.num[3];
            // A running scan takes the new timings at once (the panel's own
            // commit-on-deactivate rule).
            if (scanner_.active()) { configureScanner(); }
            return res;
        case FOXAPP_OP_SCANNER_RANGE:
            if ((c.ival[0] & 1) != 0) { scanStartMhz_ = c.num[0] / 1.0e6; }
            if ((c.ival[0] & 2) != 0) { scanStopMhz_ = c.num[1] / 1.0e6; }
            if ((c.ival[0] & 4) != 0) { scanStepKhz_ = c.num[2] / 1.0e3; }
            // Only the panel reconfigures a running scan; a browser's range
            // is stored for the next start, as it always was.
            if ((c.ival[0] & 8) != 0 && scanner_.active()) { configureScanner(); }
            return res;
        case FOXAPP_OP_SCANNER_LIST: {
            std::string why;
            const std::int32_t st = applyScannerListOp(c, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }
        // --- the Airband monitor and the frequency list's ticks (stub campaign B6, docs/api-0.3-additions.md 9.6) ----------------------
        case FOXAPP_OP_AIRBAND: {
            std::string why;
            const std::int32_t st = applyAirbandOp(c, text, res, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }
        // --- AUTOMATIC SQUELCH (stub campaign B12, docs/api-0.3-additions.md 9.9) -------------------------------------------------------
        case FOXAPP_OP_SET_SQUELCH_AUTO: {
            std::string why;
            const std::int32_t st = applySquelchAutoOp(c, res, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }
        case FOXAPP_OP_BOOKMARK_TICK: {
            std::string why;
            const std::int32_t st = applyBookmarkTick(c, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }
        case FOXAPP_OP_BOOKMARK_ADD_ROWS: {
            std::string why;
            const std::int32_t st = applyBookmarkAddRows(c, text, res, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }
        case FOXAPP_OP_BOOKMARK_GROUP: {
            std::string why;
            const std::int32_t st = applyBookmarkGroup(c, text, res, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }
        // --- the waterfall's markers (stub campaign B10, docs/api-0.3-additions.md 9.8) ---------------------------------------------
        case FOXAPP_OP_MARKER_DROP:
        case FOXAPP_OP_MARKER_REMOVE:
        case FOXAPP_OP_MARKER_CLEAR:
        case FOXAPP_OP_MARKER_NOTE: {
            std::string why;
            const std::int32_t st = applyMarkerOp(c, text, res, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }

        // --- timed recordings (docs/API.md 6.23, engine_schedule.cpp) ------------------------------------------------------------
        case FOXAPP_OP_SCHEDULE_SET:
        case FOXAPP_OP_SCHEDULE_REMOVE:
        case FOXAPP_OP_SCHEDULE_ENABLE:
        case FOXAPP_OP_SCHEDULE_RUN_NOW:
        case FOXAPP_OP_SCHEDULE_SKIP:
        case FOXAPP_OP_SCHEDULE_FROM_HINT: {
            std::string why;
            const std::int32_t st = applyScheduleOp(c, text, res, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }
        // --- macros (engine_macros.cpp) --------------------------------------------------------
        case FOXAPP_OP_MACRO_RUN:
        case FOXAPP_OP_MACRO_STOP:
        case FOXAPP_OP_MACRO_RELOAD: {
            std::string why;
            const std::int32_t st = applyMacroOp(c, text, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }

        // --- decoders and plugins ------------------------------------------------------------
        case FOXAPI_OP_DECODER_START:
        case FOXAPI_OP_DECODER_STOP: {
            if (text.empty()) { return refuse(FOXAPI_BAD_ARGUMENT, "no plugin named"); }
            // A name that is neither installed nor recorded as stopped is
            // NOT_FOUND (API.md 9), not a stop recorded against a name
            // nothing carries (engine stage 4). A START of a name recorded
            // as stopped is kept: it is how a stop outlives its plugin's
            // removal and is cleared again.
            bool known = false;
            for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
                known = known || cascade::core::pluginKey(lp) == text;
            }
            if (!known && !(c.op == FOXAPI_OP_DECODER_START && pluginIsStopped(text))) {
                return refuse(FOXAPI_NOT_FOUND, "no plugin with that name is installed");
            }
            setPluginStopped(text, c.op == FOXAPI_OP_DECODER_STOP);
            return res;
        }
        case FOXAPI_OP_DECODER_STOP_ALL:
            for (const std::string& key :
                 cascade::gui::stopAllKeys(runnableDecoders(), rx().pipeline_.running())) {
                setPluginStopped(key, true);
            }
            return res;
        case FOXAPP_OP_DECODER_STOP_LIST: {
            // THE KEYS THE USER WAS SHOWN: STOP ALL's from the frame it was
            // drawn, the mute dialog's from when it opened - never "whatever
            // is running now".
            const std::vector<std::string> keys = linesOf(text);
            if (c.ival[0] == 1) {
                stopMutingPlugins(keys);
            } else {
                for (const std::string& key : keys) { setPluginStopped(key, true); }
            }
            return res;
        }
        case FOXAPI_OP_PLUGIN_PRESET: {
            // RE-READ FROM THE PLUGIN, never trusted from the press: count()
            // and get() are asked again and the preset re-validated, so the
            // only numbers that reach the receiver are ones the plugin itself
            // just produced. Named by display name (the web remote) or by
            // module file name (the preset bars).
            for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
                if (lp.name != text && cascade::core::pluginKey(lp) != text) { continue; }
                cascade::core::fault::Slot* const presetSlot = cascade::core::fault::slotFor(cascade::core::pluginKey(lp));
                const std::uint32_t n = (lp.preset != nullptr) ? cascade::core::calls::presetCount(presetSlot, lp.preset) : 0u;
                const auto idx = static_cast<std::uint32_t>(c.ival[0]);
                CascadePreset ps{};
                ps.structSize = static_cast<std::uint32_t>(sizeof(CascadePreset));
                const bool fetchedOk = c.ival[0] >= 0 && lp.preset != nullptr && idx < n &&
                                       cascade::core::calls::presetGet(presetSlot, lp.preset, idx, &ps) == 1;
                if (!cascade::gui::presetRequestStillValid(true, n, kMaxPresetsPerPlugin, idx,
                                                            fetchedOk, ps)) {
                    return refuse(FOXAPI_NOT_FOUND, "no such preset");
                }
                applyPluginPreset(lp, ps);
                return res;
            }
            return refuse(FOXAPI_NOT_FOUND, "no such plugin");
        }
        case FOXAPP_OP_USER_PRESET_APPLY: {
            // One of the user's own, re-read by ordinal: forgotten since the
            // press is a no-op.
            for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
                if (cascade::core::pluginKey(lp) != text) { continue; }
                const std::vector<cascade::core::UserPreset> mine = userPresetsForPlugin(lp);
                if (c.ival[0] < 0 || static_cast<std::size_t>(c.ival[0]) >= mine.size()) {
                    return refuse(FOXAPI_NOT_FOUND, "no such preset");
                }
                const CascadePreset ps =
                    cascade::gui::userPresetToCascade(mine[static_cast<std::size_t>(c.ival[0])]);
                if (!cascade::gui::presetIsValid(ps)) { return refuse(FOXAPI_NOT_FOUND, "no such preset"); }
                applyPluginPreset(lp, ps);
                return res;
            }
            return refuse(FOXAPI_NOT_FOUND, "no such plugin");
        }
        case FOXAPI_OP_USER_PRESET_SAVE:
            applyUserPresetEdit({PendingUserPresetEdit::Op::Save, text, 0});
            return res;
        case FOXAPP_OP_USER_PRESET_FORGET_AT:
            if (c.ival[0] < 0) { return refuse(FOXAPI_OUT_OF_RANGE, "no such preset"); }
            applyUserPresetEdit(
                {PendingUserPresetEdit::Op::Forget, text, static_cast<std::size_t>(c.ival[0])});
            return res;
        case FOXAPP_OP_PLUGIN_RUN_MODE: {
            // ONE PLUGIN'S RUN STATE (0.99.73; the Fitted modules window's KEEP RUNNING tick): the plugin's instances are started or stopped
            // alone. A name no installed plugin carries and no run state records is NOT_FOUND, as DECODER_START's is; an AUTO for an id the
            // map holds is how a stale entry is cleared.
            if (text.empty()) { return refuse(FOXAPI_BAD_ARGUMENT, "no plugin named"); }
            if (c.ival[0] < 0 || c.ival[0] > 2) { return refuse(FOXAPI_OUT_OF_RANGE, "no such run state"); }
            bool known = pluginRun_.find(cascade::core::pluginRunId(text)) != pluginRun_.end();
            for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
                known = known || cascade::core::pluginKey(lp) == text;
            }
            if (!known) { return refuse(FOXAPI_NOT_FOUND, "no plugin with that name is installed"); }
            setPluginRun(text, c.ival[0] == 1 ? cascade::core::PluginRun::Always
                               : c.ival[0] == 2 ? cascade::core::PluginRun::Stopped
                                                : cascade::core::PluginRun::Auto);
            return res;
        }
        case FOXAPP_OP_PLUGIN_REENABLE: {
            // THE FOURTH LOCK (the table refuses a REMOTE sender at submit, and the API gives no remote session the grant): where it is applied.
            if (commandFromRemote_) { return refuse(FOXAPI_DENIED, "the application's own commands are for sessions on this machine"); }
            if (text.empty()) { return refuse(FOXAPI_BAD_ARGUMENT, "no plugin named"); }
            const std::string id = cascade::core::pluginRunId(text);
            bool known = false;
            for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
                known = known || cascade::core::pluginRunId(cascade::core::pluginKey(lp)) == id;
            }
            known = known || containment_.recordOf(id) != nullptr;
            if (!known) { return refuse(FOXAPI_NOT_FOUND, "no plugin with that name is installed"); }
            std::string why;
            if (!reenablePlugin(text, why)) {
                res.status = FOXAPI_NO_CHANGE;
                return res;
            }
            return res;
        }
        case FOXAPP_OP_IMAGE_PRESS: {
            // A CLICK ON A PLUGIN'S PICTURE (the 0.99.100 merge, docs/api-0.3-additions.md 9.18): the window used to call the runner itself; the window cannot call a
            // plugin, so the engine does, through the runner's guarded press. A remote session is refused at submit (the general rule for application ops) and here.
            if (commandFromRemote_) { return refuse(FOXAPI_DENIED, "the application's own commands are for sessions on this machine"); }
            if (text.empty()) { return refuse(FOXAPI_BAD_ARGUMENT, "no plugin named"); }
            if (c.ival[0] < 0 || c.ival[1] < 0 || c.ival[0] > 0xFFFFFFFFll || c.ival[1] > 0xFFFFFFFFll) {
                return refuse(FOXAPI_OUT_OF_RANGE, "a click is a position inside the picture");
            }
            bool pressed = false;
            forEachRunner([&](cascade::core::PluginRunner& r) {
                pressed = pressed || r.imagePress(text, static_cast<std::uint32_t>(c.ival[0]), static_cast<std::uint32_t>(c.ival[1]));
            });
            if (!pressed) {
                res.status = FOXAPI_NO_CHANGE;   // nothing was delivered: no such picture, no input, an inert picture, outside it, or the plugin is switched off
            }
            return res;
        }
        case FOXAPP_OP_PLUGIN_PRESSURE: {
            const std::int32_t status = pluginPressureOp(c.ival[0], c.ival[1], text);
            if (status == FOXAPI_NO_CHANGE) { return refuse(status, c.ival[0] <= 2 ? "that offer has gone" : "already so"); }
            return res;
        }
        case FOXAPP_OP_PLUGIN_USE:
            // What the window shows of each plugin (the whole table; empty clears it). Applied here, at the head of the pass; the lifecycle
            // step of THIS pass reads it - the window's signal is one pass late by design, the wake is not later still.
            applyPluginUse(text);
            return res;
        case FOXAPP_OP_RETUNE_UNDO:
            return retuneUndoOp(res);
        case FOXAPP_OP_PLUGIN_AUTO_PRESET:
            maybeAutoPreset(text, c.ival[0] == 1 ? "window opened" : "started", /*pin=*/c.ival[0] != 1);
            return res;
        case FOXAPI_OP_PLUGIN_GRANT:
            if (c.ival[0] == 1) {
                setPluginTuneAllowed(text, c.ival[1] != 0);
            } else if (c.ival[0] == 2) {
                setPluginSettingsAllowed(text, c.ival[1] != 0);
            } else {
                return refuse(FOXAPI_OUT_OF_RANGE, "no such grant");
            }
            return res;
        case FOXAPI_OP_PLUGIN_COMMAND:
            // Queued for the plugin to take with poll_command; nothing of the
            // plugin's runs here.
            if (c.ival[0] < 0 || !pluginApi_->pressCommand(text, static_cast<std::uint32_t>(c.ival[0]))) {
                return refuse(FOXAPI_NOT_FOUND, "no such command key");
            }
            return res;
        case FOXAPI_OP_PLUGIN_MUTE:
            for (const cascade::core::LoadedPlugin& lp : pluginHost_.plugins()) {
                if (cascade::core::pluginKey(lp) != text) { continue; }
                setPluginMutes(lp, on);
                return res;
            }
            return refuse(FOXAPI_NOT_FOUND, "no such plugin");
        case FOXAPI_OP_PLUGIN_RESCAN:
            rescanPlugins();
            return res;
        case FOXAPI_OP_STORE_FETCH:
            startCatalogFetch();
            return res;
        case FOXAPI_OP_STORE_INSTALL: {
            // The legal notice must be acknowledged explicitly, and the gate
            // is the ONE predicate the store window's FIT key uses too.
            //
            // THE ENTRY IS NAMED BY ITS CATALOGUE KEY (0.99.74, stub campaign B3): the id for an official plugin - so every caller that
            // ever named one is unchanged - and "<id>@<site label>" for a plugin from a site the user added.
            //
            // A PLUGIN FROM A SITE IS FITTED FROM THE DESKTOP STORE ONLY: its page, its notice and the tick under it are what stand between
            // a stranger's native code and this machine, and a request from a browser cannot have read any of them. So a REMOTE session -
            // the web page's own is one - is refused it, however it names it (by key, or by the bare id the page lists: an id is unique in
            // the merged list, so that names exactly one entry) and whatever acknowledgement it sends. The refusal is the same sentence
            // the web page's catalogue rows carry (fillStatusLists).
            for (int i = 0; i < static_cast<int>(catalog_.size()); ++i) {
                const cascade::core::PluginCatalogEntry& ce = catalog_[static_cast<std::size_t>(i)];
                const bool byKey = cascade::core::PluginRepo::catalogueKey(ce.source, ce.id) == text;
                if (!byKey && !(commandFromRemote_ && ce.id == text)) { continue; }
                if (commandFromRemote_ && !ce.source.empty()) {
                    installError_ = kSitePluginDesktopOnly;
                    return refuse(FOXAPI_DENIED, "plugins from sites you added can only be fitted from the plugin store on this computer");
                }
                const std::string blocked = pluginInstallBlockedReason(i, on);
                if (!blocked.empty()) {
                    installError_ = blocked;
                    return refuse(FOXAPI_DENIED, "the install was refused");
                }
                // THE NEWEST VERSION (0.99.118): the press reads the catalogue first and fits what the fresh list names (beginPress). num[0] != 0: go on with
                // the list in hand.
                PressRun run;
                run.kind = PressRun::Kind::Install;
                run.key = cascade::core::PluginRepo::catalogueKey(ce.source, ce.id);
                run.acknowledged = on;
                run.listInHand = c.num[0] != 0.0;
                (void)beginPress(std::move(run));
                return res;
            }
            // English, as every reason in installError_ is; the pages
            // translate it where they draw it (gui::trStoredReason).
            installError_ = FOX_TR_NOOP("no catalogue entry with that id; fetch the "
                                        "catalogue and try again");
            return refuse(FOXAPI_NOT_FOUND, "no catalogue entry with that id");
        }
        case FOXAPP_OP_STORE_UPDATE: {
            // The plan is looked up again rather than captured with the key:
            // planUpdates' entries point INTO catalog_.
            for (const cascade::core::PluginUpdate& u : plannedPluginUpdates()) {
                if (cascade::core::PluginRepo::catalogueKey(u.source, u.id) != text) { continue; }
                // THE NEWEST VERSION (0.99.118): read first, then the update the fresh list plans (beginPress).
                PressRun run;
                run.kind = PressRun::Kind::Update;
                run.key = text;
                run.listInHand = c.num[0] != 0.0;
                (void)beginPress(std::move(run));
                return res;
            }
            return refuse(FOXAPI_NOT_FOUND, "no update planned for that plugin");
        }
        // --- the store's sites, pictures and clean-up (stub campaign B3, docs/api-0.3-additions.md 9.4) ------------------------------
        case FOXAPP_OP_STORE_SITE: {
            siteError_.clear();
            if (catalogPending_ || installPending_ || screenshotPending_ || cleanupPending_) {
                return refuse(FOXAPI_BUSY, "a transfer is already in progress");
            }
            if (c.ival[0] == 1) {
                // REMOVE. A site that is not listed changes nothing.
                if (std::find(pluginSites_.begin(), pluginSites_.end(), text) == pluginSites_.end()) {
                    return refuse(FOXAPI_NOT_FOUND, "no such site in the list");
                }
                removePluginSite(text);
                return res;
            }
            if (c.ival[0] != 0) { return refuse(FOXAPI_OUT_OF_RANGE, "ival[0] is 0 (add) or 1 (remove)"); }
            // ADD, only with the consent: the box that says what a site is (docs/THIRD-PARTY-SITES.md) was ticked. Nothing is read or written
            // without it.
            if (c.ival[1] == 0) {
                siteError_ = "the box that says what a plugin site is was not ticked";
                return refuse(FOXAPI_DENIED, siteError_.c_str());
            }
            std::string why;
            if (!addPluginSite(text, why)) {
                siteError_ = why;
                return refuse(FOXAPI_BAD_ARGUMENT, why.c_str());
            }
            return res;
        }
        case FOXAPP_OP_STORE_PICTURES_WANT:
            if (catalogIndexByKey(text) < 0) { return refuse(FOXAPI_NOT_FOUND, "no catalogue entry with that key"); }
            requestScreenshots(text, on);
            return res;
        case FOXAPP_OP_PLUGIN_SETTING_EDIT: {
            // A PLUGIN'S SETTINGS FORM, edited (stub campaign B9; engine_plugin_settings.cpp): the verdict is the answer's applied[0], whether or not it
            // was accepted - the window snaps a refused box back from it.
            double verdict = 0.0;
            std::string why;
            const std::int32_t st = applyPluginSettingEdit(text, verdict, why);
            res.applied[0] = verdict;
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            return res;
        }
        case FOXAPP_OP_STORE_CLEAN_OLD:
            if (c.ival[0] != 0 && c.ival[0] != 1) { return refuse(FOXAPI_OUT_OF_RANGE, "ival[0] is 0 (clean up) or 1 (remove one orphaned file)"); }
            if (catalogPending_ || installPending_ || screenshotPending_ || cleanupPending_) {
                return refuse(FOXAPI_BUSY, "a transfer is already in progress");
            }
            if (c.ival[0] == 0) {
                cleanUpOldVersionsConfirmed();
            } else {
                removeOrphanedPlugin(text);
            }
            return res;
        case FOXAPP_OP_STREET_MAPS:
            ownPluginsDue_ = streetMapsDir_.empty() ? 0u : ~0u;
            return res;
        case FOXAPI_OP_STORE_REMOVE:
            removeInstalledPlugin(text);
            return res;
        case FOXAPP_OP_STORE_REMOVE_BLOCKED:
            removeBlockedPlugin(text);
            return res;
        case FOXAPI_OP_STORE_CANCEL:
            pluginRepo_.cancel();
            return res;
        case FOXAPI_OP_STORE_UPDATE_ALL:
            // The API's form: no per-module tick to carry. (0.99.118: read the catalogue first, then plan from the fresh list - beginPress.)
            {
                PressRun run;
                run.kind = PressRun::Kind::AddAll;
                run.acknowledged = on;
                run.listInHand = c.num[0] != 0.0;
                (void)beginPress(std::move(run));
            }
            return res;
        case FOXAPP_OP_STORE_ADD_ALL:
            // The store window's key: the ADD ALL tick, and the one module
            // whose own notice tick is on (OPEN 5).
            // ival[1] 1 (stub campaign B4): the UPDATE ALL key - the same queue, updates only. (0.99.118: read first - beginPress.)
            {
                PressRun run;
                run.kind = PressRun::Kind::AddAll;
                run.acknowledged = on;
                run.ackId = text;
                run.updatesOnly = c.ival[1] != 0;
                run.listInHand = c.num[0] != 0.0;
                (void)beginPress(std::move(run));
            }
            return res;

        // --- the patch page ---------------------------------------------------------------------
        case FOXAPI_OP_PATCH_RUN:
            if (on == patchRunning_) { return refuse(FOXAPI_NO_CHANGE, "already so"); }
            patchPressStart();
            return res;
        case FOXAPI_OP_PATCH_ALL_OFF:
            patchAllOff();
            return res;

        // --- vehicle mode (CV1c): receive only, and the watchdog's own reopen ------------------------
        case FOXAPP_OP_RECEIVE_ONLY: {
            if (c.ival[0] != 0 && c.ival[0] != 1) { return refuse(FOXAPI_OUT_OF_RANGE, "receive only is 0 off or 1 on"); }
            const bool hold = c.ival[0] == 1;
            res.applied[0] = hold ? 1.0 : 0.0;
            if (hold == receiveOnly_) { return refuse(FOXAPI_NO_CHANGE, "receive only is that already"); }
            receiveOnly_ = hold;
            if (hold) {
                // EVERY KEY UP NOW: the rules end theirs and the plugin's window closes (endKeyFromEngine), and the transmitter's own levels are dropped here as well,
                // so nothing waits for the end of the pass.
                api_->endKeyFromEngine("the engine is held to receive only");
                transmitter_.setLatched(false);
                transmitter_.setPttHeld(false);
                transmitter_.setPluginKey(false);
                transmitter_.releaseRemote("the engine is held to receive only");
            }
            return res;
        }
        case FOXAPP_OP_UNATTENDED_SELECT: {
            if (c.ival[0] < 1) { return refuse(FOXAPI_OUT_OF_RANGE, "the try is numbered from 1"); }
            // SELECT_SOURCE, with its refusals and its answer, marked so that the open it launches asks nobody anything.
            FoxCommand select = c;
            select.op = FOXAPI_OP_SELECT_SOURCE;
            select.ival[0] = 0;
            unattendedAttempt_ = static_cast<int>(std::min<std::int64_t>(c.ival[0], 1000000));
            FoxCommandResult done = applyCommand(select, longText);
            unattendedAttempt_ = 0;
            done.op = c.op;
            return done;
        }

        // --- the transmitter (the local key is not a command in stage 1) --------------
        case FOXAPI_OP_TX_OPEN:
            if (receiveOnly_) { return refuse(FOXAPI_DENIED, "held to receive only: nothing may key"); }
            // AN ADDRESS OR NOTHING (round 3 fix): an empty id used to keep
            // whatever transmitArgs_ held and open THAT, so clearing the
            // Transmit box and pressing Open opened the previous board - one
            // the box no longer showed, on the page whose whole point is
            // knowing what is about to radiate.
            if (text.find_first_not_of(" \t") == std::string::npos) {
                return refuse(FOXAPI_BAD_ARGUMENT, "no transmitter address given");
            }
            // ONE OPEN AT A TIME: the connect is on a worker, so a second press does not queue a second connect behind the first (freeze diagnosis P2).
            // Refused before anything is changed, so the pending open's address and the key stay as they were.
            if (txOpenPending_) { return refuse(FOXAPI_BUSY, "the transmitter is still opening"); }
            if (txOpenEnding_->load() > 0) { return refuse(FOXAPI_BUSY, "the transmitter's previous open is still ending"); }
            // A KEY NEVER SURVIVES A TRANSMITTER CHANGE (API 0.2).
            api_->endKeyFromEngine("the transmitter was changed");
            transmitArgs_ = text;
            openTransmitRadio();
            // The network open is on its worker: the answer (opened, or the error text) is published by a later pass (pollTransmitOpen).
            if (!txOpenPending_ && !transmitter_.haveSink()) { return refuse(FOXAPI_FAILED, "the transmitter did not open"); }
            return res;
        case FOXAPI_OP_TX_CLOSE:
            api_->endKeyFromEngine("the transmitter was closed");
            abandonTransmitOpen();   // a connect still pending is not wanted any more: its answer is dropped
            closeTransmitRadio();
            return res;
        case FOXAPP_OP_SET_TRANSMIT_PAGE_OPEN:
            // THE PAGE OPEN FLAG (engine/stage3b-pre 2b): which page the
            // window shows. Since stage 4 it gates NO key - the remote key
            // needs the local operator's explicit consent (TX_REMOTE_ARM from
            // the window's session, the page's "Allow remote transmit"
            // switch), and the window withdraws it, and releases its own key,
            // when the page closes.
            transmitOpen_ = on;
            if (on && transmitArgs_.empty()) {
                // THE ADDRESS IS SEEDED FOR THE EYE (engine/stage3b-pre
                // fields-to-commands round 2, moved from the window's own
                // per-frame seed): doing it only inside the open left the
                // field BLANK on the page, so the panel offered no answer at
                // all to "which board would this be?" until after somebody
                // had already pressed Open.
                transmitArgs_ = transmitArgsSeed();
            }
            return res;
        case FOXAPI_OP_TX_PTT:
            // REFUSED, NOT HANDLED (stage 5d). The key is decided by the key rules for a SESSION (core/tx_key_rules.hpp), in that session's
            // place in the table's queues - ApiHostImpl::apply, which never calls this function for it. The browser's PTT used to arrive
            // here (the web remote's private fake session, ApiHost::webRemotePtt); it is the web server's engine session's now, like any
            // other client's, and nothing that reaches applyCommand can speak for a session: a TX_PTT here has no sender to judge, no
            // consent to check and no hold to buy, so it is refused rather than guessed at. (Kept as a refusal and not deleted so that a
            // caller that has not heard is told, not left to the "no such operation" of the default arm.)
            return refuse(FOXAPI_DENIED, "the transmit key is pressed through a session, not applied directly");
        case FOXAPP_OP_TX_PLUGIN_ARM:
            // REFUSED, NOT HANDLED, as a PTT is: the arming window belongs to a SESSION (its lease: ApiHostImpl::apply calls txPluginArmOp for the sender it knows), and nothing that
            // reaches applyCommand speaks for one (stub campaign B13).
            return refuse(FOXAPI_DENIED, "the arming window is opened through a session, not applied directly");
        case FOXAPP_OP_RADIO_SLOW: {
            const int radio = static_cast<int>(c.num[0]);
            if (radio < 1 || radio > static_cast<int>(kMaxReceivers) || !receiverLive(static_cast<std::uint32_t>(radio))) {
                return refuse(FOXAPI_NOT_FOUND, "no such radio");
            }
            if (c.ival[0] < FOXAPP_RADIO_SLOW_KEEP_WAITING || c.ival[0] > FOXAPP_RADIO_SLOW_SERVICE_RESTARTED) { return refuse(FOXAPI_OUT_OF_RANGE, "no such choice"); }
            const RadioWork onThatRadio(*this, static_cast<std::size_t>(radio - 1));
            const std::int32_t status = radioSlowChoice(static_cast<int>(c.ival[0]), static_cast<std::uint64_t>(c.ival[1]));
            if (status == FOXAPI_NO_CHANGE) { return refuse(status, "that banner has gone"); }
            if (status != FOXAPI_OK) { return refuse(status, "not a choice for this radio"); }
            return res;
        }
        case FOXAPP_OP_TX_DATA_FLAT:
            if (commandFromRemote_) { return refuse(FOXAPI_DENIED, "the application's own commands are for sessions on this machine"); }
            if (c.ival[0] != 0 && c.ival[0] != 1) { return refuse(FOXAPI_OUT_OF_RANGE, "0 or 1"); }
            txDataFlat_ = on;
            transmitter_.setDataFlat(txDataFlat_);
            res.applied[0] = txDataFlat_ ? 1.0 : 0.0;
            return res;
        case FOXAPP_OP_PLUGIN_TX_GRANT: {
            // THE TRANSMIT GRANT (stub campaign B13): LOCAL sessions only. The table refuses a REMOTE sender three ways at submit; this is the fourth, where it is applied, for any
            // path that reaches here with the remote flag set (ApiHostImpl::apply sets it around every call).
            if (commandFromRemote_) { return refuse(FOXAPI_DENIED, "the application's own commands are for sessions on this machine"); }
            if (c.ival[0] != 0 && c.ival[0] != 1) { return refuse(FOXAPI_OUT_OF_RANGE, "0 revokes, 1 grants"); }
            std::string why;
            const std::int32_t st = applyPluginTxGrantOp(text, on, why);
            if (st != FOXAPI_OK) { return refuse(st, why.c_str()); }
            res.applied[0] = on ? 1.0 : 0.0;
            return res;
        }
        case FOXAPI_OP_TX_SET_MODE:
            if (c.ival[0] < 0 || c.ival[0] >= cascade::dsp::kTxModeCount) {
                return refuse(FOXAPI_OUT_OF_RANGE, "no such transmit mode");
            }
            transmitModeIndex_ = static_cast<int>(c.ival[0]);
            transmitter_.setMode(cascade::dsp::txModeFromIndex(transmitModeIndex_));
            return res;
        case FOXAPI_OP_TX_SET_FREQUENCY:
            // THE FREQUENCY IS HELD WHILE KEYED (the owner's decision of 2026-11-02; core/transmitter.hpp): an operation that exists to SET the transmit frequency is
            // refused, with the reason, rather than recorded and not done - the answer the page shows is the truth about the radio. Nothing is stored: said again
            // after the key is up, it takes effect then.
            if (transmitter_.frequencyHeld()) { return refuse(FOXAPI_BUSY, "the transmitter is keyed: its frequency is held until the key is released"); }
            // Where a SPLIT transmitter goes; with SPLIT off it follows the
            // receiver's dial and this is kept for when it is turned on.
            transmitSplitHz_ = c.num[0];
            followTransmitFrequency();
            return res;
        case FOXAPI_OP_TX_SET_SPLIT:
            // SPLIT chooses which frequency the transmitter is on, so it is the same operation (see TX_SET_FREQUENCY): refused while keyed, in either direction.
            if (transmitter_.frequencyHeld()) { return refuse(FOXAPI_BUSY, "the transmitter is keyed: its frequency is held until the key is released"); }
            transmitSplit_ = on;
            // Going INTO split starts from the frequency the command carries
            // (the page sends the receiver's dial), so the first thing that
            // happens is never a jump; coming out follows the receiver again.
            // (While the transmitter is held the page's "receiver's dial" is somewhere the radio went by itself, this move or an earlier one: SPLIT starts where the
            // transmitter is instead.)
            if (transmitSplit_) { transmitSplitHz_ = txDial_.held ? txDial_.goodHz : c.num[0]; }
            followTransmitFrequency();
            return res;
        case FOXAPI_OP_TX_SET_POWER:
            transmitPowerDb_ = c.num[0];
            transmitter_.setPowerDb(transmitPowerDb_);
            if (transmitter_.sink() != nullptr) { transmitPowerDb_ = transmitter_.sink()->gainDb(); }
            res.applied[0] = transmitPowerDb_;
            return res;
        case FOXAPI_OP_TX_SET_INPUT: {
            if (c.ival[0] < 0 || c.ival[0] >= cascade::core::kTxHandInputCount) {
                return refuse(FOXAPI_OUT_OF_RANGE, "no such input");
            }
            if (micOpen_.inFlight()) { return refuse(FOXAPI_BUSY, "the microphone is still opening"); }
            transmitInputIndex_ = static_cast<int>(c.ival[0]);
            const cascade::core::TxInput in = cascade::core::txInputFromIndex(transmitInputIndex_);
            transmitter_.setInput(in);
            if (in == cascade::core::TxInput::Microphone && !transmitter_.audioIn().running()) {
                // Opened WHEN IT IS CHOSEN and not before, and NOT ON THIS
                // THREAD: micOpen_ runs waveInOpen on a worker and this waits
                // at most AudioOpen::kOpenBound under a watchdog pause.
                const cascade::gui::AudioOpen::Outcome outcome = micOpen_.request(-1);
                if (outcome == cascade::gui::AudioOpen::Outcome::Finished) {
                    if (!micOpen_.result().ok) {
                        transmitError_ = cascade::core::kNoMicrophone;
                    }
                } else {
                    transmitError_ = kAudioBusyNote;
                }
            }
            return res;
        }
        case FOXAPI_OP_TX_SET_TONE:
            transmitToneHz_ = c.num[0];
            transmitter_.setToneHz(transmitToneHz_);
            transmitToneHz_ = transmitter_.toneHz();
            res.applied[0] = transmitToneHz_;
            return res;
        case FOXAPI_OP_TX_SET_MONITOR:
            transmitMonitor_ = on;
            return res;

        // --- audio output, position, GPS --------------------------------------------------------
        case FOXAPI_OP_AUDIO_DEVICE:
            // ival[0]: the PortAudio device index the Sinks list carries.
            for (int i = 0; i < static_cast<int>(devices_.size()); ++i) {
                if (devices_[static_cast<std::size_t>(i)].index != c.ival[0]) { continue; }
                deviceIndex_ = i;
                // Remembered for the next start (0.99.122). The Sound Mapper is "Windows default": no choice. An added radio's own output is not this setting.
                if (scopedSlot() == 0) {
                    const cascade::sink::AudioDevice& d = devices_[static_cast<std::size_t>(i)];
                    audioOutputName_ = d.soundMapper ? std::string() : d.name;
                    audioOutputInterface_ = d.soundMapper ? std::string() : std::string(audioInterfaceName(d.windowsInterface));
                }
                // Through audioOpen_, never straight at the sink: waveOutOpen
                // has no timeout (the 0.96.4 field hang).
                (void)requestAudioOpen(static_cast<int>(c.ival[0]), false);
                return res;
            }
            return refuse(FOXAPI_NOT_FOUND, "no such audio device");
        case FOXAPI_OP_SET_POSITION:
            // REFUSED, never clamped, by the one rule (receiverPositionAcceptable).
            if (!applyReceiverPosition(c.num[0], c.num[1])) {
                return refuse(FOXAPI_OUT_OF_RANGE, "not a receiver position");
            }
            return res;
        case FOXAPI_OP_SCAN_SERIAL_PORTS:
            // API 0.3: the ports of this machine, listed on the engine's
            // thread when asked (the window's GPS drop-down, the Serial
            // ports page) - FOXAPI_LIST_SERIAL_PORTS, listSeq moving.
            serialPorts_ = testHooks_.serialPorts != nullptr ? testHooks_.serialPorts()
                                                            : cascade::core::enumerateSerialPorts();
            ++serialPortsScans_;
            return res;
        case FOXAPI_OP_GPS:
            if (on) {
                if (text.empty()) { return refuse(FOXAPI_BAD_ARGUMENT, "no serial port named"); }
                // THE SECOND LOCK, where it is applied (the table refuses a REMOTE START at submit): the text is opened as a path on this machine.
                if (commandFromRemote_) { return refuse(FOXAPI_DENIED, "a remote session cannot name a serial port on this machine"); }
                gpsRefusal_.clear();
                gpsReader_.start({text, static_cast<int>(c.num[0]),
                                  cascade::core::GpsReader::kDefaultTimeoutS});
            } else {
                gpsReader_.stop();
            }
            return res;
        case FOXAPI_OP_TELEMETRY_ENABLE:
            // REFUSED, FROM EVERY ORIGIN (round 3 fix, privacy). Usage
            // reporting is consent given at this machine; the desktop's own
            // checkbox sends FOXAPP_OP_TELEMETRY_CONSENT, which no transport
            // carries. Implemented only as this refusal, so that once an API
            // session forwards FOXAPI ops no client can switch reporting on
            // silently - on or off, the answer is the same.
            return refuse(FOXAPI_DENIED, "usage reporting is switched only at the desktop");
        case FOXAPP_OP_TELEMETRY_CONSENT:
            // engine/stage3b-pre "next round" item 1: was two direct field
            // writes plus a direct call to telemetryHeartbeat_.configure(...)
            // from AppWindow::drawUsageReportingSection's Checkbox. THE ID IS
            // MINTED AT THE MOMENT OF CONSENT, NEVER BEFORE - a machine that
            // never opts in has no identifier at all - and OFF DELETES IT, so
            // a later opt-in cannot be tied to the old one. ON WHILE ALREADY
            // ON changes nothing (the checkbox's own `on && !enabled`): the
            // id a machine reports under must not change behind its back.
            // TWO COPIES (brief 83): a copy without the settings lock keeps the family off; its click is written into the file for the holder to adopt.
            if (consentSecondCopy()) { return secondCopyUsageClick(on, res); }
            if (on && telemetryEnabled_) { return refuse(FOXAPI_NO_CHANGE, "usage reporting is already on"); }
            usageSwitchEdge(on, std::string(), /*fromDisk=*/false);
            return res;
        case FOXAPI_OP_SERVER_CONFIG: {
            // Stage 5a (docs/api-0.3-additions.md 8.16): the local operator's configuration of the web server and the CAT listener.
            // LOCAL + ADMIN only (validate), the JSON in the text (the first 255 bytes are all validate sees, so a longer one
            // comes by submit_text), strict (ServerConfigRequest). The configuration is the engine's and rides the config file; the
            // listeners it describes are the engine's own since 5b: this records and publishes, and the host's WORKER makes them match
            // (start, restart, stop - never in the pass). The password is hashed on a worker the pass polls (a click used to run PBKDF2
            // on the GUI thread).
            ServerConfigRequest req;
            std::string why;
            if (!parseServerConfigRequest(text, req, why)) { return refuse(FOXAPI_BAD_ARGUMENT, why.c_str()); }
            const ServerHost::Outcome o = servers_.apply(req);
            res.status = o.status;
            if (!o.message.empty()) { std::snprintf(res.message, sizeof(res.message), "%s", o.message.c_str()); }
            return res;
        }
        case FOXAPP_OP_TRACK_INFO_LINE: {
            // The track-info plugin's status ("cannot reach the registry") lands in the same log as the decoders' lines: it is
            // the only place a user looks when a plugin is quiet. SENT BY THE WINDOW (it owns the plugin's cache and polls its
            // text on its own thread - TrackInfoCache is GUI-thread only); the pump move's step P2 replaced the host hook this
            // pass used to ask (drainTrackInfoText) with this command.
            if (text.empty()) { return refuse(FOXAPI_BAD_ARGUMENT, "no line"); }
            cascade::core::DecodedLine l;
            l.plugin = "Aircraft info";
            l.text = text;
            // COUNTED like every other line (API 0.3 8.7): an uncounted one never reached the backlog an interface reads (the
            // ring takes the lines the count says are new), so the window that draws the Decoder output window from that
            // backlog would have lost the only place a user sees why the track-info plugin is quiet.
            appendDecoderLine(std::move(l));
            while (decoderLog_.size() > kDecoderLogMax) { decoderLog_.pop_front(); }
            return res;
        }
        case FOXAPP_OP_NOTE_PANEL:
            // Window port group 3: the page names itself ONCE a run (the
            // window's own once-per-name set), where it used to call
            // telemetryNotePanel from its frame every frame it was open. The
            // list is the usage report's `panels`: de-duplicated and capped at
            // 16 by telemetryNotePanel, so a repeat or a seventeenth name is
            // an answered no-op, not a refusal. A REMOTE session never gets
            // here (every app op is refused it, validate): its pages are not
            // this installation's usage.
            if (text.empty()) { return refuse(FOXAPI_BAD_ARGUMENT, "no panel named"); }
            telemetryNotePanel(text.c_str());
            return res;

        // --- status lines and flags a panel used to clear or consume in place
        // (engine/stage3b-pre 2c, docs/engine-stage3.md OPEN 1) --------------
        case FOXAPP_OP_KEEP_SAVED_RADIO: {
            if (rx().deviceOpenPending_) { return refuse(FOXAPI_BUSY, "a radio is still opening"); }
            if (rx().device_ != nullptr || rx().sourceKind_ != "siggen") { return refuse(FOXAPI_NO_CHANGE, "another source is running"); }
            const std::size_t colon = text.find(':');
            if (colon == std::string::npos) { return refuse(FOXAPI_BAD_ARGUMENT, "a saved radio is written as <kind>:<arguments>"); }
            const std::string kind = text.substr(0, colon);
            const std::string args = text.substr(colon + 1);
            const bool soapy = kind == "soapy";
            const cascade::gui::RememberedSource keep = cascade::gui::rememberedSourceAfterFailedOpen(
                kind, soapy ? args : cfgSoapyArgs_, soapy ? cfgNativeArgs_ : args, kind == "file" ? args : std::string(), c.num[0]);
            if (!keep.valid()) { return refuse(FOXAPI_BAD_ARGUMENT, "that names no radio"); }
            cancelSavedRadioRetry();
            rx().restoreKeep_ = keep;
            rx().restoreKeepLabel_ = kind;
            sourceSel_ = -1;
            if (soapy || cascade::gui::isNativeSourceKind(kind)) { launchSavedRadioOpen(/*arrival=*/false, /*startHeld=*/false); }
            return res;
        }
        case FOXAPP_OP_SET_SOURCE_ERROR:
            // The window's OWN validation (a typed frequency it could not
            // parse) - text empty clears it, exactly as `.clear()` did.
            rx().sourceError_ = text;
            return res;
        case FOXAPP_OP_SET_BOOKMARK_NOTE:
            bookmarkImportNote_ = text;
            return res;
        case FOXAPP_OP_SET_PLUTO_URI:
            // The Source section's Pluto address box, committed as it is
            // typed (round 3 fix) so an address typed and never opened is
            // still saved - as it was when the box wrote the field in place.
            // openPlutoAt stores the address it opens as well.
            cascade::core::formatUtf8(plutoUri_, sizeof(plutoUri_), "%s", text.c_str());
            return res;
        case FOXAPP_OP_SET_AUDIO_BUFFER:
            // The Sinks rail's AUDIO BUFFER combo (0.99.73): 0 AUTOMATIC, 120, 240, 480 or 960 ms.
            if (c.ival[0] < 0 || c.ival[0] > 100000 || !cascade::sink::validAudioBufferSetting(static_cast<int>(c.ival[0]))) {
                return refuse(FOXAPI_OUT_OF_RANGE, "no such buffer");
            }
            setAudioBufferMs(static_cast<int>(c.ival[0]));
            return res;
        case FOXAPP_OP_TEST_HOLD_AUDIO_LOCK:
            // FOXSDR_HOLD_AUDIO_LOCK (bounded runs only; the window reads the variable and sends it): see holdAudioLockMs_.
            holdAudioLockMs_ = static_cast<int>(c.ival[0]);
            return res;
        case FOXAPP_OP_TEST_PATCH_RUNNING:
            // FOXSDR_PATCH_START (bounded runs only; the window reads the variable and sends it). THE SEAM seamPatchStart (a method of the shell, deleted in R10) WAS, WORD FOR WORD:
            // the patch graph is marked running and nothing else happens. NOT FOXAPI_OP_PATCH_RUN - that is patchPressStart, which first switches the radios
            // ON, and the 36 tests that set FOXSDR_PATCH_START are about graphs whose radios are off. (Shell retirement R2; docs/engine-stage4.md 6.25.)
            if (commandFromRemote_) { return refuse(FOXAPI_DENIED, "the application's own commands are for sessions on this machine"); }
            patchRunning_ = true;
            return res;
        case FOXAPP_OP_INTERFACE_CONFIG: {
            // THE INTERFACE'S HALF OF THE SETTINGS FILE (shell retirement R5; API 0.3 9.16): a document, long text, replacing the half held. The
            // snapshot carries it from the next publish, so whoever saves the snapshot saves it. Refused to a REMOTE session like every application op;
            // a document that is not JSON is BAD_ARGUMENT and changes nothing.
            if (commandFromRemote_) { return refuse(FOXAPI_DENIED, "the application's own commands are for sessions on this machine"); }
            std::string why;
            if (!applyInterfaceConfig(text, why)) { return refuse(FOXAPI_BAD_ARGUMENT, "the interface's half of the configuration is not a JSON document"); }
            return res;
        }
        case FOXAPP_OP_TEST_BIAS_STAND_IN:
            // FOXSDR_FORCE_BIAS_KEY (bounded runs only; the window sends biasStandInFor's answer). seamBiasStandIn's (the shell's, deleted in R10) whole body: the field is set and
            // biasStandInOn_ is left as it is (the table's "test.biasStandIn" setting also clears it; the seam never did, and neither does this).
            if (commandFromRemote_) { return refuse(FOXAPI_DENIED, "the application's own commands are for sessions on this machine"); }
            switch (c.ival[0]) {
                case 0: biasStandIn_ = cascade::gui::BiasStandIn::None; break;
                case 1: biasStandIn_ = cascade::gui::BiasStandIn::Accept; break;
                case 2: biasStandIn_ = cascade::gui::BiasStandIn::Refuse; break;
                default: return refuse(FOXAPI_OUT_OF_RANGE, "0 none, 1 accept or 2 refuse");
            }
            return res;
        case FOXAPP_OP_SET_PPM:
            // The Source section's PPM controls (0.99.56): ival[0] the switch, num[0] this radio's value (sanitised, 0 = none).
            changePpm(c.ival[0] != 0, c.num[0]);
            return res;
        case FOXAPP_OP_SET_RTLTCP_ADDR:
            // The rtl_tcp address box, committed as it is typed - the Pluto box's twin (openRtlTcpAt stores the address it opens as well).
            cascade::core::formatUtf8(rtlTcpAddr_, sizeof(rtlTcpAddr_), "%s", text.c_str());
            return res;
        case FOXAPP_OP_SET_TRANSMIT_ARGS:
            // The Transmit page's address box, the same way. Stored only:
            // nothing opens until TX_OPEN, and a board already open keeps
            // the address it was opened with (the box is disabled then).
            if (transmitter_.haveSink()) { return refuse(FOXAPI_FAILED, "the transmitter is open"); }
            // NOT UNDER A PENDING OPEN: the open will land on the address it was asked for, and the box, the saved config and the facts must say the same (review F2).
            if (txOpenPending_) { return refuse(FOXAPI_BUSY, "the transmitter is still opening"); }
            transmitArgs_ = text;
            return res;
        case FOXAPP_OP_SET_CATALOGUE_URL:
            // Committed on deactivate-after-edit (the window's pluginUrlBuf_,
            // never per keystroke) - unchanged, just applied through the
            // command path now.
            pluginCatalogueUrl_ = text;
            return res;
        case FOXAPP_OP_CLEAR_STATUS:
            switch (c.ival[0]) {
                case cmd::FOXAPP_STATUS_GPS_REFUSAL:
                    gpsRefusal_.clear();
                    return res;
                case cmd::FOXAPP_STATUS_SOUND_CARD_MISSING:
                    soundCardMissing_.clear();
                    return res;
                case cmd::FOXAPP_STATUS_DECODER_LOG:
                    decoderLog_.clear();
                    return res;
                case cmd::FOXAPP_STATUS_SOAPY_SCAN_DEFERRED_LOGGED:
                    soapyScanDeferredLogged_ = false;
                    return res;
                case cmd::FOXAPP_STATUS_MUTE_POPUP_QUEUED:
                    mutePopupQueued_ = false;
                    return res;
                case cmd::FOXAPP_STATUS_GPS_RESULT:
                    // The finished read's line (GPS list 48, API 0.3 8.13): the window sends this with GPS_REFUSAL when
                    // the port or the baud is edited. A no-op while a read is running, as the reader's own call is.
                    gpsReader_.clearResult();
                    return res;
                default:
                    return refuse(FOXAPI_OUT_OF_RANGE, "no such status line");
            }
        case FOXAPP_OP_MUTE_KEEP_RUNNING:
            // "Keep it running" (engine/stage3b-pre fields-to-commands round
            // 2): KEEPS THE MUTE, deliberately - releasing the audio here
            // would make "keep it running" mean "and also undo the muting",
            // a different answer to a question nobody asked. Both fields move
            // together, in the same command, exactly as the direct writes
            // did: the question has been answered, so clearing the subject is
            // what makes the NEXT one a fresh capture rather than a second
            // showing of this one.
            muteKeptRunning_ = true;
            mutePopup_ = cascade::core::MutePopupSubject{};
            return res;

        // --- the Airspy R2/Mini panel (0.99.41, engine/stage3b-pre Airspy
        // round, docs/engine-stage3.md OPEN 2/3) -----------------------------
        case FOXAPP_OP_AIRSPY_DECIMATION:
            if (!chooseAirspyDecimation(static_cast<unsigned>(c.ival[0]))) {
                return refuse(FOXAPI_FAILED, "the radio refused that decimation");
            }
            return res;
        case FOXAPP_OP_AIRSPY_GAIN_MODE:
            if (c.ival[0] < 0 || c.ival[0] > 2) { return refuse(FOXAPI_OUT_OF_RANGE, "no such gain mode"); }
            if (!chooseAirspyGainMode(static_cast<cascade::source::AirspySource::GainMode>(c.ival[0]))) {
                return refuse(FOXAPI_FAILED, "the radio refused that gain mode");
            }
            return res;
        case FOXAPP_OP_AIRSPY_AGC:
            if (c.ival[0] != 0 && c.ival[0] != 1) { return refuse(FOXAPI_OUT_OF_RANGE, "no such AGC stage"); }
            if (!chooseAirspyAgc(c.ival[0] == 0, c.ival[1] != 0)) {
                return refuse(FOXAPI_FAILED, "the radio refused that AGC switch");
            }
            return res;

        default:
            // wire-b begin: the lane's operation block (engine_wire_b.cpp)
            if (c.op >= 0x8900u && c.op <= 0x89FFu) { return applyWireB(c, text, res); }
            // wire-b end
            break;
    }
    return refuse(FOXAPI_UNSUPPORTED, "this build has no such operation");
}

void Engine::telemetryAccrueMode() {
    if (!telemetryEnabled_) { return; }   // rule R: nothing is counted while Usage reporting is off
    // Seconds are banked against the mode that was ACTUALLY running, once per
    // frame. Accumulating against the mode selected at shutdown would credit
    // the whole session to whatever happened to be last.
    //
    // The accrual carries the sub-second remainder between calls. It has to:
    // a frame is ~17 ms, so every individual delta truncates to zero seconds
    // and nothing would ever be banked.
    const std::uint64_t secs = telemetryModeAccrual_.advance(host_->wallTimeS());
    if (secs > 0) { telemetryModeSeconds_[kModeNames[rx().modeIndex_]] += secs; }
}

void Engine::telemetryNotePanel(const char* name) {
    if (!telemetryEnabled_) { return; }   // rule R: nothing is counted while Usage reporting is off
    if (name == nullptr || name[0] == '\0') { return; }
    const std::string n(name);
    if (telemetryPanels_.size() >= 16) { return; }
    if (std::find(telemetryPanels_.begin(), telemetryPanels_.end(), n) ==
        telemetryPanels_.end()) {
        telemetryPanels_.push_back(n);
    }
}

// RULE R, USAGE FAMILY (0.99.115, brief 79). Everything an engine keeps for a later usage report, journal or ledger is emptied here, at the OFF edge, at the ON edge and at a start with the
// switch OFF: one function, so a collector cannot be cleared at one edge and forgotten at the other. What it does NOT touch: the install id and the switch (the caller's), the ledgers' arming
// (the caller's: it differs by edge), the reporter's own queue (Reporter::setIdentity does the same at both edges). While the switch is OFF the entry points of these collectors return at
// once (telemetryAccrueMode, telemetryNotePanel, telemetryNoteRadios, the radio reports' pass and its journal), so nothing is counted between the edges either.
void Engine::usageFamilyClear(UsageEdge edge) {
    const bool on = edge == UsageEdge::On;
    // the session's usage accumulators (modes, panels, radios at most, how long)
    telemetryModeSeconds_.clear();
    telemetryPanels_.clear();
    telemetryRadiosMax_ = 1;
    telemetrySessionStart_ = host_->wallTimeS();
    telemetryModeAccrual_.reset(telemetrySessionStart_);
    // the lifetime counters under the install id: with the id deleted they do not exist; a new id's life begins now (this launch is its first)
    telemetryCrashes_ = 0;
    telemetryExits_ = cascade::core::ExitCounts{};
    // where the previous session had got to goes with the counters, and this session's own phase is no longer kept for the next one (0.99.119)
    telemetryExitPhase_.clear();
    cascade::core::stopKeepingExitPhase();
    // (not at a start: the previous exit's evidence is still read and its line written for the person's own log - only the counters stopped; review 4 D4. The refinement is guarded by the switch.)
    if (edge != UsageEdge::StartOff) { exitCausePending_ = false; }
    telemetryLaunches_ = on ? 1u : 0u;
    if (on) {
        telemetryFirstRun_ = cascade::core::utcDateToday();
        telemetryFirstVersion_ = cascade::versionString();
    } else {
        telemetryFirstRun_.clear();
        telemetryFirstVersion_.clear();
    }
    // the radio reports' engine side: the scans, what they listed, the failed opens, every radio's journal slot (a radio that was open when the switch went ON is found by the next pass and adopted: it gets a close line from then, and no stream window for the minute it was found in),
    // the session flags and the session's length (session_end counts from here)
    radioScans_ = 0;
    radioScanModels_.clear();
    radioOpenFailures_ = 0;
    for (RadioJournalSlot& j : radioJournal_) { j = RadioJournalSlot{}; }
    for (RadioRun& r : *radioRun_) { r = RadioRun{}; }
    radioOpenedThisSession_ = false;
    usageModelRadio1_.clear();   // (the last radio opened: the usage record's `sdr`)
    usageModelOther_.clear();
    radioFirstSessionSent_ = false;
    radioSessionEndSent_ = false;
    radioEnvSent_ = false;
    radioSessionBaseS_ = clockS();
    telemetryHeartbeat_.setRadios({});
    // the log lines a radio failure report carries begin here
    cascade::core::DiagLog::instance().markReportFloor(cascade::core::DiagLog::ReportFamily::Usage);
}

// RULE R, DIAGNOSTICS FAMILY (0.99.115, brief 79), at both edges of the switch as the interface's half carries it (the new window's tick and the Classic window's checkbox both arrive through
// applyInterfaceConfig). The gates first: the health ledger counts only while Diagnostics is on (the new window never told it). Then, except at a start (nothing was counted yet by a period of the
// other kind), what the family kept is emptied: the stall and health counts the usage record would carry, the trail and the log ring a fault report would carry, the issue words waiting. At the
// OFF edge the reports on disk that were never sent become the person's own copy (a local-only sidecar: the sweep never takes them, now or after Diagnostics is on again); the folder is the
// host's (ControlThreadOptions::diagnosticsDir), empty for a bounded run, and the sidecars are written on a worker (no disk on the control thread).
void Engine::diagnosticsFamilyEdge(bool on, bool atStart) {
    healthLedger_->setAllowed(on);
    if (atStart) { return; }
    switchEdges_.fetch_add(1);   // the save at once (brief 80): the interface's half already holds the new switch (applyInterfaceConfig copied it first)
    cascade::core::StallLedger::forgetOffThread(stallLedger_);   // (its file is rewritten off this thread: this runs on the pass, lane E27)
    healthLedger_->forget();
    telemetryExitPhase_.clear();                                  // (0.99.119) nothing read before the edge is reported, and nothing is kept again until the next start
    cascade::core::stopKeepingExitPhase();                        // (memory only: no disk on the pass)
    cascade::core::issue::discardPendingIssueReports();
    cascade::core::trail::clear();
    cascade::core::DiagLog::instance().markReportFloor(cascade::core::DiagLog::ReportFamily::Diagnostics);
    if (!on && !controlDiagDir_.empty()) {
        const std::string dir = controlDiagDir_;
        const std::uint64_t now = static_cast<std::uint64_t>(std::time(nullptr));
        try {
            std::thread([dir, now]() { (void)cascade::core::withholdUnsentReports(dir, now); }).detach();
        } catch (...) {
            (void)cascade::core::withholdUnsentReports(dir, now);
        }
    }
}

void Engine::telemetryStartup(const cascade::core::AppConfig& cfgGiven, const std::string& configDirGiven) {
    // TWO RUNNING COPIES (brief 83, review 4 D1): a copy that does not hold the settings lock runs with BOTH data families off for its whole run - no identifier, no ledgers, no journal or queue,
    // no beat, no failure report - whatever the file says, and it touches none of the holder's files (it deletes none of them: no ledger path, no queue folder). The interface's half it serves
    // to its window says Diagnostics and the update check are off, so the window starts no sweep and no check. The file keeps what the holder wrote (the writer's overlay, engine_consent.cpp).
    const bool second = consentSecondCopy();
    cascade::core::AppConfig cfgSecond;
    if (second) {
        cfgSecond = cfgGiven;
        cfgSecond.telemetryEnabled = false;
        cfgSecond.telemetryChoiceUnread = false;   // (a second copy leaves the consent fields to the disk)
        cfgSecond.telemetryInstallId.clear();
        cfgSecond.telemetryPending.clear();
        cfgSecond.telemetryFirstRun.clear();
        cfgSecond.telemetryFirstVersion.clear();
        cfgSecond.telemetryLaunches = 0;
        cfgSecond.telemetryCrashes = 0;
        cfgSecond.telemetryExitsDied = cfgSecond.telemetryExitsKilled = cfgSecond.telemetryExitsEnded = cfgSecond.telemetryExitsUnknown = 0;
        cfgSecond.diagnosticsEnabled = false;
        cfgSecond.updateCheckEnabled = false;
        std::lock_guard<std::mutex> lk(interfaceHalfMutex_);
        interfaceCfg_.diagnosticsEnabled = false;
        interfaceCfg_.updateCheckEnabled = false;
    }
    const cascade::core::AppConfig& cfg = second ? cfgSecond : cfgGiven;
    const std::string configDir = second ? std::string() : configDirGiven;
    bool mintedHere = false;
    telemetryEnabled_ = cfg.telemetryEnabled;
    telemetryChoiceUnread_ = !cfg.telemetryEnabled && cfg.telemetryChoiceUnread;
    if (telemetryChoiceUnread_) {
        cascade::core::diagLogf("usage reporting: not asked yet or the stored choice could not be read earlier, so nothing is sent until it is switched on here");
    }
    telemetryInstallId_ = cfg.telemetryInstallId;
    telemetryFirstRun_ = cfg.telemetryFirstRun;
    telemetryFirstVersion_ = cfg.telemetryFirstVersion;
    // Reporting is on by default, so a first run arrives here enabled with no
    // identifier. Mint one now. If the CSPRNG fails there is no id, and
    // reporting stays off rather than falling back to anything guessable.
    if (telemetryEnabled_ && telemetryInstallId_.empty()) {
        telemetryInstallId_ = cascade::core::newInstallId();
        telemetryEnabled_ = !telemetryInstallId_.empty();
        // The first run is NOW - and only now: an id that already existed
        // before these fields did keeps them empty rather than claiming
        // today as its first day.
        if (telemetryEnabled_) {
            telemetryFirstRun_ = cascade::core::utcDateToday();
            telemetryFirstVersion_ = cascade::versionString();
            mintedHere = true;
        }
    }
    // A START WITH THE SWITCH OFF HOLDS NO IDENTITY (brief H1, 2026-11-26): the switch-off click clears the id, but a settings file can say "off" and still carry a valid one (a hand edit, a
    // restored or copied file, a crash between two writes). The id is treated as gone, so no later path can use it, and the save below writes it empty - exactly what the click does.
    if (!telemetryEnabled_) { telemetryInstallId_.clear(); }
    telemetryLaunches_ = cfg.telemetryLaunches + 1;
    telemetryCrashes_ = cfg.telemetryCrashes;
    telemetryExits_.died = cfg.telemetryExitsDied;
    telemetryExits_.killed = cfg.telemetryExitsKilled;
    telemetryExits_.ended = cfg.telemetryExitsEnded;
    telemetryExits_.unknown = cfg.telemetryExitsUnknown;
    // WHEN THIS SESSION BEGAN, for the next start-up (core/exit_cause.hpp, "which
    // report belongs to the previous session"). Written by every save of this
    // session, the first of which is the forced one at the top of the frame loop that
    // also puts the unclean-exit marker on disk, so the two reach the file together.
    {
        const std::time_t began = std::time(nullptr);
        telemetrySessionStartedEpoch_ = began > 0 ? static_cast<std::uint64_t>(began) : 0u;
    }
    // The previous run never wrote its clean-exit marker, so it did not end
    // normally. This is the whole crash-counting mechanism: no crash handler,
    // no minidump, nothing uploaded from the failure itself - just the
    // observation that last time the marker was never set.
    if (!cfg.telemetryCleanExit) {
        // (counted only for an install id that exists: with Usage reporting off the unclean exit is still READ and logged, below, but no counter moves - rule R, 0.99.115)
        if (telemetryEnabled_) { ++telemetryCrashes_; }
        // HOW IT ENDED (0.99.69). Counted as `unknown` in the same breath as
        // `crashes` goes up, so the four classes add up to the unclean exits at every
        // instant; the evidence is read a moment later, off this thread, and moves it
        // to its class (exitCausePoll). A run with nothing to read - Diagnostics off,
        // or a predecessor that recorded no start - is final at once.
        if (telemetryEnabled_) { telemetryExits_.noteUnclean(); }
        exitCausePrevStart_ = cfg.telemetrySessionStarted;
        if (!cfg.diagnosticsEnabled) {
            exitCauseFinish(cascade::core::unknownExit(
                "Diagnostics were off, so nothing was recorded about it"));
        } else if (exitCausePrevStart_ == 0) {
            exitCauseFinish(cascade::core::classifyPreviousExit(
                cascade::core::ReportListing{}, 0, static_cast<std::int64_t>(telemetrySessionStartedEpoch_)));
        } else {
            exitCausePending_ = true;
            // The read of the previous session's reports starts now, on a worker: the evidence is in the files, and this session's own
            // lines can rotate them (the window's bundle reads through a cache of its own).
            const std::int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count();
            if (!cascade::core::diagCrashDir().empty()) {
                exitHistory_.refresh(cascade::core::diagLogDir(), cascade::core::diagCrashDir(), nowMs, 0);
            }
        }
    }
    // (The same marker is also the window's trigger to offer a crash report,
    // and the crash-loop limiter's memory is read beside it: both are the
    // window's diagnostics, AppWindow::diagnosticsStartup.)
    telemetrySessionStart_ = host_->wallTimeS();
    telemetryModeAccrual_.reset(telemetrySessionStart_);
    // A START WITH USAGE REPORTING OFF (rule R, 0.99.115): nothing is counted for a report that will not be sent, and nothing of an earlier period is kept - the launch and crash counters, the exit
    // classes and the first-run date and version are not carried, and the save below writes them empty. (The same clearing function as the two edges.)
    if (!telemetryEnabled_ || telemetryInstallId_.empty()) {
        usageFamilyClear(UsageEdge::StartOff);
        // THE BETA TESTER'S REPORT AND ITS RETRY QUEUE ARE THE USAGE FAMILY'S TOO (review 4 D5): they ride the interface's half, which the new window never clears, so the engine empties both at a start
        // with the switch OFF (a later ON then starts from empty; the Classic window empties them itself at the edge).
        std::lock_guard<std::mutex> lk(interfaceHalfMutex_);
        interfaceCfg_.testerUsageCurrent.clear();
        interfaceCfg_.testerUsagePending.clear();
    }
    // THE FIRST STAGE of how far this session gets (core/health_events.hpp, Milestone): the settings are read and start-up is under way. Held in
    // memory until the ledger below has been decided, like every event before it.
    cascade::core::health::noteReached(cascade::core::health::Milestone::Launched);
    // DISPLAY STALLS. Armed only for a real identity, which an opted-out run
    // does not have - so off means nothing is counted and nothing is kept - and
    // it picks up what earlier sessions left (a session ended from the taskbar
    // mid-freeze left its count in this file, written by the watchdog's own
    // thread). This is start-up: the read is not on the frame path. An opted-out
    // run also clears a file an earlier opted-in run left behind.
    telemetryLedgerPath_ = second ? std::string() : cascade::core::StallLedger::pathIn(configDir);
    if (telemetryEnabled_ && !telemetryInstallId_.empty()) {
        stallLedger_->arm(telemetryLedgerPath_, telemetryInstallId_, /*loadExisting=*/true);
    } else {
        stallLedger_->disarm();
        if (!second) { cascade::core::StallLedger::removeFile(telemetryLedgerPath_); }   // (a second copy deletes none of the holder's files)
    }
    // THE FAILURES THAT ARE NOT CRASHES (0.99.64), on the same terms: armed only
    // for a real identity, which an opted-out run does not have, and counted only
    // while Diagnostics is on as well (the rule the stall count follows). It
    // picks up what earlier sessions left AND keeps what THIS run counted before
    // it knew whether reporting was on - the saved radio is opened by the config
    // restore, which ran first, and that failure belongs to this session. An
    // opted-out run drops all of it and removes a file an earlier opted-in run
    // left.
    healthLedgerPath_ = second ? std::string() : cascade::core::health::HealthLedger::pathIn(configDir);
    diagnosticsFamilyEdge(cfg.diagnosticsEnabled, /*atStart=*/true);   // (the gate: the health ledger counts only while Diagnostics is on)
    if (telemetryEnabled_ && !telemetryInstallId_.empty()) {
        healthLedger_->arm(healthLedgerPath_, telemetryInstallId_, /*loadExisting=*/true);
    } else {
        healthLedger_->disarm();
        if (!second) { cascade::core::health::HealthLedger::removeFile(healthLedgerPath_); }
    }
    // WHERE THE PREVIOUS SESSION HAD GOT TO (0.99.119): read before this session writes its own over it, and only on the terms of the exit split - Usage
    // reporting on, Diagnostics on, and a session that did not finish. Otherwise nothing is kept, and a file an earlier run left is removed (never by a
    // second copy, whose configDir is empty).
    {
        const std::string phasePath = cascade::core::exitPhasePathIn(configDir);
        telemetryExitPhase_.clear();
        if (telemetryEnabled_ && !telemetryInstallId_.empty() && cfg.diagnosticsEnabled && !phasePath.empty()) {
            if (!cfg.telemetryCleanExit) { telemetryExitPhase_ = cascade::core::readExitPhase(phasePath, cfg.telemetrySessionStarted); }
            (void)cascade::core::keepExitPhase(phasePath, telemetrySessionStartedEpoch_);
        } else {
            cascade::core::stopKeepingExitPhase();
            if (!second) { cascade::core::StallLedger::removeFile(phasePath); }
        }
    }
    // Last session's report goes now, on a thread, while the window is coming
    // up. Nothing waits for it and nothing reports if it fails.
    //
    // ONCE. The report stays in config.json until the first save of this
    // session replaces it, so a launch that dies before that save - or a
    // second copy started while this one is still coming up - would send it
    // again; one install sent the same report fifteen times in one second.
    // claimReportSend lets exactly one process send each report (telemetry.hpp).
    // A hermetic run (no config path) has no directory to claim in and keeps
    // the old behaviour.
    if (telemetryEnabled_ && !telemetryInstallId_.empty() &&
        !cfg.telemetryPending.empty()) {
        // prepareStartupRecord claims the report AS STORED and hands back what
        // to send: the record with the ledger's count as of THIS moment - the
        // ledger is written by the watchdog thread the instant a stall is
        // classified, so it holds the freeze the user ended from the taskbar,
        // which no save ever saw. The ledger is reduced by exactly `carried`,
        // and only if the server answers 2xx.
        std::string record;
        std::uint64_t carried = 0;
        // The health counts ride the same record, and are taken off by the same
        // acceptance: what EARLIER sessions left (this run's own counts describe
        // this session and go with the next record).
        cascade::core::health::Counts carriedHealth;
        if (cascade::core::prepareStartupRecord(configDir, cfg.telemetryPending, *stallLedger_,
                                                *healthLedger_, record, carried, carriedHealth)) {
            telemetryReporter_.send(
                cascade::core::telemetryEndpoint(), record,
                cascade::core::settleOnAccept(stallLedger_, carried, healthLedger_,
                                              std::move(carriedHealth)));
        }
    }
    // THE RADIO REPORTS' QUEUE is opened here, beside config.json, with what the radio opens above (which ran first) filed in it. A run with no
    // config directory (a bounded or hermetic one) opens none and queues nothing.
    radioReportsStart(cfg, configDir);
    // WHAT THE WINDOW STARTS FROM is the interface's half as it stands now (served to it as fact.config.interface): its first half that carries a different switch value is a click.
    {
        std::lock_guard<std::mutex> lk(interfaceHalfMutex_);
        windowDiagLast_ = interfaceCfg_.diagnosticsEnabled;
        windowUpdateLast_ = interfaceCfg_.updateCheckEnabled;
    }
    // THE IDENTIFIER MINTED AT THIS START IS A CONSENT WRITE, and a click is the only other one: it goes into the file as a merge (the ordinary save lays the disk's identifier over the
    // document, so a minted one that was never merged would be lost, and with it the pending record that follows). Holder only: a second copy mints nothing.
    // (Held until the service STARTS - consentStartWrites - because a run that is refused after the restore, a provision that fails, must leave the file exactly as it was.)
    // The same write removes an id a file still held with the switch OFF (brief H1): the ordinary save lays the disk's id over the document, so without this merge the id would stay in the file.
    const bool offWithIdOnDisk = !telemetryEnabled_ && !cfg.telemetryInstallId.empty();
    if ((mintedHere || offWithIdOnDisk) && consentGuarded_ && consentHolder_) { consentMintPending_ = true; }
    // THE PLUGINS THE FIRST SCAN COULD NOT LOAD (it ran in the config restore, before this) are named now that the Usage switch is known.
    usageChoiceRead_ = true;
    reportPluginsThatWouldNotLoad();
    // Heartbeats are NOT armed here: this runs for bounded --frames runs too,
    // and arming them for those put ctest's throwaway install ids on the live
    // endpoint. run() arms them, interactive runs only, beside the update
    // check that follows the same rule.
}

void Engine::telemetryChoiceNotRead() {
    // Nothing else changes: the switch is off as it is built, no identifier exists, so nothing can be sent. Only what the save SAYS about that "off".
    telemetryChoiceUnread_ = !telemetryEnabled_;
    // THE OTHER TWO DATA SWITCHES ARE OFF UNTIL THEY CAN BE READ TOO (review core-1 finding 3): Diagnostics (no report, no crash upload) and the update check
    // (nothing is asked of the update server). The interface's half is served to the window this way, and what the window starts from is the same, so the
    // start makes no "click" of it. The person switches either on again by choice.
    {
        std::lock_guard<std::mutex> lk(interfaceHalfMutex_);
        interfaceCfg_.diagnosticsEnabled = false;
        interfaceCfg_.updateCheckEnabled = false;
        windowDiagLast_ = false;
        windowUpdateLast_ = false;
    }
    cascade::core::diagWarnf("usage reporting: the stored usage-reporting choice could not be read, so nothing is sent; this is not recorded as switched off by you. Diagnostics and the update check are off until you switch them on");
}

void Engine::telemetryJournal(cascade::core::AppConfig& cfg) {
    // (The update and diagnostics settings that used to ride along here are
    // the window's: AppWindow::diagnosticsJournal writes them just before.)
    cfg.telemetryEnabled = telemetryEnabled_;
    cfg.telemetryChoiceUnread = telemetryChoiceUnread_ && !telemetryEnabled_;
    cfg.telemetryInstallId = telemetryInstallId_;
    cfg.telemetryFirstRun = telemetryFirstRun_;
    cfg.telemetryFirstVersion = telemetryFirstVersion_;
    cfg.telemetryLaunches = telemetryLaunches_;
    cfg.telemetryCrashes = telemetryCrashes_;
    cfg.telemetryExitsDied = telemetryExits_.died;
    cfg.telemetryExitsKilled = telemetryExits_.killed;
    cfg.telemetryExitsEnded = telemetryExits_.ended;
    cfg.telemetryExitsUnknown = telemetryExits_.unknown;
    cfg.telemetrySessionStarted = telemetrySessionStartedEpoch_;
    cfg.telemetryPending.clear();
    if (!telemetryEnabled_ || telemetryInstallId_.empty()) {
        return;  // opted out: nothing is written, so nothing can later be sent
    }
    telemetryAccrueMode();

    cascade::core::TelemetryReport r = telemetrySnapshot();
    cfg.telemetryPending = r.toJson();
}

void Engine::healthPoll() {
    // THE OUTPUT HAS PLAYED, once a session: the sink's own latch, set by the
    // audio callback when the ring held its lead and the first real block went
    // out (AudioOut::primed). One relaxed atomic read a pass until it is seen.
    // The host API is asked for with it, and a pass on which the sink is busy
    // being (re)opened answers empty - the next pass asks again.
    if (!healthSoundNoted_ && rx().pipeline_.audio().primed()) {
        const std::string api = rx().pipeline_.audio().openedHostApi();
        if (!api.empty()) {
            healthSoundNoted_ = true;
            cascade::core::health::noteSoundOk(api);
        }
    }
    // AN OPENED RADIO'S SAMPLES HAVE ARRIVED: every radio's watch, the receivers' and the Patch page's.
    for (const std::unique_ptr<Receiver>& r : receivers_) {
        if (r) {
            countRadioSamples(*r);
            noteSilentRadio(*r);
        }
    }
    for (auto it = patchRadioWatch_.begin(); it != patchRadioWatch_.end();) {
        const cascade::core::patch::NodeId node = (it++)->first;   // (stepped first: counting erases the entry)
        countPatchRadioSamples(node);
    }
    // WHAT THE PROGRAM RECOVERED FROM IN PLACES THIS ENGINE MUST NOT COUNT FROM
    // (0.99.65): the flags a plugin's thread raised, and four counters the
    // pipeline's threads and a vendor call's worker keep. Every one is read here,
    // by a poll the pass already makes - nothing is counted on the DSP,
    // source or audio thread, and the cost is one atomic exchange and four relaxed
    // loads a pass.
    cascade::core::health::drainRecovered();
    recoveryWatch_.poll(recoveryReadings());

    // HOW FAR THIS SESSION GOT (field-early-warning, core/health_events.hpp Milestone): the engine's pass ran (`window`: the first pass an
    // interface is served by; master noted it at the first frame drawn), a radio was listed, and - once a second, with one spectrum-frame copy a
    // second at most - whether the open radio's samples are flowing, which is the 60 seconds a session must have before it counts as working.
    // `streaming` and `audio` are counted where the radio opens and the speakers play (noteRadioOpen, noteSoundOk); `webspectrum` by the web
    // server. Each check below is one relaxed atomic load until it has fired.
    namespace health = cascade::core::health;
    if (!health::reached(health::Milestone::Window)) { health::noteReached(health::Milestone::Window); }
    if (!health::reached(health::Milestone::Enumerated) && (!soapyDevices_.empty() || foundNativeRows(nativeDevices_) != 0)) {
        health::noteReached(health::Milestone::Enumerated);
    }
    if (!health::reached(health::Milestone::Working)) {
        // The steady clock: this poll is also driven by the tests without a frame.
        const double nowSec = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (workingLastSec_ < 0.0 || nowSec - workingLastSec_ >= 1.0) {
            workingLastSec_ = nowSec;
            // True iff a frame newer than the probe's cursor was published since last look.
            const bool flowing = rx().pipeline_.getLatestFrame(workingProbe_);
            if (workingClock_.second(health::reached(health::Milestone::Streaming), flowing,
                                     health::reached(health::Milestone::Audio) || health::reached(health::Milestone::WebSpectrum))) {
                health::noteReached(health::Milestone::Working);
            }
        }
    }
}

cascade::core::health::RecoveryReadings Engine::recoveryReadings() {
    cascade::core::health::RecoveryReadings now;
    now.sourceThreadsAbandoned = static_cast<unsigned long long>(rx().pipeline_.abandonedSourceThreads());
    now.vendorCallsAbandoned = cascade::source::SoapySource::driverCallsAbandoned();
    now.ringDroppedSamples = rx().pipeline_.ringDroppedSamples();
    now.dspThreadExceptions = static_cast<unsigned long long>(rx().pipeline_.dspThreadExceptions());
    now.threadWedges = cascade::core::beats::Registry::wedgesFound();
    // THE PLUGIN CONTAINMENT'S FOUR (core/plugin_fault.hpp, 6.28): counted where they happen (the guarded call's own thread, the hang
    // watchdog's poll) into process-wide atomics, and read here with the others - so the ledger's lock is taken by this thread only.
    {
        const cascade::core::fault::Totals pf = cascade::core::fault::totals();
        now.pluginFaults = pf.faults;
        now.pluginQuarantines = pf.quarantines;
        now.pluginWedges = pf.wedges;
        now.pluginOveruses = pf.overruns;
    }
    return now;
}

void Engine::healthWatchSamples(const std::string& kind) {
    Receiver& r = rx();
    r.healthWatchKind_ = kind;
    r.healthProbe_ = cascade::core::SpectrumFrame{};
    // The newest frame the pipeline holds right now, if any, is the baseline.
    r.healthWatchSeq_ = r.pipeline_.getLatestFrame(r.healthProbe_) ? r.healthProbe_.seq : 0;
    r.healthWatching_ = true;
    unsaySilentRadio(r);
    r.silentReadBase_ = r.pipeline_.sourceSamplesRead();
    r.silentFromS_ = -1.0;
    r.silentWatch_ = true;
}

void Engine::unsaySilentRadio(Receiver& r) {
    if (!r.silentSaid_.empty() && r.sourceError_ == r.silentSaid_) { r.sourceError_.clear(); }
    r.silentSaid_.clear();
}

// A RADIO THAT OPENS AND SENDS NOTHING (silent-user-loss L3): several drivers take a read that times out as "nothing yet" for ever (Airspy, Airspy HF+,
// Mirics, RX888, Pluto, AOR), so the window showed an open radio and an empty spectrum and no word why. One rule for every driver: running for ten seconds
// since the open with not one sample read. A driver with its own, shorter rule faults first and its sentence stands (a faulted receiver is not judged).
// Nothing is logged or sent from here: the radio journal's "opened, no samples" event (engine_radio_reports.cpp) is the report of it.
void Engine::noteSilentRadio(Receiver& r) {
    constexpr double kSilentAfterS = 10.0;
    if (!r.silentWatch_) { return; }
    if (r.pipeline_.sourceSamplesRead() != r.silentReadBase_) {
        r.silentWatch_ = false;
        unsaySilentRadio(r);
        return;
    }
    if (!r.pipeline_.running() || r.pipeline_.faulted()) {
        r.silentFromS_ = -1.0;
        unsaySilentRadio(r);
        return;
    }
    const double now = clockS();
    if (r.silentFromS_ < 0.0) { r.silentFromS_ = now; }
    // Not over another line: a refusal or a device error already there is the more urgent one.
    if (now - r.silentFromS_ >= kSilentAfterS && r.sourceError_.empty()) {
        r.silentSaid_ = tr("The radio opened but no data is arriving from it. Check its cable and power. To try again, switch to the signal generator, "
                           "then pick the radio again. If it is on a USB hub, try a port on the computer itself.");
        r.sourceError_ = r.silentSaid_;
    }
}

// A spectrum frame newer than the newest one the pipeline held when the radio was installed can only have been made from this radio's samples (installing a
// source quiesces and joins the old one's threads first). Read with the watch's own cursor, so the display's is untouched, and only until it has been seen.
void Engine::countRadioSamples(Receiver& r) {
    if (r.healthWatching_ && r.pipeline_.getLatestFrame(r.healthProbe_) && r.healthProbe_.seq > r.healthWatchSeq_) {
        r.healthWatching_ = false;
        cascade::core::health::noteRadioData(r.healthWatchKind_);
    }
}

void Engine::settleRadioSamples(Receiver& r) {
    countRadioSamples(r);
    r.healthWatching_ = false;
    r.silentWatch_ = false;
    unsaySilentRadio(r);
}

void Engine::countPatchRadioSamples(cascade::core::patch::NodeId node) {
    const auto watch = patchRadioWatch_.find(node);
    const auto radio = patchRadios_.find(node);
    if (watch == patchRadioWatch_.end() || radio == patchRadios_.end()) { return; }
    std::vector<float> db;
    std::uint64_t seq = 0;
    if (radio->second->spectrum(db, seq)) {   // (a PatchRadio is made for one open, so any spectrum it holds is this open's)
        cascade::core::health::noteRadioData(watch->second);
        patchRadioWatch_.erase(watch);
    }
}

void Engine::settlePatchRadioSamples(cascade::core::patch::NodeId node) {
    countPatchRadioSamples(node);
    patchRadioWatch_.erase(node);
}

void Engine::exitCausePoll() {
    if (!exitCausePending_) { return; }
    // Nothing to read from, now: the switch was turned off, or this run may not
    // touch the disk at all (a bounded run with no reports folder). Final.
    if (!healthLedger_->allowed() || cascade::core::diagCrashDir().empty()) {
        exitCauseFinish(cascade::core::unknownExit(
            healthLedger_->allowed() ? "this run may not read the reports folder"
                                     : "Diagnostics were switched off before it could be read"));
        return;
    }
    // The listing is read on a worker (telemetryStartup); until it has answered,
    // keep waiting - a mutex test, no disk.
    if (!exitHistory_.ready()) { return; }
    const cascade::core::DiagHistory h = exitHistory_.snapshot();
    if (h.pending) { return; }
    exitCauseFinish(cascade::core::classifyPreviousExit(
        h.reports, static_cast<std::int64_t>(exitCausePrevStart_),
        static_cast<std::int64_t>(telemetrySessionStartedEpoch_)));
}

void Engine::exitCauseFinish(const cascade::core::ExitVerdict& v) {
    exitCausePending_ = false;
    // One line, whatever the answer, so a log read later says how the session
    // before it ended and why that is the answer ("unknown" says why too).
    cascade::core::diagLogf("%s", cascade::core::previousExitLogLine(v).c_str());
    // The count is moved from `unknown` to the class; for `unknown` itself it is
    // already there. Either way the total has not changed.
    if (telemetryEnabled_) { telemetryExits_.refine(v.cls); }
}

// THE RECEIVER'S HALF OF THE CONFIG RESTORE (engine stage 3a): every line of
// AppWindow::applyConfig that set the receiver, in the order it always ran;
// the window keeps its view state (docs/engine-stage3.md). `cfg` is the
// start-up state (core::startupState), not the file as saved.
void Engine::applyConfig(const cascade::core::AppConfig& cfg) {
    // THE SAVED FREQUENCY THE RADIO REFUSED AT START-UP (lane KM2, 0.99.121): said below, once the saved tuning offset is applied, because the sentence names the DIAL (the
    // centre plus that offset), which is what the person typed.
    std::optional<double> savedTuneRefusedCentreHz;
    // ONE BUDGET FOR EVERY SAVED NETWORK RADIO this restore opens (openDeviceSync reads it), over from here until the function is left.
    struct RestoreBudget {
        Engine& e;
        explicit RestoreBudget(Engine& en) : e(en) {
            e.restoreNetBudgetEnd_ = std::chrono::steady_clock::now() + kRestoreNetworkBudget;
            e.restoreNetBudgetOn_ = true;
        }
        ~RestoreBudget() { e.restoreNetBudgetOn_ = false; }
    } restoreBudget(*this);
    // the S-meter calibration of every device (the loader checked each text; a text that does not parse here is dropped like a bad one)
    smeterCal_.clear();
    for (const auto& [key, text] : cfg.smeterCal) {
        cascade::core::smeter::CalTable t;
        if (t.fromText(text) && t.size() != 0) { smeterCal_[key] = std::move(t); }
    }
    ++smeterVersion_;
    loadedCfg_ = cfg;  // see loadedCfg_ in engine.hpp
    {
        // The interface's half, as loaded: what the snapshot carries for it until an interface sends its own (shell retirement R5).
        std::lock_guard<std::mutex> lk(interfaceHalfMutex_);
        interfaceCfg_ = cfg;
        interfaceSpoke_ = false;
    }
    servers_.load(cfg);  // the web server's and the CAT listener's half (stage 5a)
    // The device scan's UHD rule (gui::soapyDriversWithNoHardware): the switch,
    // and the Soapy args the file named whether or not that radio opens this
    // launch - a USRP that is switched off or unreachable today is still one
    // the user has.
    lookForNetworkUsrps_ = cfg.lookForNetworkUsrps;
    pluginPressureOfferOff_ = cfg.pluginPressureOfferOff;
    startupSoapyArgs_ = cfg.soapyArgs;
    // Panel mirrors + always-safe DSP settings first (none of these can
    // fail; load() already range-sanitized volume/split/db*).
    rx().volume_ = cfg.volume;
    rx().pipeline_.audio().setVolume(rx().volume_);
    rx().dbMin_ = cfg.dbMin;
    rx().dbMax_ = cfg.dbMax;
    // The audio buffer (0.99.73): a fixed value is applied at once, before the
    // first prime has had time to matter; AUTOMATIC leaves the 120 ms start.
    setAudioBufferMs(cfg.audioBufferMs);
    // The output the person chose (0.99.122), by name and interface: the first that matches. Not there (unplugged): the Windows default plays, as it
    // does already, nothing is said, and the choice stays saved.
    audioOutputName_ = cfg.audioOutputName;
    audioOutputInterface_ = cfg.audioOutputInterface;
    for (int i = 0; !audioOutputName_.empty() && i < static_cast<int>(devices_.size()); ++i) {
        const cascade::sink::AudioDevice& d = devices_[static_cast<std::size_t>(i)];
        if (d.name != audioOutputName_ || audioOutputInterface_ != audioInterfaceName(d.windowsInterface)) { continue; }
        deviceIndex_ = i;
        (void)requestAudioOpen(d.index, false);
        break;
    }
    // THE DEPTH AUTOMATIC REACHED LAST TIME (audioBufferAutoMs): an AUTOMATIC session starts there
    // - never below the 120 ms it would start at, never above 960 - so a slow computer does not
    // pay the same bad minutes at every launch. A fixed setting ignores it (and keeps it for the
    // file). It only ever starts DEEPER: a restore on an engine whose session has already gone
    // deeper than the file says leaves that alone, as AUTOMATIC -> AUTOMATIC does above. A restored
    // depth is not a raise - no health count - but since 0.99.83 it is SAID, in the Sinks rail and
    // the log: the Milan report on 0.99.81 was a launch that silently restored 960 ms, which reads
    // as "the audio is a second behind the spectrum for no reason", and neither the user nor the
    // report could tell a restored deep lead from a fresh 120 ms start.
    {
        const int remembered = cascade::sink::validAudioBufferSetting(cfg.audioBufferAutoMs)
                                   ? cfg.audioBufferAutoMs
                                   : 0;
        if (audioBufferMs_ == 0) {
            const int depth = std::clamp(remembered,
                                         cascade::sink::audioLeadMs(cascade::sink::AudioOut::kPrimeFrames),
                                         960);
            if (remembered != 0 && depth > audioLeadNowMs()) {
                rx().pipeline_.audio().setLeadFrames(cascade::sink::audioLeadFrames(depth));
                for (const auto& entry : patchDests_) {
                    if (entry.second && entry.second->leadMs() > 0) { entry.second->setLeadMs(depth); }
                }
                cascade::core::diagLogf(
                    "audio: buffer restored to %d ms (the depth automatic reached when it last ran)",
                    depth);
                rx().audioLeadNote_ = AudioLeadNote::kRestored;
                rx().audioLeadNoteMs_ = depth;
                rx().audioLeadNoteCount_ = 0;
                rx().audioLeadQuietMinutes_ = 0;   // the quiet run starts over at the restored lead
                patchQuietMinutes_.clear();
            }
            if (remembered > rx().audioBufferAutoMs_) { rx().audioBufferAutoMs_ = remembered; }
        } else {
            rx().audioBufferAutoMs_ = remembered;
        }
    }
    rx().squelchDb_ = cfg.squelchDb;
    rx().pipeline_.setSquelchDb(rx().squelchDb_);
    squelchAutoRestore(cfg.squelchAuto);   // AUTOMATIC squelch (0.99.74; stub campaign B12): quietly - a restored setting is not a decision to log
    // THE BIAS TEE IS SEEDED HERE, not inside the device branch below, so
    // that a config whose saved radio does not open (unplugged, or still on
    // its vendor driver) does not have the setting quietly rewritten to false
    // by the next save. adoptDeviceMirrors is what applies it to a radio that
    // does open - every one of these drivers switches the bias tee off during
    // open(), so it has to be re-applied afterwards or a mast-head amplifier
    // goes dark on every launch. It is PER RADIO (core/bias_tee.hpp,
    // BiasTeePanel::remembered): each radio gets back only its own.
    biasTeePanel_.remembered = cfg.biasTee;
    // THE PLUTO'S ADDRESS IS SEEDED HERE TOO, and it has to be before the
    // scanNative() further down: that is what builds the Pluto's row, the
    // row's args are "uri=" plus this box, and the restore below finds the
    // row to point the combo at by comparing args. Seeded from the config
    // even when the saved source is something else entirely, because the box
    // is the user's own typing and belongs to them, not to the session that
    // happened to open a radio.
    cascade::core::formatUtf8(plutoUri_, sizeof(plutoUri_), "%s", cfg.plutoUri.c_str());
    // The rtl_tcp server's address, seeded for the same reason and before the
    // same scanNative(): its row's args are "rtltcp=" plus this box.
    cascade::core::formatUtf8(rtlTcpAddr_, sizeof(rtlTcpAddr_), "%s", cfg.rtlTcpAddr.c_str());

    // P7 settings. All are pure DSP switches with no failure mode, and the
    // loader has already clamped every one of them into range.
    rx().deemphIndex_ = cfg.deemphasisIndex;
    rx().pipeline_.setDeemphasisUs(kDeemphUs[rx().deemphIndex_]);
    rx().stereoEnabled_ = cfg.stereoEnabled;
    rx().pipeline_.setStereoEnabled(rx().stereoEnabled_);
    rx().nrEnabled_ = cfg.nrEnabled;
    rx().nrStrength_ = cfg.nrStrength;
    rx().pipeline_.setNoiseReductionStrength(rx().nrStrength_);
    rx().pipeline_.setNoiseReductionEnabled(rx().nrEnabled_);
    {
        // AGC choice and noise blanker: the loader has clamped all four. Mode FIRST, the fixed gain after it.
        rx().agcMode_ = cfg.agcMode;
        rx().agcFixedGainDb_ = cfg.agcFixedGainDb;
        rx().nbEnabled_ = cfg.nbEnabled;
        rx().nbThresholdDb_ = cfg.nbThresholdDb;
        rx().toneKind_ = cfg.toneSquelchKind;
        rx().toneHz_ = cfg.toneSquelchHz;
        rx().toneCode_ = cfg.toneSquelchCode;
        rx().tonePol_ = cfg.toneSquelchPolarity;
        rx().toneRemove_ = cfg.toneRemove;
        rx().meterUnits_ = cfg.meterUnits;
        rx().nrMethod_ = cfg.nrMethod;
        (void)rx().pipeline_.setNoiseReductionMethod(rx().nrMethod_);
        rx().cwPitchHz_ = cfg.cwPitchHz;
        (void)rx().pipeline_.setCwPitchHz(rx().cwPitchHz_);
        rx().eqDb_ = {};
        for (std::size_t i = 0; i < cfg.eqDb.size() && i < 8; ++i) { rx().eqDb_[i] = cfg.eqDb[i]; }
        rx().audioHpHz_ = cfg.audioHighPassHz;
        rx().audioLpHz_ = cfg.audioLowPassHz;
        rx().filterShape_ = cfg.filterShape;
        rx().ctun_ = cfg.ctun;
        rx().recordIqFormat_ = cfg.recordIqFormat;
        rx().recordAudioFormat_ = cfg.recordAudioFormat;
        rx().vfoActive_ = cfg.vfoActive;
        rx().vfoOther_ = {cfg.vfoOtherHz, cfg.vfoOtherMode - 1, cfg.vfoOtherBwHz, cfg.vfoOtherMode >= 1 && cfg.vfoOtherHz > 0.0};
        rx().stereoPlaceMode_ = cfg.stereoPlaceMode;
        rx().stereoPlaceValue_ = cfg.stereoPlaceValue;
        rx().cwPeakOn_ = cfg.cwPeakOn;
        rx().cwPeakWidthHz_ = cfg.cwPeakWidthHz;
        rx().cwPeakBoostDb_ = cfg.cwPeakBoostDb;
        rx().afcOn_ = cfg.afcOn;
        rx().afcPullInHz_ = cfg.afcPullInHz;
        rx().iqCorrect_ = cfg.iqCorrect;
        rx().spectrumFft_ = cfg.spectrumFftSize;
        rx().spectrumWindow_ = cfg.spectrumWindow;
        rx().spectrumFps_ = cfg.spectrumFrameRateHz;
        pushAudioEq();
        rx().noiseSquelchOn_ = cfg.noiseSquelchOn;
        rx().noiseSquelchThresholdDb_ = cfg.noiseSquelchThresholdDb;
        rx().noiseSquelchTailMs_ = cfg.noiseSquelchTailMs;
        (void)rx().pipeline_.setNoiseSquelch(rx().noiseSquelchOn_, rx().noiseSquelchThresholdDb_, rx().noiseSquelchTailMs_);
        (void)rx().pipeline_.setChannelShape(rx().filterShape_);
        (void)rx().iqRecorder_.setSampleFormat(cascade::core::RecordKind::BasebandIq, rx().recordIqFormat_);
        (void)rx().audioRecorder_.setSampleFormat(cascade::core::RecordKind::Audio, rx().recordAudioFormat_);
        (void)rx().pipeline_.setStereoPlace(rx().stereoPlaceMode_, rx().stereoPlaceValue_);
        (void)rx().pipeline_.setCwPeak(rx().cwPeakOn_, rx().cwPeakWidthHz_, rx().cwPeakBoostDb_);
        (void)rx().pipeline_.setAfc(rx().afcOn_, rx().afcPullInHz_);
        (void)rx().pipeline_.setIqCorrection(rx().iqCorrect_);
        (void)rx().pipeline_.setSpectrum(static_cast<std::size_t>(rx().spectrumFft_), rx().spectrumWindow_, rx().spectrumFps_);
        rx().manualNotch_ = {};
        for (const cascade::core::ManualNotchSetting& n : cfg.notchBank) {
            Receiver::ManualNotchSlot& ns = rx().manualNotch_[static_cast<std::size_t>(n.slot)];
            ns.hz = n.hz;
            ns.widthHz = n.widthHz;
            ns.on = n.on;
        }
        pushManualNotches();
        (void)rx().pipeline_.setToneSquelch(rx().toneKind_, rx().toneHz_, rx().toneCode_, rx().tonePol_);
        rx().pipeline_.setToneRemove(rx().toneRemove_);
        rx().pipeline_.setAgcMode(static_cast<cascade::dsp::Agc::Mode>(rx().agcMode_));
        rx().pipeline_.setAgcFixedGain(rx().agcFixedGainDb_);
        rx().pipeline_.setNoiseBlankerThresholdDb(rx().nbThresholdDb_);
        rx().pipeline_.setNoiseBlankerEnabled(rx().nbEnabled_);
    }
    rx().notchFreqHz_ = static_cast<float>(cfg.notchFreqHz);
    rx().notchQ_ = static_cast<float>(cfg.notchQ);
    rx().pipeline_.setNotchFrequencyHz(cfg.notchFreqHz);
    rx().pipeline_.setNotchQ(cfg.notchQ);
    rx().notchEnabled_ = cfg.notchEnabled;
    rx().pipeline_.setNotchEnabled(rx().notchEnabled_);
    rx().autoNotch_ = cfg.autoNotch;
    rx().pipeline_.setAutoNotchEnabled(rx().autoNotch_);
    bandModeFollow_ = cfg.bandPlanFollowMode;
    // The passband set by hand, per mode (lane E18). The width in force is cfg.bandwidthHz, restored with the mode as it always was.
    for (std::size_t i = 0; i < modePassbandHz_.size(); ++i) {
        const auto kept = cfg.modePassbandHz.find(kModeNames[i]);
        modePassbandHz_[i] = kept == cfg.modePassbandHz.end() ? 0.0 : kept->second;
    }
    // applyConfig runs AFTER the startup loadBandPlan(), so a restored
    // selection that differs from the default has to re-load or the user's
    // chosen region silently reverts to "world" on every launch. Guarded on
    // change so the common case does not parse the directory twice.
    if (bandPlanSelection_ != cfg.bandPlanSelection) {
        bandPlanSelection_ = cfg.bandPlanSelection;
        loadBandPlan();
    }
    // THE TRANSMITTER'S SETTINGS, AND NOT ITS KEY. Everything restored here
    // is HOW it would transmit; nothing restored here can MAKE it transmit,
    // and there is nothing in AppConfig that could (core/config.hpp says why
    // at length). transmitOpen_ is cleared by startupState() before this runs
    // on a launch, so the page records what was showing at the last exit and
    // opens nothing by itself.
    transmitOpen_ = cfg.transmitOpen;
    transmitModeIndex_ = static_cast<int>(cascade::dsp::txModeFromIndex(cfg.transmitMode));
    transmitInputIndex_ = static_cast<int>(cascade::core::txInputFromIndex(cfg.transmitInput));
    transmitPowerDb_ = cfg.transmitPowerDb;
    transmitSplit_ = cfg.transmitSplit;
    transmitSplitHz_ = cfg.transmitSplitHz;
    transmitToneHz_ = cfg.transmitToneHz;
    transmitMonitor_ = cfg.transmitMonitor;
    transmitArgs_ = cfg.transmitArgs;
    transmitter_.setMode(cascade::dsp::txModeFromIndex(transmitModeIndex_));
    transmitter_.setInput(cascade::core::txInputFromIndex(transmitInputIndex_));
    transmitter_.setToneHz(transmitToneHz_);
    // The receiver's own position from the last session (the map pages are
    // told it by the window's half of the restore, AppWindow::applyConfig).
    rxSet_ = cfg.rxPositionSet;
    rxLat_ = cfg.rxLatDeg;
    rxLon_ = cfg.rxLonDeg;

    // The plugin store. Restoring the URL does NOT start a fetch - see
    // AppConfig::pluginCatalogueUrl. The catalogue is read only when the
    // user opens the store (once a session) or presses CHECK NOW. The
    // window's open flag arrives cleared (startupState): the store opens
    // from its rail key, never by itself - which is what keeps its
    // first-open read from ever being a startup fetch.
    pluginCatalogueUrl_ = cfg.pluginCatalogueUrl;
    // THE PLUGIN SITES (0.99.74): the addresses of other people's indexes the store lists beside the official catalogue. The kept copy of
    // each is merged under the official part of the list now (no network): the constructor loaded the kept official copy before it knew them.
    pluginSites_ = cfg.pluginSites;
    siteStatus_.clear();
    loadCachedSites();
    // Restored purely so it can be saved back unchanged when the user never
    // browses this session. Nothing reads it to decide whether to fetch.
    pluginLastUpdateCheck_ = cfg.pluginLastUpdateCheck;
    // Tune grants are pushed into PluginUi immediately, not just stored: the
    // plugin scan already ran in the constructor, so a tracker created during
    // it may call request_tune on its very first poll — before any rebuild
    // would have re-applied them.
    pluginTuneAllowed_ = cfg.pluginTuneAllowed;
    applyPluginTuneGrants();
    // Host API level 1: the settings grant, and the plugins' own settings -
    // loaded into the live store BEFORE the refreshPluginRunner below
    // re-attaches every plugin, so a plugin reading its settings from
    // attach() finds them there.
    pluginSettingsAllowed_ = cfg.pluginSettingsAllowed;
    applyPluginSettingsGrants();
    // Host API level 2: the TRANSMIT grant, applied on the same terms. The arming window is NOT in the config and therefore not here: a freshly loaded config always leaves it
    // CLOSED, whatever the engine was doing before (a configuration loaded mid-session closes it and unkeys too), so a restored grant is never a restored authorisation.
    pluginTransmitAllowed_ = cfg.pluginTransmitAllowed;
    applyPluginTransmitGrants();
    txPluginEnd("a configuration was loaded");
    pluginSettings_ = cfg.pluginSettings;
    pluginApi_->loadSettings(pluginSettings_);
    pluginSettingsGen_ = pluginApi_->settingsGeneration();
    // A PLUGIN RENAMED SINCE THE FILE WAS WRITTEN finds its settings (0.99.118): judged here, against the modules the start-up scan
    // loaded, and before the rebuild below re-attaches them.
    pluginSettingsNames_ = cfg.pluginSettingsNames;
    pluginSettingsLoaded_ = true;
    followPluginSettingNames();
    // STOPS ARE APPLIED, not merely stored, for a stronger version of the same
    // reason: the scan in the constructor has already built every plugin's
    // instances against the default source, so a plugin the user stopped last
    // session is running right now. refreshPluginRunner tears that set down and
    // rebuilds it without the stopped ones, which is also what the restored
    // source needs; doing it here means a stopped plugin never survives a
    // launch even for a frame.
    //
    // HOW EACH PLUGIN RUNS (0.99.73), and the one-time migration of the old stop list (restorePluginRun).
    restorePluginRun(cfg);
    // AppConfig::closedWindows is no longer applied. Until 0.79.1 every plugin
    // window appeared by itself and this list kept the ones the user had shut
    // from coming back; now no plugin window appears until the user opens it
    // from its row, so there is nothing for the list to hold back. It is
    // still read and written so older builds and this one agree on the file.
    // BEFORE the rebuild, because refreshPluginRunner is what rebuilds the
    // mute snapshot the overrides are baked into. Restored after the stops for
    // the same reason they are restored at all: a decoder the user silenced
    // last session must not come back audible for the seconds it takes them to
    // find the checkbox again.
    pluginMuteOverride_ = cfg.pluginMuteOverride;
    // The user's own presets, before the same rebuild: they are baked into
    // the preset snapshot (rebuildMuteStates) the bars and the mute read.
    userPresets_ = cfg.userPresets;
    refreshPluginRunner();

    for (int i = 0; i < 8; ++i) {
        if (cfg.mode == kModeNames[i]) {
            commitModeIndex(i);
            break;  // an unknown mode name keeps the construction default
        }
    }

    // THE CONVERTERS, BEFORE ANY SOURCE IS RESTORED: cfg.centerHz is the AIR
    // frequency the last session was on, and the radio below is told it
    // through its own converter (radioHzForSource / applyConverterForSource).
    // A sound card's converter written under its full ALSA name (before the
    // identity key) is moved to the key it is looked up by now
    // (gui::soundCardConverterKey); nothing else is touched.
    converters_ = cascade::gui::migrateSoundCardConverterKeys(cascade::core::sanitiseConverters(cfg.converters));
    // The crystal correction (0.99.56), BEFORE the source restore below: the
    // restored radio's install applies its own value (applyPpmForSource).
    ppmCorrectionOn_ = cfg.ppmCorrection;
    ppmValues_ = cascade::core::sanitisePpmValues(cfg.ppm);
    // Each Airspy's gain mode, gains and decimation, put back by
    // adoptDeviceMirrors on that radio's own open, like the bias tee.
    airspyMemory_ = cfg.airspy;
    // Each radio's Auto gain switch, put back by adoptDeviceMirrors on that
    // radio's own open (0.99.73). Seeded here, before any open, so a saved
    // radio that does not open this launch keeps its entry for the next save.
    autoGainMemory_ = cfg.autoGainByRadio;
    // Each radio's manual gain (0.99.75), put back by adoptDeviceMirrors on that radio's
    // own open - seeded here for the same reason as the switch above.
    manualGainMemory_ = cfg.manualGainByRadio;

    // Source restore. The generator is always safe (it is already active);
    // a file is restored only if the path still opens; a Soapy device only
    // if its args re-open. Any failure falls back to the generator silently
    // except for lastError shown once in the Source section (sourceError_).
    //
    // The sound card's settings come back whatever the source is, so the row
    // shows what was set up last time (the same rule as the I/Q file's path).
    soundCard_ = cascade::gui::soundCardFromConfig(cfg.soundCard);
    std::optional<rre::SettingFromScope> restoringSource(std::in_place, rre::SettingFrom::Restore);
    if (cfg.sourceKind == "soundcard") {
        // ON A WORKER, like every other sound card open: the first frame is
        // drawn on the generator and the card replaces it when it answers
        // (app_window_soundcard.cpp). Until then - and for the rest of the
        // session if it never does - the config goes on naming it; the combo
        // names it too only once the open has actually failed.
        rx().restoreKeep_ = cascade::gui::rememberedSourceAfterFailedOpen(
            cfg.sourceKind, cfg.soapyArgs, cfg.nativeArgs, cfg.iqFilePath, cfg.sampleRateHz);
        soundCardRemembered_ = soundCard_;  // the card the config names, whatever the section becomes
        rx().restoreKeepLabel_.clear();
        sourceSel_ = kSoundCardRow;
        launchSoundCardOpen(/*restore=*/true, soundCard_);
        cascade::core::diagLogf("source: restoring the sound card (%s)",
                                cascade::source::loggableSoundCardDescription(soundCard_).c_str());
    } else if (cfg.sourceKind == "file") {
        auto file = std::make_unique<cascade::source::IqFileSource>();
        if (file->open(cfg.iqFilePath)) {
            const double fileRadioHz = radioHzForSource("file", std::string(), cfg.centerHz);
            if (fileRadioHz >= 0.0) { file->setCenterFrequencyHz(fileRadioHz); }
            iqOpenPath_ = cfg.iqFilePath;
            // No open can be in flight during the startup restore, but the
            // counter's contract is "every install bumps it" — an invariant
            // with an exception in it is one nobody can rely on later.
            ++rx().sourceGen_;
            installSource(std::move(file));
            rx().sourceKind_ = "file";
            applyConverterForSource();
            sourceSel_ = 1;
            followInputRate();
            cascade::core::diagLogf("source: restored an I/Q file at %.0f S/s",
                                    rx().pipeline_.activeSource().sampleRateHz());
        } else {
            rx().sourceError_ = file->lastError();
            // THE FACT, NEVER THE PATH - and the reason is five lines up in the
            // Open handler: a file name is the user's own data. The source's
            // error string is "cannot open file: <full absolute path>", and
            // this line goes to the ring, which means it goes into every crash
            // report, every hang report and the Copy diagnostics bundle. The
            // full text stays in sourceError_, which is shown on screen to the
            // person who already knows what they opened.
            cascade::core::diagWarnf("source: the saved I/Q file did not reopen");
            cascade::core::health::noteRecovered(cascade::core::health::Recovered::IqFileGone);

            // ...AND THE CONFIG GOES ON NAMING IT, exactly as it does for a
            // radio that did not reopen (see the device branch below). A
            // recording goes missing the same ways a dongle does - an
            // external drive unplugged, a folder renamed, the capture moved -
            // and until 0.94.1 this branch left iqOpenPath_ empty, so the
            // exit save wrote sourceKind "siggen" with iqFilePath BLANK: one
            // session with the drive out and FoxSDR could not even say which
            // file it had been playing. The saved path is remembered instead,
            // and the box is filled in with it so the user can plug the drive
            // back in and press Open without typing it again.
            rx().restoreKeep_ = cascade::gui::rememberedSourceAfterFailedOpen(
                cfg.sourceKind, cfg.soapyArgs, cfg.nativeArgs, cfg.iqFilePath, cfg.sampleRateHz);
            // WHAT THE SOURCE SECTION CALLS IT: the file's own name, not the
            // whole path, because the preview it goes into is one combo wide
            // and a recording lives several folders deep. Never logged - the
            // rule above is about the ring, and this string only ever reaches
            // the screen of the person who chose the file.
            rx().restoreKeepLabel_ = cascade::gui::fileNameOf(cfg.iqFilePath);
            // ...and the line says that the generator is what runs, as a radio's does and as an added radio's file does (lane RF2): the status chip follows it.
            rx().sourceError_ = cascade::gui::radioNotOpenedSentence(rx().restoreKeepLabel_, rx().sourceError_);
            // Nothing is ticked in the dropdown, for the same reason the
            // device branch gives: the generator is not what the user chose.
            sourceSel_ = -1;
        }
    } else if ((cfg.sourceKind == "soapy" && !cfg.soapyArgs.empty()) ||
               (isNativeSourceKind(cfg.sourceKind) && !cfg.nativeArgs.empty())) {
        // The native list has to exist before the rule below can read it, and
        // nothing has drawn a frame yet. It costs a SetupAPI walk and opens
        // nothing (scanNative), so it is safe here where the Soapy scan
        // deliberately is not.
        scanNative(/*waitForSdrPlay=*/cfg.sourceKind == "sdrplay");  // (an SDRplay radio's restore needs its row: CF3)
        std::string kind = cfg.sourceKind;
        std::string args = (kind == "soapy") ? cfg.soapyArgs : cfg.nativeArgs;
        std::string fallbackSoapyArgs;

        // PREFER THE NATIVE DRIVER, AUTOMATICALLY, AND SAY SO. A config
        // written before 0.91.0 says "soapy, driver=rtlsdr" because that was
        // the only way to reach the dongle; the user is not going to reopen
        // the Source section to switch over, and should not have to. See
        // gui::preferNativeFor for what "the same dongle" means and why a
        // saved serial has to match.
        if (const std::optional<cascade::source::NativeDeviceInfo> nat =
                cascade::gui::preferNativeFor(cfg.sourceKind, cfg.soapyArgs, nativeDevices_)) {
            cascade::core::diagLogf(
                "source: opening %s natively (was SoapySDR %s)",
                modelFromNativeLabel(nat->label).c_str(),
                cascade::core::sanitiseDevice(cfg.soapyArgs).c_str());
            fallbackSoapyArgs = cfg.soapyArgs;
            kind = nat->driver;
            args = nat->args;
        }

        // Seeded BEFORE the open, because openDeviceSync applies it as part of
        // bringing the device up - the port has to be right from the first
        // sample, not corrected afterwards.
        rx().deviceAntenna_ = cfg.soapyAntenna;
        // THE SAVED RADIO'S OPEN BEGINS (the journal): on disk before the driver is called.
        journalOpenStart(kind, args, cascade::core::radioreport::Trigger::StartupRestore, cfg.sampleRateHz);
        const auto restoreBegan = std::chrono::steady_clock::now();
        auto dev = openDeviceSync(kind, args, cfg.sampleRateHz, /*hasFallbackRoute=*/!fallbackSoapyArgs.empty());
        const long long restoreOpenMs =
            static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - restoreBegan).count());
        if (!dev && !fallbackSoapyArgs.empty() &&
            cascade::gui::nativeOpenShouldFallBack(rx().sourceError_)) {
            // The dongle is one whose tuner the native driver does not
            // drive, or an E4000 it leaves to SoapySDR. It opened perfectly
            // well through SoapySDR before and must go on doing so.
            cascade::core::diagWarnf(
                "source: the native %s driver refused the saved radio (%s); opening it "
                "through SoapySDR instead",
                kind.c_str(), rx().sourceError_.c_str());
            // THE ROUTE THAT WAS TAKEN, in the journal (radio reports, G6): the native driver refused and SoapySDR is tried.
            cascade::core::radioreport::noteRecovery(kind, args, "start", "routefallback", rx().sourceError_);
            // and the native driver's own failure, as the radio_fail it is (the route taken afterwards is the recovery above)
            reportFailedOpen(kind, args, rx().sourceError_, cascade::core::radioreport::Trigger::StartupRestore, /*superseded=*/false, cfg.sampleRateHz, restoreOpenMs);
            const std::string nativeKey = cascade::core::converterRadioKey(kind, args);
            noteNativeOpen(kind, args, false);
            kind = "soapy";
            args = fallbackSoapyArgs;
            dev = openDeviceSync(kind, args, cfg.sampleRateHz);
            // The radio the user chose, reached another way: its converter
            // comes with it (before the saved frequency is converted below).
            if (dev) { noteConverterFallback(nativeKey, cascade::core::converterRadioKey(kind, args)); }
            cascade::core::radioreport::noteRecovery(kind, args, dev ? "ok" : "gave-up", "routefallback");
        }
        if (dev) {
            // The saved AIR frequency, told to the radio through the
            // converter remembered for it (the radio has not been installed
            // yet, so the pipeline's view cannot do it here).
            // A frequency the converter cannot deliver (0 Hz or below at the
            // radio) is not sent at all; the radio stays at its own default.
            const double radioHz = radioHzForSource(kind, args, cfg.centerHz);
            // WHETHER THE RADIO TOOK IT (lane RF2): a saved frequency it will not tune to was dropped without a word. Said below, once the radio is installed.
            bool savedFrequencyTaken = false;
            g_tuneRefusalMark = rre::refusalSequence();   // (noteTuneRefused reads it: a refusal the driver has already filed is not filed again)
            if (radioHz > 0.0 || !cascade::core::converterActive(converterForKey(
                                     cascade::core::converterRadioKey(kind, args)))) {
                // Through the radio's crystal correction too (0.99.56).
                savedFrequencyTaken = dev->setCenterFrequencyHz(
                    ppmPreTellHz(kind, args, dev->hasFrequencyCorrection(), radioHz));
            }
            rx().device_ = dev.get();
            rx().soapyView_ = dynamic_cast<cascade::source::SoapySource*>(rx().device_);
            rx().deviceArgs_ = args;
            rx().deviceModel_ = (kind == "soapy") ? cascade::core::sanitiseDevice(args)
                                             : modelFromNativeLabel(nativeLabelFor(kind, args));
            if (kind == "soapy") {
                cfgSoapyArgs_ = args;
                cfgNativeArgs_ = cfg.nativeArgs;
            } else {
                cfgNativeArgs_ = args;
                // THE SOAPY ARGS ARE KEPT even though a native driver is what
                // opened: they are what the prefer-native rule reads on the
                // NEXT launch, and throwing them away would make the first
                // native session the last one that could ever fall back.
                cfgSoapyArgs_ = cfg.soapyArgs;
            }
            ++rx().sourceGen_;  // same invariant as the file branch above
            installSource(std::move(dev));
            rx().sourceKind_ = kind;
            // THE SAVED RADIO OPENED (0.99.64, core/health_events.hpp): counted
            // like any other open. This runs BEFORE the application has read
            // whether usage reporting is on, and the ledger holds what it is
            // given until it has (telemetryStartup).
            cascade::core::health::noteRadioOpen(kind);
            healthWatchSamples(kind);
            applyConverterForSource();
            noteNativeOpen(kind, args, true);
            applyOneRadioRows();
            // Point the combo at the restored device if this machine still
            // enumerates it; -1 otherwise (preview falls back to live name).
            sourceSel_ = -1;
            if (kind == "soapy") {
                for (std::size_t i = 0; i < soapyDevices_.size(); ++i) {
                    if (soapyDevices_[i].args == args) {
                        sourceSel_ = soapyRowBase() + static_cast<int>(i);
                    }
                }
            } else {
                for (std::size_t i = 0; i < nativeDevices_.size(); ++i) {
                    if (nativeDevices_[i].args == args) {
                        sourceSel_ = kNativeRowBase + static_cast<int>(i);
                    }
                }
            }
            followInputRate();
            cascade::core::diagLogf("source: restored %s (%s) at %.0f S/s",
                                    rx().deviceModel_.c_str(), kind.c_str(),
                                    rx().pipeline_.activeSource().sampleRateHz());
            journalOpenOk(kind, args, cascade::core::radioreport::Trigger::StartupRestore, cfg.sampleRateHz, restoreOpenMs);
            journalSettingsAtOpen(kind, args);
            // The same sentence a typed frequency gets: what was asked, and the range (nothing for a refusal inside it, which is a busy driver).
            if (!savedFrequencyTaken && cfg.centerHz > 0.0) { savedTuneRefusedCentreHz = cfg.centerHz; }   // (KM2: said once the offset is applied, further down)
        } else {
            // THE SAVED RADIO WOULD NOT OPEN, counted anonymously (0.99.64,
            // core/health_events.hpp): the driver kind and a reason class,
            // nothing of the message - which quotes the device arguments back.
            // The most common failure there is, and the first thing this run does.
            cascade::core::health::noteRadioFail(kind, rx().sourceError_);
            // ...AND AS ITS OWN REPORT (radio reports, D4): the reason is the driver's sentence before it is wrapped in the radio's name below.
            reportFailedOpen(kind, args, rx().sourceError_, cascade::core::radioreport::Trigger::StartupRestore, /*superseded=*/false, cfg.sampleRateHz, restoreOpenMs);
            // WHY, AS ONE WORD (0.99.92): the same reason class the count above files it under; the driver's own message quotes the device arguments back
            // (below), so it enters the log only for a SoapySDR radio, scrubbed (openFailureWords), and never for a native one. Taken HERE, before the sentence at the end of this
            // branch wraps sourceError_ in the radio's name. The 0.99.91 field report had to be read off the anonymous counts to learn that the
            // saved radio was merely busy; the log said only that it "did not reopen".
            const std::string whyClass = cascade::core::health::radioFailWhy(kind, rx().sourceError_);
            const cascade::core::health::RadioReason failedReason = cascade::core::health::classifyRadioOpen(kind, rx().sourceError_);
            const bool failedBusy = failedReason == cascade::core::health::RadioReason::Busy;
            const bool waitMayCure = cascade::gui::savedRadioFailureWorthRetry(
                failedBusy, cascade::gui::savedNetworkServerNotThere(kind, failedReason == cascade::core::health::RadioReason::Absent || failedReason == cascade::core::health::RadioReason::Timeout, rx().sourceError_));
            // openDeviceSync already set sourceError_. A radio that was there last
            // session and is not there now is the single most common support
            // question this product gets - but the driver's own message quotes
            // the device ARGUMENTS back, and those carry the serial number.
            // Same rule as the line above and as every other place these
            // strings are recorded: the sanitised model, never the raw args.
            //
            // THE MODEL OF THE RADIO THAT WAS TRIED (0.99.36). This used to
            // print cfg.soapyArgs, which is empty for every native radio, so
            // the field logs read "the saved radio (, sdrplay) did not
            // reopen" and named nothing.
            std::string triedModel = (kind == "soapy")
                                         ? cascade::core::sanitiseDevice(args)
                                         : modelFromNativeLabel(nativeLabelFor(kind, args));
            if (triedModel.empty() || triedModel == args) { triedModel = kind; }
            cascade::core::diagWarnf(
                "source: the saved radio (%s, %s) did not reopen (%s)%s - the receiver is on the "
                "signal generator and the radio stays saved",
                triedModel.c_str(), kind.c_str(), whyClass.c_str(),
                // THE VENDOR'S OWN WORDS, for a SoapySDR radio only (a log line that said just "(vendor)" left a failed B200 reopen unexplained). A native
                // radio's sentence stays out of the ring: it is the usb layer's own and quotes the device.
                kind == "soapy" ? (", the driver said: " + cascade::core::radioreport::openFailureWords(kind, args, rx().sourceError_)).c_str() : "");

            // ...AND THE CONFIG GOES ON NAMING IT. The session runs on the
            // generator above, which is right - it has to run on something -
            // but the exit save reads sourceKind_ and the cfg*Args_ mirrors,
            // and those describe the generator. Before this, ONE session with
            // the dongle unplugged, held by another program, or held by a
            // second copy of FoxSDR (the report that found this) wrote back
            // "siggen" with both args slots empty and the radio was gone for
            // good. The SAVED values are remembered here, unchanged, so the
            // next start tries exactly what this one tried. See
            // gui::rememberedSourceAfterFailedOpen and gui::sourceToSave.
            rx().restoreKeep_ = cascade::gui::rememberedSourceAfterFailedOpen(
                cfg.sourceKind, cfg.soapyArgs, cfg.nativeArgs, cfg.iqFilePath, cfg.sampleRateHz);

            // WHAT THE SOURCE SECTION CALLS IT. The enumerated label is the
            // best name when this machine can still see the radio (in use by
            // another program is exactly that case); when it cannot,
            // nativeLabelFor hands back the args verbatim, which for a native
            // device is nothing but a serial - so the driver key is used
            // instead. Not a privacy rule like the log line above, because
            // this string never leaves the screen; it is simply not a name.
            std::string label = (kind == "soapy") ? cascade::core::sanitiseDevice(args)
                                                  : modelFromNativeLabel(nativeLabelFor(kind, args));
            if (label.empty() || label == args) { label = kind; }
            rx().restoreKeepLabel_ = label;
            // A RADIO THAT WAS ONLY BUSY IS TRIED AGAIN once the engine is running (0.99.92, engine/saved_radio_retry.hpp): the previous FoxSDR,
            // still letting go of the dongle after the in-app updater, is the case that was found. Armed for BUSY alone; the stamp is the retry
            // clock's now, so the first try is 2 s after this failure.
            if (waitMayCure && rx().restoreKeep_.valid()) {
                rx().savedRadioRetryBusy_ = true;
                rx().savedRadioRetryAttempts_ = 0;
                rx().savedRadioRetryLastFailSec_ = retryClockS();
                cascade::core::diagLogf(
                    failedBusy ? "source: the saved radio is in use by another program - trying it again in 2, 4, 8 and 16 s"
                               : "source: the saved rtl_tcp server did not answer - trying it again in 2, 4, 8 and 16 s");
                if (failedBusy) { offerHandoff(kind, args, cfg.sampleRateHz, -1); }   // FIELD FIX A2: is the holder another FoxSDR window? (the answer cancels these retries)
            }
            // NOT PLUGGED IN is not waited out by a timer: the radio is opened when it arrives (armSavedRadioArrival).
            if (!waitMayCure) { armSavedRadioArrival(failedReason); }
            // Which radio, why, and where the receiver is - the driver's own
            // reason is kept verbatim inside the sentence (0.99.36).
            // WHO HAS THE RADIO (lane KM1, row 12): the saved radio at start-up is refused for the same reason, so the same sentence follows the driver's words here (on the line
            // only; `rx().sourceError_` is not what the report, the log or the classifier read).
            if (failedBusy && cascade::usb::errorSaysInUse(rx().sourceError_)) {
                const std::string holderLine = cascade::core::holder::holderSentence(cascade::core::holder::whoHoldsTheRadio(vmwareHold_.held()));
                if (!holderLine.empty()) { rx().sourceError_ += ". " + holderLine; }
            }
            // A SAVED SDRPLAY RADIO THE SERVICE DOES NOT LIST (0.99.121, SQ1, to-fix row 45): the reason alone quotes the saved arguments back and says nothing of what
            // IS there. The sentence below goes before the stand-in tail, on the screen only (the report above was filed with the driver's reason, unchanged).
            if (kind == "sdrplay" && failedReason == cascade::core::health::RadioReason::Absent) {
                std::vector<cascade::source::SdrPlayListedRadio> listed;
                for (const cascade::source::NativeDeviceInfo& d : nativeDevices_) {
                    if (d.driver == "sdrplay") { listed.emplace_back(modelFromNativeLabel(d.label), d.args); }
                }
                const std::string advice = cascade::source::sdrPlaySavedRadioAdvice(args, listed);
                if (!advice.empty()) { rx().sourceError_ += ". " + advice; }
            }
            rx().sourceError_ = cascade::gui::radioNotOpenedSentence(cascade::gui::notOpenedName(kind, label), rx().sourceError_);
            // NOTHING IS TICKED IN THE DROPDOWN. -1 is the same "the live
            // source is not one of these rows" the Refresh path uses; the
            // preview names the saved radio instead, so the generator is
            // never shown as though the user had picked it.
            sourceSel_ = -1;
            noteNativeOpen(kind, args, false);
            applyOneRadioRows();   // (the radio's SoapySDR row is offered now, if it has one; the box stays on no row)
        }
    } else if (cfg.sourceKind == "soapy" || isNativeSourceKind(cfg.sourceKind)) {
        // A SAVED RADIO KIND WITH NO DEVICE NAMED (found on real hardware 2026-11-13 and again 2026-11-16): every branch above wants arguments, so a
        // config that says "rtlsdr" and names no dongle fell through all of them and the signal generator ran with no error at all. It is an open that
        // failed, said in a plain sentence on the screen and filed like every other failed open.
        const std::string noneWhy = "the saved settings name this kind of radio but not which one";
        rx().sourceError_ = cascade::gui::radioNotOpenedSentence(cfg.sourceKind, noneWhy);
        cascade::core::diagWarnf("source: the saved %s source names no device - the generator runs instead", cfg.sourceKind.c_str());
        reportFailedOpen(cfg.sourceKind, std::string(), noneWhy, cascade::core::radioreport::Trigger::StartupRestore, /*superseded=*/false, cfg.sampleRateHz, -1);
        sourceSel_ = -1;
    }
    if (rx().sourceKind_ == "siggen") {
        // Generator kept (or fallen back to): carry the saved center so the
        // readout matches the last session. Nominal-center set cannot fail -
        // unless the user set a converter on the generator that cannot
        // deliver that air frequency, which then leaves the nominal alone.
        applyConverterForSource();
        rx().pipeline_.activeSource().setCenterFrequencyHz(cfg.centerHz);
    }
    restoringSource.reset();


    // VFO after the source/rate restore so the clamps use the REAL rates the
    // chain ended up with, not whatever the file claimed.
    const double bwHi = kVfoBwMaxChanFrac * rx().pipeline_.channelRateHz();
    rx().vfoBandwidthHz_ = std::max(kVfoBwMinHz, std::min(cfg.bandwidthHz, bwHi));
    applyChannelBandwidth();
    // The combo's tick, and -1 for a saved bandwidth that is none of the steps
    // - a config written while a plugin preset had the VFO at its own width.
    // The combo letters vfoBandwidthHz_ itself either way.
    rx().bandwidthIndex_ = bandwidthStepIndex(rx().vfoBandwidthHz_);
    double off = cfg.vfoOffsetHz;
    const double lim = 0.5 * rx().pipeline_.inputRateHz() - 0.5 * rx().vfoBandwidthHz_;
    off = (lim > 0.0) ? std::clamp(off, -lim, lim) : 0.0;
    rx().pipeline_.setVfoOffsetHz(off);
    rx().vfoOffsetKhz_ = static_cast<float>(off / 1000.0);
    if (savedTuneRefusedCentreHz.has_value()) { noteTuneRefused(*savedTuneRefusedCentreHz, /*isPluginPreset=*/false); }
    // The context a report describes the session by is rendered NOW, with the config applied (the window used to render it
    // at the top of run(); from here the engine is the one writer).
    diagContextHave_ = false;
    pumpDiagContext();
    // RADIOS 2 TO 8 (engine stage 5): through RADIO_ADD and the ordinary ops, last, so that the first radio's restore (which settled the band plan, the converters,
    // the per-device memories and the output) is what they come back against. A file without `radios` restores no one.
    restoreSavedRadios(cfg);
    loadSchedule(cfg.schedule);   // the timed recordings (engine_schedule.cpp)
    restorePluginRadios(cfg);
}

// THE RECEIVER'S HALF OF THE CONFIG SNAPSHOT (engine stage 3a): every line of
// AppWindow::currentConfig that read the receiver, in their order. Every field
// of AppConfig is written by exactly one half. Not const: the usage report's
// journal (telemetryJournal) accrues the session as it is written.
void Engine::fillConfig(cascade::core::AppConfig& cfg) {
    // The web server's and the CAT listener's fields (stage 5a; the only writer since 5b - the window's own copies are gone).
    servers_.store(cfg);
    // WHICH SOURCE THE FILE NAMES, which is not always the one that is
    // running: a restore that could not open the saved radio leaves the
    // generator installed and the radio remembered, and the radio is what
    // goes back into the file. Everything else - a clean restore, any
    // deliberate switch - is the live source, exactly as before.
    // WHILE THE PATCH PAGE HOLDS THE RECEIVER'S RADIO (0.99.17) the receiver
    // runs on the generator only because the page borrowed its radio, so the
    // radio is what is saved - the same rule as a restore that could not
    // open it, applied here rather than by borrowing that state, which would
    // also relabel the Source panel.
    cascade::gui::RememberedSource keep = rx().restoreKeep_;
    if (patchMainKeep_.valid) {
        keep = cascade::gui::RememberedSource{};
        keep.kind = patchMainKeep_.kind;
        if (patchMainKeep_.kind == "soapy") {
            keep.soapyArgs = patchMainKeep_.args;
            keep.nativeArgs = cfgNativeArgs_;
        } else if (patchMainKeep_.kind == "soundcard") {
            // A lent sound card is named by cfg.soundCard (below, the card as
            // it was lent - patchMainKeep_.card); both radio slots keep what
            // they had.
            keep.soapyArgs = cfgSoapyArgs_;
            keep.nativeArgs = cfgNativeArgs_;
        } else {
            keep.nativeArgs = patchMainKeep_.args;
            keep.soapyArgs = cfgSoapyArgs_;
        }
        keep.sampleRateHz = patchMainKeep_.rateHz;
    }
    const cascade::gui::SavedSource src = cascade::gui::sourceToSave(
        rx().sourceKind_, cfgSoapyArgs_, cfgNativeArgs_, iqOpenPath_,
        rx().pipeline_.activeSource().sampleRateHz(), keep);
    cfg.sourceKind = src.kind;
    cfg.soapyAntenna = rx().deviceAntenna_;
    // ONE SLOT PER FAMILY, and BOTH are written on every save - not just the
    // one belonging to whatever is open. The Soapy args of a radio now being
    // driven natively are what the prefer-native rule reads on the next
    // launch and what the tuner fallback needs; dropping them the moment the
    // native driver takes over would make the first native session the last
    // one that could ever fall back. See AppConfig::nativeArgs.
    cfg.soapyArgs = src.soapyArgs;
    cfg.nativeArgs = src.nativeArgs;
    cfg.lookForNetworkUsrps = lookForNetworkUsrps_;
    cfg.pluginPressureOfferOff = pluginPressureOfferOff_;
    cfg.biasTee = biasTeePanel_.remembered;
    // Every radio's converter, including those not open now: a converter is
    // part of how that radio is cabled, and must survive a session without it.
    cfg.converters = converters_;
    // Every Airspy's gain mode, gains and decimation, open now or not.
    cfg.airspy = airspyMemory_;
    // Each radio's Auto gain switch (0.99.73) and manual gain (0.99.75): kept in the radio's own map, open now or not.
    // The audio buffer: the chosen value (0 = AUTOMATIC) and the depth automatic reached (0.99.73).
    cfg.audioBufferMs = audioBufferMs_;
    cfg.audioOutputName = audioOutputName_;
    cfg.audioOutputInterface = audioOutputInterface_;
    cfg.audioBufferAutoMs = rx().audioBufferAutoMs_;
    // The crystal correction (0.99.56): the switch and every radio's value.
    cfg.ppmCorrection = ppmCorrectionOn_;
    cfg.ppm = ppmValues_;
    cfg.autoGainByRadio = autoGainMemory_;
    cfg.manualGainByRadio = manualGainMemory_;
    // WHAT IS IN THE BOX, not what opened. A Pluto that is on the bench has
    // its address in nativeArgs as well; this field is the typing, and it has
    // to survive a launch in which the board never answered so it can be
    // corrected next time rather than retyped from nothing.
    cfg.plutoUri = plutoUri_;
    cfg.rtlTcpAddr = rtlTcpAddr_;
    // THE FILE THIS SESSION PLAYED, or the one it could not find. Normally
    // iqOpenPath_, which is the last recording that actually opened; when the
    // saved source was a file and the restore could not open it, the same
    // decision that keeps a missing radio in the config keeps the path (see
    // gui::sourceToSave). Before that, one session with the drive unplugged
    // wrote this out EMPTY - the path box came back blank on the next start
    // and nothing anywhere said which file had gone.
    cfg.iqFilePath = src.filePath;
    // THE SOUND CARD THAT RAN, never the Source section's unopened edits: the
    // next launch opens exactly what is written here. The running card; the
    // card the patch page has borrowed; the card a failed restore, a re-Open's
    // release or a hand-back left remembered; and only when there is none of
    // those, the section's settings - the card as last set up
    // (gui::soundCardToSave).
    cfg.soundCard = cascade::gui::soundCardToConfig(cascade::gui::soundCardToSave(
        rx().sourceKind_, soundCardLive_, patchMainKeep_.valid && patchMainKeep_.kind == "soundcard",
        patchMainKeep_.card, rx().restoreKeep_.kind == "soundcard", soundCardRemembered_, soundCard_));
    cfg.centerHz = askedCentreHz();  // (a retune a quit will never send is still the frequency the user left the radio on)
    cfg.mode = kModeNames[rx().modeIndex_];
    cfg.bandwidthHz = rx().vfoBandwidthHz_;
    cfg.squelchDb = rx().squelchDb_;
    cfg.squelchAuto = rx().squelchAuto_;
    cfg.volume = rx().volume_;
    cfg.dbMin = rx().dbMin_;
    cfg.dbMax = rx().dbMax_;
    cfg.vfoOffsetHz = rx().pipeline_.vfoOffsetHz();
    // The live rate, EXCEPT when the source being saved is a remembered radio
    // rather than the generator standing in for it: the generator's fixed
    // 2 MS/s is not a rate the user ever chose for their receiver, and it is
    // the number the next start would hand to the driver's open().
    cfg.sampleRateHz = src.sampleRateHz;
    cfg.stereoEnabled = rx().stereoEnabled_;
    cfg.deemphasisIndex = rx().deemphIndex_;
    cfg.nrEnabled = rx().nrEnabled_;
    cfg.nrStrength = rx().nrStrength_;
    {
        const Receiver& rxa = rx();
        cfg.agcMode = rxa.agcMode_;
        cfg.agcFixedGainDb = agcFixedGainShown(rxa);
        cfg.nbEnabled = rxa.nbEnabled_;
        cfg.nbThresholdDb = rxa.nbThresholdDb_;
        cfg.toneSquelchKind = rxa.toneKind_;
        cfg.toneSquelchHz = rxa.toneHz_;
        cfg.toneSquelchCode = rxa.toneCode_;
        cfg.toneSquelchPolarity = rxa.tonePol_;
        cfg.toneRemove = rxa.toneRemove_;
        cfg.meterUnits = rxa.meterUnits_;
        cfg.nrMethod = rxa.nrMethod_;
        cfg.cwPitchHz = rxa.cwPitchHz_;
        cfg.eqDb.clear();
        for (double g : rxa.eqDb_) {
            if (g != 0.0) {
                cfg.eqDb.assign(rxa.eqDb_.begin(), rxa.eqDb_.end());
                break;
            }
        }
        cfg.audioHighPassHz = rxa.audioHpHz_;
        cfg.audioLowPassHz = rxa.audioLpHz_;
        cfg.filterShape = rxa.filterShape_;
        cfg.ctun = rxa.ctun_;
        cfg.recordIqFormat = rxa.recordIqFormat_;
        cfg.recordAudioFormat = rxa.recordAudioFormat_;
        cfg.vfoActive = rxa.vfoActive_;
        cfg.vfoOtherHz = rxa.vfoOther_.set ? rxa.vfoOther_.hz : 0.0;
        cfg.vfoOtherMode = rxa.vfoOther_.set ? rxa.vfoOther_.mode + 1 : 0;
        cfg.vfoOtherBwHz = rxa.vfoOther_.set ? rxa.vfoOther_.bwHz : 0.0;
        cfg.stereoPlaceMode = rxa.stereoPlaceMode_;
        cfg.stereoPlaceValue = rxa.stereoPlaceValue_;
        cfg.cwPeakOn = rxa.cwPeakOn_;
        cfg.cwPeakWidthHz = rxa.cwPeakWidthHz_;
        cfg.cwPeakBoostDb = rxa.cwPeakBoostDb_;
        cfg.afcOn = rxa.afcOn_;
        cfg.afcPullInHz = rxa.afcPullInHz_;
        cfg.iqCorrect = rxa.iqCorrect_;
        cfg.spectrumFftSize = rxa.spectrumFft_;
        cfg.spectrumWindow = rxa.spectrumWindow_;
        cfg.spectrumFrameRateHz = rxa.spectrumFps_;
        cfg.noiseSquelchOn = rxa.noiseSquelchOn_;
        cfg.noiseSquelchThresholdDb = rxa.noiseSquelchThresholdDb_;
        cfg.noiseSquelchTailMs = rxa.noiseSquelchTailMs_;
        cfg.notchBank.clear();
        for (std::size_t i = 0; i < rxa.manualNotch_.size(); ++i) {
            const Receiver::ManualNotchSlot& ns = rxa.manualNotch_[i];
            if (ns.on || ns.hz != 1000.0 || ns.widthHz != 50.0) { cfg.notchBank.push_back({static_cast<int>(i), ns.hz, ns.widthHz, ns.on}); }
        }
    }
    cfg.notchEnabled = rx().notchEnabled_;
    cfg.notchFreqHz = static_cast<double>(rx().notchFreqHz_);
    cfg.notchQ = static_cast<double>(rx().notchQ_);
    cfg.autoNotch = rx().autoNotch_;
    cfg.bandPlanFollowMode = bandModeFollow_;
    cfg.modePassbandHz = {};   // the passband set by hand, per mode (lane E18): only the modes a hand has set
    for (std::size_t i = 0; i < modePassbandHz_.size(); ++i) {
        if (modePassbandHz_[i] > 0.0) { cfg.modePassbandHz[kModeNames[i]] = modePassbandHz_[i]; }
    }
    cfg.bandPlanSelection = bandPlanSelection_;
    cfg.transmitOpen = transmitOpen_;
    cfg.transmitMode = transmitModeIndex_;
    cfg.transmitInput = transmitInputIndex_;
    cfg.transmitPowerDb = transmitPowerDb_;
    cfg.transmitSplit = transmitSplit_;
    cfg.transmitSplitHz = transmitSplitHz_;
    cfg.transmitToneHz = transmitToneHz_;
    cfg.transmitMonitor = transmitMonitor_;
    cfg.transmitArgs = transmitArgs_;
    // AND NOTHING FOR THE KEY: the key rules' state (who holds it, the
    // latch, the marks, the consent) and the transmitter's latch are not written, because AppConfig has nowhere
    // to put them and must not grow one. A saved key is a radio that comes up transmitting.
    cfg.rxPositionSet = rxSet_;
    cfg.rxLatDeg = rxLat_;
    cfg.rxLonDeg = rxLon_;
    cfg.pluginCatalogueUrl = pluginCatalogueUrl_;
    cfg.pluginSites = pluginSites_;
    cfg.pluginLastUpdateCheck = pluginLastUpdateCheck_;
    cfg.pluginTuneAllowed = pluginTuneAllowed_;
    cfg.pluginSettingsAllowed = pluginSettingsAllowed_;
    cfg.pluginTransmitAllowed = pluginTransmitAllowed_;   // the grant is saved; the arming window never is (stub campaign B13)
    cfg.pluginSettings = pluginSettings_;
    cfg.pluginSettingsNames = pluginSettingsNames_;
    // The old file-name list is dropped (0.99.73): applyConfig migrated it, by id, into pluginRun, and an older build that reads this file
    // sees nothing stopped rather than a stale list. AUTO is the default and is never written.
    cfg.pluginsStopped.clear();
    cfg.pluginRun.clear();
    for (const auto& [id, mode] : pluginRun_) {
        if (mode != cascade::core::PluginRun::Auto) { cfg.pluginRun[id] = cascade::core::pluginRunWord(mode); }
    }
    // closedWindows is written empty: nothing reads it since 0.79.1 (see
    // applyConfig), and an empty list is what an older build would take to
    // mean "no window was shut" - the nearest true statement it can make
    // about a session in which windows only ever open by hand.
    cfg.closedWindows.clear();
    cfg.pluginMuteOverride = pluginMuteOverride_;
    cfg.userPresets = userPresets_;
    // RADIOS 2 TO 8: read out of each radio's Receiver (engine stage 5). Empty with one radio, and then the file is the file 0.99.104 writes.
    cfg.radios = savedRadios();
    cfg.schedule = scheduleEntries();
    {
        // the S-meter calibration of every device, one text each (engine_smeter.cpp)
        cfg.smeterCal.clear();
        for (const auto& [key, table] : smeterCal_) {
            if (table.size() != 0) { cfg.smeterCal[key] = table.toText(); }
        }
    }
    cfg.pluginRadio = pluginRadio_;   // (radio 1 is the absence of an entry; the map never holds one)
    telemetryJournal(cfg);
    // FALSE while running, so a start-up that reads it back knows the previous
    // session never got as far as writing true. Set only on the clean exit
    // path, which is what makes an absent marker mean "crashed".
    cfg.telemetryCleanExit = telemetryCleanExit_;
}

// THE ENGINE'S START-UP (engine stage 3a): what gui::AppWindow's constructor
// did to the receiver before its config restore, in the order it did it. The
// watchdog pause around a device open is the host's (pause/resumeWatchdog).
// (The spectrum's range is the window's own: it follows the state's.) Called once, before
// applyConfig and before the first pump.
void Engine::initialise() {
    recordDir_ = defaultRecordDir();
    // Demo signal until real sources land (P4): two tones at distinct offsets
    // and levels over a noise floor, so both display axes are visibly
    // exercised — frequency (two peaks left and right of center) and
    // amplitude (different heights / waterfall colors).
    cascade::source::SigGen& gen = rx().pipeline_.sigGen();
    gen.setTone(0, 300000.0, -30.0f);
    gen.setTone(1, -500000.0, -45.0f);
    gen.setNoiseFloorDb(-90.0f);

    // Park the VFO on demo tone 0 so the receiver is tuned to something from
    // the first Play: WFM (the default mode) renders an unmodulated carrier
    // as near-silence, and switching to CW yields the 700 Hz sidetone.
    rx().pipeline_.setVfoOffsetHz(1000.0 * static_cast<double>(rx().vfoOffsetKhz_));
    rx().pipeline_.audio().setVolume(rx().volume_);
    // Push every P7 mirror once so the pipeline and the panels start in
    // agreement even when no config file exists (the pipeline's own defaults
    // match these, so this is belt and braces rather than a fix-up).
    rx().pipeline_.setStereoEnabled(rx().stereoEnabled_);
    rx().pipeline_.setNoiseReductionEnabled(rx().nrEnabled_);
    rx().pipeline_.setNoiseReductionStrength(rx().nrStrength_);
    {
        // AGC and blanker: mode first, then the fixed gain (see applyConfig above).
        rx().pipeline_.setAgcMode(static_cast<cascade::dsp::Agc::Mode>(rx().agcMode_));
        rx().pipeline_.setAgcFixedGain(rx().agcFixedGainDb_);
        rx().pipeline_.setNoiseBlankerThresholdDb(rx().nbThresholdDb_);
        rx().pipeline_.setNoiseBlankerEnabled(rx().nbEnabled_);
        (void)rx().pipeline_.setToneSquelch(rx().toneKind_, rx().toneHz_, rx().toneCode_, rx().tonePol_);
        rx().pipeline_.setToneRemove(rx().toneRemove_);
        (void)rx().pipeline_.setNoiseReductionMethod(rx().nrMethod_);
        (void)rx().pipeline_.setCwPitchHz(rx().cwPitchHz_);
        pushAudioEq();
        (void)rx().pipeline_.setNoiseSquelch(rx().noiseSquelchOn_, rx().noiseSquelchThresholdDb_, rx().noiseSquelchTailMs_);
        (void)rx().pipeline_.setChannelShape(rx().filterShape_);
        (void)rx().iqRecorder_.setSampleFormat(cascade::core::RecordKind::BasebandIq, rx().recordIqFormat_);
        (void)rx().audioRecorder_.setSampleFormat(cascade::core::RecordKind::Audio, rx().recordAudioFormat_);
        (void)rx().pipeline_.setStereoPlace(rx().stereoPlaceMode_, rx().stereoPlaceValue_);
        (void)rx().pipeline_.setCwPeak(rx().cwPeakOn_, rx().cwPeakWidthHz_, rx().cwPeakBoostDb_);
        (void)rx().pipeline_.setAfc(rx().afcOn_, rx().afcPullInHz_);
        (void)rx().pipeline_.setIqCorrection(rx().iqCorrect_);
        (void)rx().pipeline_.setSpectrum(static_cast<std::size_t>(rx().spectrumFft_), rx().spectrumWindow_, rx().spectrumFps_);
        pushManualNotches();
    }
    rx().pipeline_.setNotchEnabled(rx().notchEnabled_);
    rx().pipeline_.setNotchFrequencyHz(static_cast<double>(rx().notchFreqHz_));
    rx().pipeline_.setNotchQ(static_cast<double>(rx().notchQ_));
    rx().pipeline_.setAutoNotchEnabled(rx().autoNotch_);
    // Optional program data / optional user code. Both are silent no-ops when
    // their directory is absent, which is the normal case when running out of
    // a build tree — and every bounded --frames CI run takes this path.
    loadBandPlan();
    // THE CRASH-LOOP BREAKER IS OPEN BEFORE THE FIRST SCAN: the load gate refuses what the last run's marker made suspect, and the marker
    // says `load` for every module this scan maps. (A host that did not call beginPluginContainment gets a hermetic one: an in-memory marker, no records.)
    beginPluginContainment(std::string());
    installPluginLoadGate();
    rescanPlugins();
    // The first load is consumed here, not judged later: closeAudioMinute discounts a minute in which a rescan began, and the scan above
    // would otherwise discount the session's whole first minute - whose starvation, with priming already excluded at the sink, is the
    // machine's own doing (master 0.99.102, 8c0a4f41: the constructor's rescanPlugins() and the mark taken right after it).
    rx().audioRescansAtLogStart_ = pluginScans_;
    // Likewise the open that built the session's sink: not a re-open, not discounted from the first minute.
    rx().audioOpensAtLogStart_ = rx().pipeline_.audio().opens();
    // ...and the DSP minute's event mark starts here, so what set the session up (the first scan, the source installed, the open
    // above) is not named as an event of the first minute.
    rx().dspEventMark_ = minuteEventCounts();
    // THE FIRST SCAN IS DONE: the copies a session before this one could not delete (a module was mapped) are deleted now if this scan still
    // finds them superseded, and the store opens with the catalogue the last good read kept - no request is made (stub campaign B3; both run
    // before the first pass, like the scan beside them).
    processPendingPluginRemovals();
    loadCachedCatalogue();
    // The catalogue URL starts at the published default and is overwritten by
    // a config restore if the user (or an enterprise deployment) changed it.
    // Setting it here is NOT a fetch: nothing contacts the origin until CHECK
    // NOW is pressed in the plugin store window.
    pluginCatalogueUrl_ = cascade::core::AppConfig{}.pluginCatalogueUrl;
    // DELIBERATELY no SoapySDR enumeration here. Enumeration loads vendor
    // modules (SoapyUHD -> uhd.dll -> libusb) whose USB discovery faulted
    // in-process in ~2% of measured `--frames 1` runs (0xC0000005 inside
    // libusb-1.0.dll during uhd::device::find — P6a, 2026-08-15). The scan
    // now runs only on the user's explicit request (first Source-dropdown
    // open, or Refresh — scanSoapy()), so sessions that never touch Soapy —
    // including every bounded --frames CI run — never execute that code.

    // THE DEVICE OPEN IS BLOCKING WORK AND DOES NOT BELONG ON THIS THREAD.
    // core/audio_open.hpp carries the field report and the whole argument; the
    // opener is Pipeline's, packaged so it can outlive this window, and the
    // hooks are the watchdog's for the bounded wait the requesting frame
    // spends. Bound here, before anything can ask for a device.
    rx().audioOpen_.bind(rx().pipeline_.audioOpener(), [this] { pauseWaitWatchdog(); },
                    [this] { resumeWaitWatchdog(); });
    // And the microphone, for the same reason: waveInOpen has no timeout
    // either. The opener is the Transmitter's and owns the microphone.
    micOpen_.bind(transmitter_.microphoneOpener(), [this] { pauseWaitWatchdog(); },
                  [this] { resumeWaitWatchdog(); });

    devices_ = rx().pipeline_.audio().listOutputDevices();
    for (int i = 0; i < static_cast<int>(devices_.size()); ++i) {
        if (devices_[static_cast<std::size_t>(i)].isDefault) { deviceIndex_ = i; }
    }
    if (deviceIndex_ < 0 && !devices_.empty()) { deviceIndex_ = 0; }
}

// The bookmark file (FreqManager's default path), read once at start-up by a
// front end whose run is persistent (gui::AppWindow gates it on its config
// path, as it always has - its constructor says why).
void Engine::loadBookmarks() {
    bookmarkPath_ = cascade::core::FreqManager::defaultPath();
    std::string bmErr;
    if (!freqMgr_.load(bookmarkPath_, bmErr)) {
        bookmarkError_ = bmErr;
        // KEPT ASIDE BEFORE ANYTHING CAN SAVE OVER IT (0.99.65, core/damaged_file.hpp); the red line stays up. If the rename is refused the
        // file stays exactly as it is and this session's saver writes nothing.
        const cascade::core::SetAsideResult r = cascade::core::setDamagedFileAside(bookmarkPath_);
        const unsigned long long bytes = static_cast<unsigned long long>(r.bytes);
        switch (r.outcome) {
            case cascade::core::SetAsideResult::Outcome::NothingToKeep:
                break;  // a first run, an empty file, or a folder: nothing to lose, nothing said
            case cascade::core::SetAsideResult::Outcome::KeptAside:
                // WHICH FILE AND HOW BIG, and no path: a log line never names one.
                cascade::core::diagLogf(
                    "bookmarks: a damaged file (%llu bytes) was kept aside beside the live one; the next save writes a new file", bytes);
                break;
            case cascade::core::SetAsideResult::Outcome::CouldNotKeep:
                bookmarkSaver_.forbidWrites("bookmarks: not saved - the damaged file could not be kept aside");
                cascade::core::health::noteRecovered(cascade::core::health::Recovered::FileKept);
                cascade::core::diagWarnf(
                    "bookmarks: a damaged file (%llu bytes) could not be kept aside, so nothing will be saved over it in this session", bytes);
                break;
        }
    }
    // The waterfall's markers, under the same gate and beside them. A damaged file is reported in the Markers window, never on stdout, and
    // is kept aside the same way (0.99.65).
    markerPath_ = cascade::core::FreqMarkers::defaultPath();
    std::string mkErr;
    if (!freqMarkers_.load(markerPath_, mkErr)) {
        markerError_ = mkErr;
        const cascade::core::SetAsideResult r = cascade::core::setDamagedFileAside(markerPath_);
        const unsigned long long bytes = static_cast<unsigned long long>(r.bytes);
        switch (r.outcome) {
            case cascade::core::SetAsideResult::Outcome::NothingToKeep:
                break;
            case cascade::core::SetAsideResult::Outcome::KeptAside:
                cascade::core::diagLogf(
                    "markers: a damaged file (%llu bytes) was kept aside beside the live one; the next save writes a new file", bytes);
                break;
            case cascade::core::SetAsideResult::Outcome::CouldNotKeep:
                markerSaver_.forbidWrites("markers: not saved - the damaged file could not be kept aside");
                cascade::core::health::noteRecovered(cascade::core::health::Recovered::FileKept);
                cascade::core::diagWarnf(
                    "markers: a damaged file (%llu bytes) could not be kept aside, so nothing will be saved over it in this session", bytes);
                break;
        }
    }
    markerSavedVersion_ = freqMarkers_.version();
}

// THE ENGINE'S TRANSFERS, CANCELLED (engine stage 3a): the first step of a
// teardown, taken before the front end's own transfers are cancelled
// (gui::AppWindow::~AppWindow), exactly where its destructor always took it.
void Engine::stopTransfers() {
    // A catalogue fetch or a plugin download may still be in flight. The
    // std::async futures below block in their own destructors until the
    // worker returns, so without this an app closed mid-download would sit
    // there, apparently hung, for as long as the transfer took. cancel() is
    // thread-safe by contract and makes the worker fail out with "cancelled",
    // deleting its temp file on the way — so teardown stays bounded and no
    // partial DLL is left behind. Harmless when nothing is running.
    pluginRepo_.cancel();
}

// THE ENGINE'S TEARDOWN (engine stage 3a): every worker reaped and the
// plugin system brought down in its stated order, then the recorders - the
// rest of what gui::AppWindow's destructor always did, in its order. Once:
// ~Engine runs stopTransfers and this itself for a front end that did not.
void Engine::teardown() {
    tornDown_ = true;
    netRadioCancel_->store(true);   // lane F2: a network radio search in flight ends at its next 50 ms slice instead of holding the stop for its whole bound
    // The servers first (stage 5b; shutdownQuiesce did it already on the product's path, and this is the same call on the paths that do not
    // go through it): no handler of either may be running while the engine comes apart.
    servers_.shutdown();
    // The control thread (stage 3b): nothing below may run beside it.
    stopControlThread();
    // Same problem, no cancel to reach for: a device open may still be inside
    // SoapySDR::Device::make(). See reapPendingDeviceOpen for the semantics.
    forEachReceiver([this] { reapPendingDeviceOpen(); });
    // A transmit open still inside its connect: handed to a detached reaper without a wait (the worker holds nothing of the engine).
    abandonTransmitOpen();
    // The sound card's list and open, on the same terms.
    reapSoundCardWorkers();

    // And the same problem again on the AUDIO device, which is the one that
    // produced it: an open still inside waveOutOpen would hold ~AudioOpen's
    // future - and therefore this destructor - for the rest of the driver
    // call. reap() spends a short grace and then abandons the worker; it is
    // safe to abandon because the opener holds the sink alive by shared_ptr
    // (see Pipeline::audioOpener).
    forEachReceiver([this] { rx().audioOpen_.reap(); });
    // The microphone's gate, same argument: waveInOpen has no timeout either,
    // and Transmitter::microphoneOpener owns the microphone it opens.
    micOpen_.reap();

    // The GPS reader's thread, if a read is still running when the window is
    // destroyed without run()'s teardown (a failed backend init, a test that
    // never entered the frame loop). Its own destructor would join too; this
    // makes the order explicit and bounded: one port read (200 ms) while it
    // is reading, GpsReader::kOpenAbandonWait (1 s) while it is still inside
    // the port driver's open - after which the worker is abandoned to finish
    // on its own, not joined, so a Bluetooth port whose puck is off cannot
    // hold this destructor for the length of an RFCOMM connect attempt.
    gpsReader_.stop();

    // And the same again for the lazy device SCAN, which blocks in
    // SoapySDR::Device::enumerate() and is the likelier of the two to be in
    // flight at quit — it starts the moment the source combo is opened.
    reapPendingSoapyScan();

    // THE PLUGIN SYSTEM COMES DOWN IN ONE STATED ORDER, HERE, and not as a
    // by-product of reverse member-declaration order.
    //
    // detachAndUnloadPlugins() exists because that order is the feature:
    // detach the runner from the pipeline, destroy the decoder instances,
    // then take the GUI half and the host services away, then unmap the
    // modules. Every OTHER path that unloads plugins (a rescan, removing an
    // installed plugin) calls it. This one did not - it let the members fall
    // apart on their own, and their declaration order had pluginUi_ destroyed
    // BEFORE pluginRunner_, which is the exact reverse. A decoder's destroy()
    // that asks the host anything therefore reached a destroyed PluginUi and
    // a freed host-API table: Survey Engine 0.1.0 does exactly that (it
    // timestamps the dwell it is finishing) and it crashed on 0.96.3 with an
    // access violation on Windows and an abort inside libc++ on Android.
    //
    // Idempotent: whatever it clears, the member destructors below find empty.
    // The patch's radios first, as in run()'s teardown - idempotent too.
    patchStopAll(false);
    detachAndUnloadPlugins();
    pluginHost_.releaseStaged();   // a run cut short by the end of the program leaves nothing mapped

    // The seam's thread, if the test asked for one (see holdAudioLockMs_): joined before anything it touches goes away.
    if (holdAudioLockThread_.joinable()) { holdAudioLockThread_.join(); }

    // Safety net (run()'s teardown already does this on the normal path):
    // the recorder members are destroyed before pipeline_ (reverse
    // declaration order), so any tap still installed must be uninstalled
    // first — stop*Recording clears the pipeline pointer, then finalizes.
    forEachReceiver([this] {
        stopIqRecording();
        stopAudioRecording();
        stopMpxRecording();
        stopIfRecording();
    });
    // (Every added radio's pipeline is stopped by shutdownStop's loop, or - for an engine torn down without it - by its Receiver's destructor, which joins
    // the pipeline's threads.)
}

// --- THE PER-FRAME PUMP (engine stage 3a) ------------------------------------
//
// The engine's steps of the frame loop, in the order drawUi has always run
// them. gui::AppWindow::drawUi calls each at the point it always ran (its
// comments there say why each is where it is), with its own steps between
// them; pump() runs them all, in the same order, for a front end with no
// frame of its own (tests/test_engine_headless). GUI thread in stage 3a; the
// control thread's loop in 3b (docs/engine-stage3.md).

void Engine::pumpFrameBegin() {
    // A NEW PASS: each radio's settings may be waited for again, for one budget in all (core/radio_op_lane.hpp). Before any command of the pass is applied.
    for (const auto& r : receivers_) {
        if (r) { r->radioOps_.beginPass(); }
    }
    (void)rx().receiverSnapshot_->retryInstall();
    drainLocalCommands();
    // The engine API's queue, after the local one (engine/fox_engine_api.hpp).
    api_->beginPass();
    // ...and what the front end posted to be done by the pass (postToPass): a bounded run's seams, the measurement harness.
    runPassWork();
}

void Engine::pumpInputs() {
    endTakesOnFault();
    pumpDecoderOutput();
}

// THE REMOTE CONTROLS' PHASE, in the place applyWebControls had in the frame (pump move step P1, F3): after the local queue and the
// API's (pumpFrameBegin) and the inputs (pumpInputs), before the plugins' requests and the scanner (pumpPlugins), so the order the
// operator could observe is the one the window's frame had - a local press landed in the same pass is applied first and a remote one
// meets its key (rule 6).
//
// STAGE 5d: THE PULL IS GONE, THE PHASE IS NOT. The web server and every CAT connection hold sessions on the table (net/web_session.hpp,
// net/cat_server.hpp), and what they submit goes to the INTERNAL TIER, drained here by ApiHost::applyTail - the web session's commands
// first, then CAT's, each session's in the order it submitted them - through the table's one `apply`, so the key rules (ApiHostImpl::rules_,
// single-threaded by contract) and the whole of applyCommand are still touched by the pumping thread alone. Why a tier of its own and not
// the queue beginPass drains: that queue is in ARRIVAL order, and a browser that arrived first in wall time would then win the key against
// a local press that landed in the same pass; the tier is drained here, so "after the operator at the machine, whenever it arrived" is
// structural (tests/test_remote_control_pull.cpp A4 holds it: the browser FIRST in wall time, the local press still wins). The server that
// stops, the page that is closed, the consent withdrawn - each is a session closed or a heartbeat that stopped, judged by the key rules
// (docs/engine-stage4.md 6.12), so there is no "is the server running" question left for this phase to ask.
void Engine::pumpRemoteControls() { api_->applyTail(); }

void Engine::pumpPlugins() {
    // An unload the interface could not take (it was not framing) is retried once it has framed (pump move step P3).
    retryPluginUnload();
    applyPluginApi();
    // WHICH PLUGINS RUN THIS PASS (0.99.73): wake what has just been wanted, put to sleep what has not been for 30 seconds. After the
    // commands (a window's report, a START, a preset) have landed, before the publish, so what the publish says is the plugins that exist.
    updatePluginLifecycle();
    // THE SCANNER'S FRAME IS ON THE RADIO IT IS BOUND TO (stage 4).
    {
        RadioWork scannerWork(*this, receivers_[scannerSlot_] ? scannerSlot_ : 0u);
        scannerFrame();
    }
    WireA::of(*this).pass();   // wire-a: history, ticks and saves of the wiring lane (engine/wire_a.cpp)
    // THE AIRBAND MONITOR'S STEP, for the scanner's reason and in its place: a retune made this pass is already applied when it looks (stub
    // campaign B6). Inert while nothing listens.
    // THE MONITOR'S STEP IS ON THE RADIO IT IS ON (0.99.121); one whose radio has gone stops, and says so (RADIO_REMOVE stops it first: this is the net).
    if ((airbandListening_ || airbandStartPending_) && !receivers_[airbandSlot_]) {
        airbandStop(cascade::core::formatText(tr("Stopped: radio %u was closed."), static_cast<unsigned>(airbandSlot_ + 1u)));
        airbandSlot_ = 0;
    }
    {
        RadioWork airbandWork(*this, receivers_[airbandSlot_] ? airbandSlot_ : 0u);
        airbandFrame();
    }
    // AUTOMATIC SQUELCH (stub campaign B12): after the monitor's step, so the channel levels its rule reads are this pass's. Inert while the switch is off.
    squelchAutoFrame();
    // ...and each added radio's own (the switch and the tracker are each radio's; the airband monitor's rule belongs to the radio it is on - squelchAutoFrame asks
    // airbandHere() - and while it is on the first radio an added radio's automatic squelch waits, as it always did).
    if (!(airbandListening_ && airbandSlot_ == 0u)) {
        for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
            if (!receivers_[slot]) { continue; }
            RadioWork w(*this, slot);
            squelchAutoFrame();
        }
    }
}

double Engine::pumpPublish() {
    flushBookmarkSave(false);
    flushMarkerSave(false);
    // THE TRANSMITTER FOLLOWS THE RECEIVER'S DIAL (SPLIT off), once a pass,
    // after the pass's commands - the engine's own work since stage 4 (the
    // window called it after drawing its page; that is an interface reaching
    // into the engine). A no-op with no radio open, and a write only when
    // the frequency moved.
    followTransmitFrequency();
    pollAssistantTxNote();   // (who set that frequency: fact.tx.assistant.hz)
    // THE STATE FIRST, THEN THE STATUS LINES (the pump move's step P4; the survey's 1.6 C). The window takes the two as separate reads
    // - the lines, then the state - and the lines have no sequence of their own. With the pass on a thread of its own a frame can fall
    // between the two publishes of one pass: published the other way round it would read the lines of pass N with the state of pass
    // N-1 (a red source-error line beside a RUN flag that has not moved yet); published this way, and read in that order, the lines
    // can only be OLDER than the state, which is the lag every status line already had. test_look_order holds it with a hook in the gap.
    const double centre = publishReceiverState();
    // EVERY OTHER RADIO'S STATE, after the first radio's (the lists fingerprint they carry is the one it took) and before the status lines (stage 4).
    publishExtraReceivers();
    if (testHooks_.betweenPublishes != nullptr) { testHooks_.betweenPublishes(); }
    // The status lines as this frame's commands left them, before any panel
    // draws (OPEN 3).
    publishStatusText();
    // The API's results, only now that the state they describe is published.
    api_->endPass();
    lastPublishNs_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                         std::memory_order_release);
    return centre;
}

Engine::PassStats Engine::passStats() const {
    PassStats s{passStats_.passes.load(), passStats_.sumUs.load(), passStats_.maxUs.load(), passStats_.overPeriod.load(), passStats_.wakes.load()};
    std::uint64_t h[PassHist::kBuckets];
    passDurHist_.copyTo(h);
    s.durationP50Us = PassHist::percentile(h, 50.0);
    s.durationP99Us = PassHist::percentile(h, 99.0);
    s.lagCount = passStats_.lagCount.load();
    s.lagSumUs = passStats_.lagSumUs.load();
    s.lagMaxUs = passStats_.lagMaxUs.load();
    s.kicks = passStats_.kicks.load();
    s.kicksDropped = passStats_.kicksDropped.load();
    s.kickedPasses = passStats_.kickedPasses.load();
    s.timedPasses = passStats_.timedPasses.load();
    passLagHist_.copyTo(h);
    s.lagP50Us = PassHist::percentile(h, 50.0);
    s.lagP99Us = PassHist::percentile(h, 99.0);
    return s;
}

void Engine::markPassStats() {
    std::lock_guard<std::mutex> lk(passMarkMutex_);
    passMark_.have = true;
    passMark_.atNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    passMark_.passes = passStats_.passes.load();
    passMark_.sumUs = passStats_.sumUs.load();
    passMark_.overPeriod = passStats_.overPeriod.load();
    passMark_.wakes = passStats_.wakes.load();
    passMark_.lagCount = passStats_.lagCount.load();
    passMark_.lagSumUs = passStats_.lagSumUs.load();
    passMark_.kicks = passStats_.kicks.load();
    passMark_.kicksDropped = passStats_.kicksDropped.load();
    passMark_.kickedPasses = passStats_.kickedPasses.load();
    passMark_.timedPasses = passStats_.timedPasses.load();
    passDurHist_.copyTo(passMark_.dur);
    passLagHist_.copyTo(passMark_.lag);
}

// The pass figures since the mark (or the thread's start), as the one JSON object the measurement result carries. The percentiles and the
// "at most" longest are of the WINDOW (the histograms differ bucket by bucket); maxUsSinceStart is the cumulative longest, for a reader who
// wants the stall that happened before the mark too.
std::string Engine::passStatsJson() const {
    PassMark m;
    {
        std::lock_guard<std::mutex> lk(passMarkMutex_);
        m = passMark_;
    }
    const std::int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    std::uint64_t dur[PassHist::kBuckets], lag[PassHist::kBuckets];
    passDurHist_.copyTo(dur);
    passLagHist_.copyTo(lag);
    std::uint64_t durTop = 0, lagTop = 0;
    for (int i = 0; i < PassHist::kBuckets; ++i) {
        dur[i] -= m.dur[i];
        lag[i] -= m.lag[i];
        if (dur[i] > 0) { durTop = PassHist::upperEdge(i); }
        if (lag[i] > 0) { lagTop = PassHist::upperEdge(i); }
    }
    const std::uint64_t passes = passStats_.passes.load() - m.passes;
    const std::uint64_t sumUs = passStats_.sumUs.load() - m.sumUs;
    const std::uint64_t lagN = passStats_.lagCount.load() - m.lagCount;
    const std::uint64_t lagSum = passStats_.lagSumUs.load() - m.lagSumUs;
    const double seconds = m.have ? static_cast<double>(nowNs - m.atNs) / 1e9 : 0.0;
    char buf[1300];
    std::snprintf(buf, sizeof(buf),
                  "{\"marked\": %s, \"seconds\": %.3f, \"passes\": %llu, \"passesPerSecond\": %.2f, \"meanUs\": %.1f, \"p50UsAtMost\": %llu, "
                  "\"p99UsAtMost\": %llu, \"maxUsAtMost\": %llu, \"maxUsSinceStart\": %llu, \"overPeriod\": %llu, \"wakes\": %llu, "
                  "\"kicks\": %llu, \"kicksDropped\": %llu, \"kickedPasses\": %llu, \"timedPasses\": %llu, "
                  "\"submitToPublish\": {\"served\": %llu, \"meanUs\": %.1f, \"p50UsAtMost\": %llu, \"p99UsAtMost\": %llu, \"maxUsAtMost\": %llu}}",
                  m.have ? "true" : "false", seconds, static_cast<unsigned long long>(passes),
                  seconds > 0.0 ? static_cast<double>(passes) / seconds : 0.0,
                  passes > 0 ? static_cast<double>(sumUs) / static_cast<double>(passes) : 0.0,
                  static_cast<unsigned long long>(PassHist::percentile(dur, 50.0)), static_cast<unsigned long long>(PassHist::percentile(dur, 99.0)),
                  static_cast<unsigned long long>(durTop), static_cast<unsigned long long>(passStats_.maxUs.load()),
                  static_cast<unsigned long long>(passStats_.overPeriod.load() - m.overPeriod),
                  static_cast<unsigned long long>(passStats_.wakes.load() - m.wakes),
                  static_cast<unsigned long long>(passStats_.kicks.load() - m.kicks), static_cast<unsigned long long>(passStats_.kicksDropped.load() - m.kicksDropped),
                  static_cast<unsigned long long>(passStats_.kickedPasses.load() - m.kickedPasses),
                  static_cast<unsigned long long>(passStats_.timedPasses.load() - m.timedPasses), static_cast<unsigned long long>(lagN),
                  lagN > 0 ? static_cast<double>(lagSum) / static_cast<double>(lagN) : 0.0,
                  static_cast<unsigned long long>(PassHist::percentile(lag, 50.0)), static_cast<unsigned long long>(PassHist::percentile(lag, 99.0)),
                  static_cast<unsigned long long>(lagTop));
    return std::string(buf);
}


void Engine::pumpAudioMute() { updateAudioMute(); }

// --- THE TEARDOWN (engine/stage3b-pre, docs/engine-stage3.md OPEN 9) ---------
// Moved from AppWindow::run(), line for line and in the same order, with the
// reasons that went with each line.

void Engine::shutdownQuiesce() {
    stopHotplugWatch();   // (R10: the window thread first - nothing it calls back into is torn down yet)
    // STAGE 5b: THE SERVERS STOP FIRST, before the control thread, as ~AppWindow stopped the ones it owned before anything else: a request in
    // flight must not reach a stopped pass, the servers' handlers read the snapshot and the API host, and nothing may be accepting a browser's
    // key while the keys are being let go below. WebServer::stop() can block for as long as the read timeout (10 s) when a client holds a
    // request open: here it blocks THE CALLER (the window's run, as ~AppWindow did before), never the pass - the control thread runs on until
    // the next step. A hard stop each - no thread of either server runs after it returns - and idempotent.
    servers_.shutdown();
    sessionShutdown();   // sessions (RB1)
    wireCShutdown();   // wire-c: the listeners and sessions of wiring lane C (CAT emulation, the logger follower)

    // STAGE 3b: the control thread is stopped next - it lets go of every key
    // at once, from this thread, and then joins (stopControlThread); every
    // step below runs on the engine's state with nothing beside it. A no-op
    // with no control thread (the window, today).
    stopControlThread();
    if (controlAbandoned_.load()) { return; }   // the control thread was let go (stopControlThread): nothing below may run beside it; EngineService::stop ends the quit

    // THE RADIO REPORTS' LAST WORD (radio reports, C2), now that nothing runs beside this thread: every open radio closes for `quit`, a session that never
    // opened a radio says so, and the queue gets one bounded send (abortable; quit is not held up by it).
    radioReportsQuit();

    // THE LAST HEARD SECONDS of the Airband monitor go into the frequency list now, with the pass stopped, for the forced save that follows
    // (shutdownStop) to carry them (stub campaign B6).
    airbandShutdown();

    // THE TRANSMITTER BEFORE ANYTHING ELSE, AND IT IS NOT A STYLE CHOICE.
    // Everything else in this teardown can take its time; a radio that is
    // still keyed cannot. This is also the moment the dead-man's handle in
    // core/transmitter.hpp stops being hypothetical - from here on nothing
    // calls tick() again, so a transmitter that somehow survived this call
    // would be released by its own thread within kKeyAliveWait rather than
    // transmitting for the rest of the process's life.
    //
    // ITS COST IS CHARGED IN tests/test_shutdown_budget.cpp, as the only
    // column that ADDS to the source teardown rather than replacing it: a
    // Pluto transmitting while a SoapySDR receiver runs is two devices across
    // one teardown, which is the case the composition note there says makes
    // the sum the right arithmetic.
    transmitter_.stop();

    // THE GPS READER FIRST: its stop is bounded - one port read (200 ms)
    // while the worker is reading, GpsReader::kOpenAbandonWait (1 s, counted
    // in the shutdown budget) while it is still inside the port driver's
    // open, after which the worker is abandoned rather than joined - and it
    // has to precede the GL teardown, which is why it is not left to the
    // member destructor. Then one more poll, because a fix that arrived
    // during the last frame - or that a stop() just now let through, since a
    // fix that landed before the stop is kept - has not yet been applied, and
    // the save below is the one that persists it. This is what makes the
    // app-level test deterministic at a small frame count: the position is
    // on disk if the reader had it, whichever frame it arrived on.
    gpsReader_.stop();
    pollGpsReader();

    // Closing the window mid-take finalizes both recordings cleanly (same
    // contract as the toolbar Stop): taps out, then headers patched — before
    // the pipeline teardown below ends the sample flow they were taping.
    forEachReceiver([this] {
        stopIqRecording();
        stopAudioRecording();
        stopMpxRecording();
        stopIfRecording();
    });

    // THE BOUNDED RUN'S PLUGIN STATUS REPORT (CASCADE_PLUGIN_STATUS; shell retirement R4), where the window used to call reportPluginStatus - right
    // after this first phase, so it reports the state the run finished in. The plugin UI's half rode in on the front end's last hand-over
    // (FrontEndFacts::pluginStatus, set only at the end of a bounded run that asked); printed once, and taken so that a second phase prints no
    // second report. A headless engine, and every product run, hands over none.
    std::shared_ptr<const PluginStatusFacts> status;
    {
        std::lock_guard<std::mutex> lk(frontEndFactsMutex_);
        status = std::move(frontEndFacts_.pluginStatus);
    }
    if (status != nullptr) { reportPluginStatus(status->images, status->ui); }
}

void Engine::shutdownStop() {
    flushBookmarkSave(true);
    flushMarkerSave(true);
    // Closing the window while receiving must not leave DSP threads pacing a
    // dead display; stop before teardown so the join happens while the object
    // graph is still fully alive. Not stopReceiver(): the takes were already
    // ended further up this teardown ("Closing the window mid-take"), and
    // this is the one pipeline_.stop() tests/test_stop_ends_recordings allows
    // outside it.
    forEachReceiver([this] { rx().pipeline_.stop(); });
    // A DRIVER CALL STILL INSIDE A RADIO (CF3): the radio is not destroyed under it. It goes to the lane, which releases it when the call returns, if it ever does.
    forEachReceiver([this] {
        if (!rx().radioOps_.busy()) { return; }
        rx().device_ = nullptr;
        rx().soapyView_ = nullptr;
        installSource(nullptr);
        applyConverterForSource();
    });
}

void Engine::shutdownDrain(std::chrono::steady_clock::time_point drainDeadline) {
    // THE TWO LISTS' LAST SAVES (0.99.64) AND THE TWO TAKES' FILES (0.99.65) ARE DRAINED AGAINST THE SAME DEADLINE, the window's: taken before the
    // settings' last save was waited for, so what that wait leaves of it is what these get; they have been finishing since the stop, and the
    // shutdown budget is charged kSaveBound once. A default-constructed deadline waits for nothing and collects what has finished.
    drainListSaves(drainDeadline);
    drainRecordFinishes(drainDeadline);
    // THE ISSUE REPORTS THE TEARDOWN ITSELF RAISED (CatStop, CloseLeak, ReaderLeak) are written by detached writer threads: wait for those in flight, at most
    // issue::kShutdownFlushWait (250 ms, charged in HangWatchdog::kShutdownBoundedWaitsMs), so they are on disk when the process ends (review of fix/freezes, finding 3b).
    // THE WORDS THE TEARDOWN RAISED (ReaderLeak, CloseLeak: a lock-free bit, drained into a written report only by the pass, which has stopped) are drained NOW, so the flush below has
    // a writer to wait for (review of fix/freezes, must-fix 1). CatStop files directly and was never lost.
    cascade::core::health::drainRecovered();
    (void)cascade::core::issue::flushWritesAtShutdown();
}

void Engine::shutdownRelease() {
    // THE PATCH'S RADIOS STOP FIRST (0.99.17): each has a reader thread that
    // may be inside a plugin decoder, and each speaker's file is finalised
    // when its radio's sets go. The receiver's radio is not reopened on the
    // way out - the config already remembers it (patchMainKeep_).
    patchStopAll(false);
    detachAndUnloadPlugins();
    pluginHost_.releaseStaged();   // a run cut short by the end of the program leaves nothing mapped
}

void Engine::shutdown() {
    shutdownQuiesce();
    shutdownStop();
    shutdownRelease();
    shutdownDrain();
}

void Engine::pumpSourceHousekeeping() {
    // THE DEFERRAL'S ONE LOG LINE IS PER RADIO: it is written once while a scan is refused for the radio open, and
    // the next radio gets its own, so the latch is let go the moment the gate opens. The window used to send
    // FOXAPP_OP_CLEAR_STATUS (SOAPY_SCAN_DEFERRED_LOGGED) every frame the Source section was drawn with the gate
    // open (API 0.3 8.10); a pass knows the gate without anyone drawing anything.
    if (soapyScanDeferredLogged_ && !soapyScanGated()) { soapyScanDeferredLogged_ = false; }
    // THE SOUND CARD ROW IS SELECTED, SO THE CARDS ARE LISTED: once, on the worker, never while a list is being
    // taken or a card is opening, and not at all once they are listed - the test FOXAPP_OP_SOUND_CARDS_WANTED
    // applies. The window sent that every frame until the list arrived. (Unlike then it happens whether or not
    // the section is on screen: the selection is the engine's, and so is the wish.)
    if (sourceSel_ == kSoundCardRow && !soundCardListed_ && !soundCardScanPending_ && !soundCardOpenPending_) {
        scanSoundCards();
    }
}

void Engine::pumpWorkers() {
    // EACH IS TIMED BY NAME (engine/slow_pass_step.hpp, lane E6): "the workers step took 5 s" would not say which of these it was.
    PassStepTimer timed("workers, ", "");
    timed.next("source housekeeping");
    pumpSourceHousekeeping();
    // A recording's file that finished opening on its worker is armed here, and one that finished closing releases the Record pressed behind
    // it (pollRecordStarts).
    timed.next("record starts");
    pollRecordStarts(clockS());
    // ...and the disk's workers: an I/Q file's open, a frequency list's export, the patch Radio's recordings list (stub campaign B19).
    timed.next("disk jobs");
    pollDiskJobs();
    timed.next("source open or scan");
    pollSourceAsync();
    // ...and the transmit radio's open, which runs its network connect on a worker (freeze diagnosis P2).
    timed.next("transmit open");
    pollTransmitOpen();
    // ...and a sound card's list or open, the same way (app_window_soundcard.cpp).
    timed.next("sound card");
    pollSoundCard();
    // ...and, once per frame, the one automatic reopen a radio whose driver
    // faulted gets (0.90.1). After the poll above, so a reopen that just
    // resolved is seen before this asks whether another is due.
    timed.next("driver recovery");
    pollSoapyRecovery();
    // ...and the saved radio that was only busy at start-up (0.99.92): tried again at 2, 4, 8 and 16 s after each failure. One bool read on
    // every pass with nothing armed.
    timed.next("saved radio retry");
    pollSavedRadioRetry();
    timed.next("hot-plug");
    pumpHotplug();   // R10: a settled burst of device arrivals / removals
    timed.next("radio hand-off");
    pumpHandoff();   // field fix A2: another window asked for a radio, or the question about one came back
    timed.next("ppm");
    pumpPpmAuto();   // R18
    // Release a wheel-burst retune the coalescer held back (~50 ms pacing).
    timed.next("pending retune");
    pollPendingRetune();
    pollRadioOps();   // CF3: a radio's answer to a setting, collected before the retune offer reads where the radio is
    pollRetuneOffer();   // (after it: "where the retune left the radio" is read once a held tune has landed)
    timed.next("stereo system");
    pollStereoSystem();
    // Same contract for the catalogue fetch / plugin download.
    timed.next("plugin transfers");
    pollPluginAsync();
    // ...and the web password's hash (stage 5a): a worker, never the pass.
    timed.next("web servers");
    servers_.poll();
    // AFTER the poll, never before: the poll is what clears installPending_
    // when a transfer lands, and a pump that ran first would see the slot busy
    // and waste a frame on every module in the queue.
    timed.next("plugin add-all");
    pumpAddAll();
    pumpStreetMaps();
}

void Engine::pollSdrPlayTrouble() {
    const cascade::source::SdrPlayServiceTrouble trouble =
        cascade::source::sdrPlayServiceTrouble(cascade::source::processSdrPlayApi());
    if (trouble == sdrPlayTroubleSeen_) { return; }
    sdrPlayTroubleSeen_ = trouble;
    // THE TWO TROUBLES THAT ARE A RECOVERY, counted on the change to them: a scan whose worker was let go because the service never
    // answered, and a session the process gave up for good. (An Open that was refused is a radio failure and is counted as one where the
    // radio is opened.)
    if (trouble == cascade::source::SdrPlayServiceTrouble::EnumerationHung) {
        cascade::core::health::noteRecovered(cascade::core::health::Recovered::SdrEnum);
    } else if (trouble == cascade::source::SdrPlayServiceTrouble::SessionLost) {
        cascade::core::health::noteRecovered(cascade::core::health::Recovered::SdrLost);
    }
}

void Engine::pumpAudio() {
    // The diagnostics context a crash or a hang report prints, and the diagnostics bundle carries (window port group 14).
    pumpDiagContext();
    pollAudioOpen();
    // THE DSP MINUTE BEFORE THE AUDIO MINUTE (2026-11-23): both close in the same pass, and a cause they share (a thread that did
    // not get the processor) is then described once, by the lines that name it, BEFORE the audiolead report is filed - which
    // keeps the log's tail as it is at that moment. The samples the pipeline's own ring could not hold, once a minute (0.99.86),
    // are not gated on the sink.
    pollDspMinute();
    pollAudioHealth();
    // The usage record's counts that need a look once a pass (the output's first play, a radio's first samples, the recoveries
    // nothing else may count), and the evidence of how the previous session ended.
    healthPoll();
    pollSdrPlayTrouble();
    exitCausePoll();
    pollMicOpen();
    // "Still running" beat, five-minute cadence. A no-op when reporting is
    // off, and never blocks - see HeartbeatSender::poll.
    // TWO COPIES (brief 83): the copy that holds the settings lock looks at the file before it sends anything, and follows a switch another copy turned OFF (or ON) at once.
    consentPoll();
    telemetryHeartbeat_.poll(clockS());
    // THE RADIO REPORTS' per-pass look (radio_close, "opened and no samples", the machine, the first session, the beat's radios, the queue's send).
    radioReportsPass();
    // THE CONFIG'S RECEIVER HALF, handed to the window once a frame (OPEN 2):
    // last, so it carries everything this frame's phases changed.
    publishConfig();
    // ...and the status lines, with the workers' answers of this frame
    // (OPEN 3) - drawn on the next.
    publishStatusText();
}

// The address the Transmit page opens on when nobody has typed one: the
// receiver's own Pluto, else the Pluto's factory address.
std::string Engine::transmitArgsSeed() const {
    if (rx().sourceKind_ == "pluto" && !rx().deviceArgs_.empty()) { return rx().deviceArgs_; }
    // A Pluto that is another radio's is the same board doing both (multi-radio engine stage 7): the first radio that has one open.
    for (std::size_t s = 0; s < kMaxReceivers; ++s) {
        const std::unique_ptr<Receiver>& other = receivers_[s];
        if (other && !other->removing_ && other->device_ != nullptr && other->sourceKind_ == "pluto" && !other->deviceArgs_.empty()) { return other->deviceArgs_; }
    }
    return std::string("uri=ip:192.168.2.1");
}

void Engine::publishStatusText() {
    StatusText t;
    t.sourceError = rx().sourceError_;
    t.gpsRefusal = gpsRefusal_;
    t.catalogError = catalogError_;
    t.bandPlanError = bandPlanError_;
    t.tuneMismatchNote = rx().tuneMismatchNote_;
    t.transmitError = transmitError_;
    t.soundCardMissing = soundCardMissing_;
    t.sdrPlayApiDetail = sdrPlayApiDetail_;
    t.sdrPlayAdvice = sdrPlayAdvice_;
    t.recordNotice = rx().recordNotice_;
    t.recordError = rx().recordError_;
    t.presetNote = presetNote_;
    t.pluginEnforceError = pluginEnforceError_;
    t.restoreKeepLabel = rx().restoreKeepLabel_;
    t.audioHealth = rx().audioHealthNote_;
    t.bookmarkNote = bookmarkImportNote_;
    t.bookmarkError = bookmarkError_;
    t.installReport = installReport_;
    t.installError = installError_;
    t.catalogStatus = catalogStatus_;
    t.addAllSummary = addAllSummary_;
    t.addAllFailed = addAllFailed_;
    // 8.10: the fault sentence whole (the pipeline's only while it is faulted - a healthy pass takes no lock).
    t.deviceFault = !testFault_.empty() ? testFault_ : rx().faultSentence();
    std::lock_guard<std::mutex> lk(statusTextMutex_);
    statusText_ = std::move(t);
}

void Engine::setFrontEndFacts(FrontEndFacts f) {
    std::lock_guard<std::mutex> lk(frontEndFactsMutex_);
    frontEndFacts_ = std::move(f);
}

FrontEndFacts Engine::frontEndFacts() const {
    std::lock_guard<std::mutex> lk(frontEndFactsMutex_);
    return frontEndFacts_;
}

std::shared_ptr<const TrackFeed> Engine::trackFeed() const {
    std::lock_guard<std::mutex> lk(frontEndFactsMutex_);
    return frontEndFacts_.trackFeed;
}

// One track's enrichment from the handed-over answers (sorted by id, then kind): the same fields the window's enrichWebTrack hook
// set, and nothing for a track the plugin has not answered (infoState stays 0 = "no answer yet").
void Engine::applyTrackFeedInfo(const TrackFeed& x, cascade::net::RadioStatus::Track& w) {
    const auto it = std::lower_bound(x.tracks.begin(), x.tracks.end(), std::make_pair(w.id, w.kind),
                                     [](const TrackFeedInfo& a, const std::pair<std::string, unsigned>& key) {
                                         return a.id != key.first ? a.id < key.first : a.kind < key.second;
                                     });
    if (it == x.tracks.end() || it->id != w.id || it->kind != w.kind) { return; }
    w.infoState = it->infoState;
    if (it->infoState == 1u) {
        w.registration = it->registration;
        w.acType = it->acType;
        w.acOperator = it->acOperator;
        w.acCountry = it->acCountry;
    }
}

Engine::StatusText Engine::statusText() const {
    std::lock_guard<std::mutex> lk(statusTextMutex_);
    return statusText_;
}

// THE SNAPSHOT IS THE WHOLE FILE, FIELD BY FIELD FROM THE HALF THAT OWNS IT (shell retirement R5; core/config_halves.hpp). It used to start
// from the config as loaded, so a field no half wrote was kept silently; it now starts from defaults, takes the engine's fields as loaded
// (fillConfig then writes the live ones over them), and puts the interface's half over that - the half as loaded until an interface sends its
// own. A field the table does not name would be LOST here, which is why tests/test_config_halves.cpp fails when AppConfig grows one.
void Engine::publishConfig() {
    const std::uint64_t edges = switchEdges_.load();   // BEFORE the fill: the snapshot then includes every edge up to this number
    cascade::core::AppConfig c;
    cascade::core::copyEngineHalf(loadedCfg_, c);
    fillConfig(c);
    {
        std::lock_guard<std::mutex> lk(interfaceHalfMutex_);
        cascade::core::copyInterfaceHalf(interfaceCfg_, c, /*includeShared=*/interfaceSpoke_);
    }
    std::lock_guard<std::mutex> lk(configSnapMutex_);
    configSnap_ = std::move(c);
    configSnapEdges_ = edges;
}

std::string Engine::interfaceConfigDocument() const {
    cascade::core::AppConfig half;
    {
        std::lock_guard<std::mutex> lk(interfaceHalfMutex_);
        half = interfaceCfg_;
    }
    // What an interface STARTS from is the start-up state of its half (every open flag cleared, the application starts on the bench), whichever
    // half is held - a document read after the interface has sent its live one must not reopen the pages it had open.
    return cascade::core::serializeInterfaceHalf(cascade::core::startupState(std::move(half)));
}

bool Engine::applyInterfaceConfig(const std::string& document, std::string& error) {
    cascade::core::AppConfig parsed;
    if (!cascade::core::parseInterfaceHalf(document, parsed, error)) { return false; }
    bool diagnosticsMoved = false;
    bool updateMoved = false;
    {
        std::lock_guard<std::mutex> lk(interfaceHalfMutex_);
        if (consentGuarded_) {
            // TWO COPIES (brief 83): the window's half carries both consent switches along with every other change it sends. A half whose switch is the same as the window's PREVIOUS half is
            // the window carrying its state, not a click, and the engine's own value stands (the holder may have adopted a switch another copy turned OFF a moment ago, which this window has
            // not yet heard of: it must not put it back). A switch that CHANGED between the window's halves is a click.
            const bool diagClick = parsed.diagnosticsEnabled != windowDiagLast_;
            const bool updateClick = parsed.updateCheckEnabled != windowUpdateLast_;
            windowDiagLast_ = parsed.diagnosticsEnabled;
            windowUpdateLast_ = parsed.updateCheckEnabled;
            if (!diagClick) { parsed.diagnosticsEnabled = interfaceCfg_.diagnosticsEnabled; }
            if (!updateClick) { parsed.updateCheckEnabled = interfaceCfg_.updateCheckEnabled; }
        }
        diagnosticsMoved = interfaceCfg_.diagnosticsEnabled != parsed.diagnosticsEnabled;
        updateMoved = interfaceCfg_.updateCheckEnabled != parsed.updateCheckEnabled;
        cascade::core::copyInterfaceHalf(parsed, interfaceCfg_);
        interfaceSpoke_ = true;
    }
    // A CLICK WRITES THE CONSENT FIELDS INTO THE FILE AT ONCE, as a merge (brief 83): the ordinary save never writes them from memory.
    if (consentGuarded_ && (diagnosticsMoved || updateMoved)) {
        cascade::core::AppConfig c;
        std::vector<std::string> keys;
        if (diagnosticsMoved) { c.diagnosticsEnabled = parsed.diagnosticsEnabled; keys.push_back("diagnosticsEnabled"); }
        if (updateMoved) { c.updateCheckEnabled = parsed.updateCheckEnabled; keys.push_back("updateCheckEnabled"); }
        consentMergeAsync(c, keys, /*verifyAfter=*/!consentHolder_);
    }
    // A COPY WITHOUT THE LOCK KEEPS BOTH FAMILIES OFF FOR ITS WHOLE RUN: a click in it reaches the file (above) and nothing else.
    if (consentSecondCopy()) { return true; }
    // "OFF MEANS OFF" reaches the control thread's own hang watchdog through the half: when the switch moved, its reports go to the directory the host
    // allowed (ControlThreadOptions::diagnosticsDir) or nowhere. A host that named none (a bounded run) keeps whatever it started with.
    if (diagnosticsMoved && !controlDiagDir_.empty()) {
        setControlWatchdogReportDir(parsed.diagnosticsEnabled ? controlDiagDir_ : std::string());
    }
    // RULE R, Diagnostics family: both edges (the health ledger's gate, what the family counted, the unsent reports on disk).
    if (diagnosticsMoved) { diagnosticsFamilyEdge(parsed.diagnosticsEnabled, /*atStart=*/false); }
    return true;
}

cascade::core::AppConfig Engine::configSnapshot(std::uint64_t* edge) const {
    std::lock_guard<std::mutex> lk(configSnapMutex_);
    if (edge != nullptr) { *edge = configSnapEdges_; }
    return configSnap_;
}

// EVERY STEP, IN THE FRAME'S ORDER, for a front end with no frame: the GPS
// read the window takes before its frame (run()), then the phases above.
// One drain, not two: the window's second drain is for its keyboard. The
// key is the engine API's: its pass (pumpFrameBegin) ticks the transmitter.
// --- THE CONTROL THREAD (stage 3b; engine.hpp) -------------------------------

void Engine::startControlThread() { startControlThread(ControlThreadOptions{}); }

void Engine::armControlWatchdog(const ControlThreadOptions& options) {
    if (controlWatchdogArmed_) { return; }
    controlDiagDir_ = options.diagnosticsDir;
    // THE SENTINEL'S HEARTBEAT IS THE FRAME LOOP'S, and this thread's is that only when no window follows (ControlThreadOptions::sentinelHeartbeat; deep review of
    // engine/stage4, batch A, docs/engine-stage4.md 6.31): the watcher outside the process must not read this thread's 62 beats a second as a window that is alive.
    controlWatchdog_.setSentinelHeartbeat(options.sentinelHeartbeat);
    controlWatchdog_.setRole(cascade::core::HangWatchdog::Role::Control);   // its reports say `watchdog: control` and the pass's phase, not the window's frame scope
    controlWatchdog_.start(options.watchdogReportDir, options.watchdogThresholdMs);
    // THE START-UP BUDGET IS BY TIME AND PASSES, NOT BEATS (review of fix/freezes, finding 5): 30 s until 30 passes have completed or 30 s have gone, whichever is first.
    // (It was 30 beats, and the loop beats twice a pass: the budget was over after about 14 passes, a quarter of a second.)
    if (options.startupBudget) { controlWatchdog_.beginStartupByTime(); }   // ControlThreadOptions::startupBudget
    controlWatchdogArmed_ = true;
}

void Engine::startControlThread(const ControlThreadOptions& options) {
    if (controlThread_.joinable()) { return; }
    txPluginStopping_.store(false, std::memory_order_seq_cst);   // a thread restarted after a stop may drive a plugin's key again (the window is closed)
    armControlWatchdog(options);   // (a no-op when EngineService::start armed it before its first pass)
    {
        std::lock_guard<std::mutex> lk(controlExitMutex_);
        controlExited_ = false;
    }
    {
        // (The pacing state is the loop's and the stepping callers': set under the lock they wait on.)
        std::lock_guard<std::mutex> lk(controlWakeMutex_);
        controlWake_ = false;
        controlWakeNow_ = false;
        controlKick_ = false;
        lastKickNs_.store(0);
        passStartNs_.store(0);
        kickGapNs_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(options.kickGap).count());
        kickGraceNs_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(options.kickGrace).count());
        stepPending_ = false;
        // A step the last thread never finished (a stop mid-stepPass) must not leave the counters one behind for ever: the next request's
        // ticket would then never be reached.
        stepsDone_ = stepsAsked_;
        controlFloor_ = options.floor;
    }
    controlStepped_.store(options.stepped);
#ifdef _WIN32
    if (!options.stepped) {
        // THE PASS'S OWN TIMER (the capped-tail fix): made once, kept until ~Engine. CREATE_WAITABLE_TIMER_HIGH_RESOLUTION is Windows 10
        // 1803+; without it the loop falls back to the condition variable and the process timer resolution it needs (below).
        if (passWakeEvent_.load() == nullptr) {
            if (HANDLE ev = ::CreateEventW(nullptr, FALSE, FALSE, nullptr); ev != nullptr) { passWakeEvent_.store(ev); }
        }
        if (passTimer_.load() == nullptr) {
            constexpr DWORD kHighResolution = 0x00000002;  // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
            if (HANDLE t = ::CreateWaitableTimerExW(nullptr, nullptr, kHighResolution, TIMER_ALL_ACCESS); t != nullptr) { passTimer_.store(t); }
        }
        if (passTimer_.load() != nullptr && passWakeEvent_.load() != nullptr) {
            (void)::ResetEvent(static_cast<HANDLE>(passWakeEvent_.load()));  // a wake from before this start is not one of its
            cascade::core::diagLogf("engine pass: waits on its own high-resolution timer; no process timer resolution requested");
        } else if (options.timerResolutionMs > 0 && timeBeginPeriod(options.timerResolutionMs) == TIMERR_NOERROR) {
            timerResolutionApplied_ = options.timerResolutionMs;
            cascade::core::diagWarnf("engine pass: no high-resolution timer here; falling back to a %u ms process timer resolution", options.timerResolutionMs);
        }
    }
#endif
    controlRun_.store(true);
    controlThread_ = std::thread(&Engine::controlLoop, this, options.period, options.floor, options.stepped);
}

void Engine::stopControlThread() {
    if (!controlThread_.joinable()) { return; }
    // EVERY KEY UP FIRST, from this thread, before the join - whatever the
    // control thread is doing, and however long its current pass takes: the
    // Transmitter's own key-up stores, and the remote's release. With nothing
    // asserting the key the TX thread plays it down by itself within a block
    // (core/transmitter.hpp). The key RULES are the control thread's: its
    // loop ends them as its last act (ApiHost::engineStopping), and a pass
    // still running cannot re-key - the rules drive the Transmitter only
    // from a session's key, and every session's key is ended there too.
    transmitter_.setLatched(false);
    transmitter_.setPttHeld(false);
    // A PLUGIN'S KEY GOES UP TOO, and a pass still running cannot ask for it again (stub campaign B13): the flag first, a seq_cst fence, then the request. txPluginStep does
    // the mirror image (its request, a seq_cst fence, then the flag), and the two fences are what make "either it sees the flag, or this false lands after its true" a
    // theorem and not a hope - the argument is written out at that function's load of the flag (engine_tx_plugin.cpp). The window itself is the pass's; the loop's last act
    // closes it (ApiHost::engineStopping).
    txPluginStopping_.store(true, std::memory_order_seq_cst);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    transmitter_.setPluginKey(false);
    transmitter_.releaseRemote("the engine's control thread is stopping");
    controlRun_.store(false);
    controlParkForTest_.store(false);
    wakeControl();
    // A BOUNDED WAIT, THEN THE JOIN (kControlJoinWait says why it is joined
    // and not abandoned). The radio is already quiet: what is left is the
    // rest of the pass the thread is in, and a pass still running after the
    // bound becomes a line in the log rather than silence.
    bool exited = false;
    {
        std::unique_lock<std::mutex> lk(controlExitMutex_);
        exited = controlExitCv_.wait_for(lk, kControlJoinWait, [this] { return controlExited_; });
    }
    if (!exited) {
        cascade::core::diagWarnf("engine: the control thread did not come back within %lld ms; waiting for its pass's own bounds",
                  static_cast<long long>(kControlJoinWait.count()));
        // WHAT THAT PASS IS DOING (lane E28): a report of a stall that never ended holds one instant of it, taken at 5 s. Here, at the quit, is the one later
        // look there is: the step, the pass's age, and how much of that age the thread was on a processor (near the age: busy; near nothing: waiting, or not run).
        if (const std::int64_t beganNs = passStartNs_.load(); beganNs > 0) {
            const std::int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            bool known = false;
            const std::uint64_t cpuNs = cascade::core::threadCpuNsOf(controlThread_, &known);
            const std::int64_t beganCpuNs = passStartCpuNs_.load();
            const long long ranMs = (known && beganCpuNs >= 0) ? static_cast<long long>((static_cast<std::int64_t>(cpuNs) - beganCpuNs) / 1000000) : -1;
            cascade::core::diagWarnf("engine: the pass it is in: the %s step, %lld ms old, of which the thread ran %lld ms (-1: not known)",
                                     cascade::core::stall::passPhaseWord(cascade::core::stall::passPhase()), static_cast<long long>((nowNs - beganNs) / 1000000),
                                     ranMs);
        }
        // THE LAST BOUND (kControlAbandonWait, engine.hpp): a thread that is still not back is inside a call that does not return (the 0.99.120 field report: 35 s inside the system's
        // shell, with the quit waiting 67 s for it). Waiting longer only keeps the person waiting. It is LET GO, not joined, and the quit goes on without it: controlAbandoned() tells
        // shutdownQuiesce to stop here and EngineService::stop to save the settings and end the process; nothing may destroy this Engine under the thread.
        {
            const std::chrono::milliseconds lastWait = std::max(controlAbandonWait_ - kControlJoinWait, std::chrono::milliseconds::zero());
            std::unique_lock<std::mutex> lk(controlExitMutex_);
            exited = controlExitCv_.wait_for(lk, lastWait, [this] { return controlExited_; });
        }
        if (!exited) {
            cascade::core::diagWarnf("engine: the control thread is still inside a call that does not return after %lld ms; the quit goes on without it",
                                     static_cast<long long>(controlAbandonWait_.count()));
            controlAbandoned_.store(true);
            controlThread_.detach();
            controlWatchdog_.stop();
            controlWatchdogArmed_ = false;
            return;
        }
    }
    controlThread_.join();
    controlThreadId_.store(std::thread::id{});
    controlWatchdog_.stop();
    controlWatchdogArmed_ = false;
#ifdef _WIN32
    if (timerResolutionApplied_ > 0) {
        (void)timeEndPeriod(timerResolutionApplied_);
        timerResolutionApplied_ = 0;
    }
#endif
}

// pump()'s phases, in pump()'s order, in the pass's three parts. The transmitter is ticked by the engine API's pass
// (pumpFrameBegin), from the key rules.
void Engine::controlPass() {
    runPassPart(PassPart::Front);
    runPassPart(PassPart::Mute);
    runPassPart(PassPart::Back);
}

void Engine::runPassPart(PassPart part) {
    // THE PHASE, for a freeze report about this thread (core/stall_context.hpp): one relaxed store a step, a word from a closed list.
    using cascade::core::stall::PassPhase;
    // ...and EACH STEP IS TIMED (engine/slow_pass_step.hpp, lane E6): a step that took past the limit is named in the log as it ends, so a report taken after the stall
    // was over still says which step it was.
    PassStepTimer timed("the ", " step");
    const auto enter = [&timed](PassPhase phase) {
        cascade::core::stall::setPassPhase(phase);
        timed.next(cascade::core::stall::passPhaseWord(phase));
    };
    switch (part) {
        case PassPart::Front:
            enter(PassPhase::Gps);
            pollGpsReader();
            enter(PassPhase::Frame);
            pumpFrameBegin();
            enter(PassPhase::Inputs);
            pumpInputs();
            enter(PassPhase::Remote);
            pumpRemoteControls();
            enter(PassPhase::Plugins);
            pumpPlugins();
            enter(PassPhase::Patch);
            pumpPatch();
            enter(PassPhase::Publish);
            (void)pumpPublish();
            break;
        case PassPart::Mute:
            enter(PassPhase::Mute);
            pumpAudioMute();
            break;
        case PassPart::Back:
            enter(PassPhase::Workers);
            pumpWorkers();
            enter(PassPhase::Audio);
            pumpAudio();
            // THE ADDED RADIOS' OWN HOUSEKEEPING (stage 4): each under its own scope, after the first radio's.
            enter(PassPhase::Extra);
            pumpExtraReceivers();
            enter(PassPhase::Schedule);
            pumpSchedule();   // (timed recordings: engine_schedule.cpp)
            enter(PassPhase::Macros);
            pumpMacros();     // (a macro being played: engine_macros.cpp)
            forEachReceiver([this] { recplayPump(); });   // screen lane S3: rollover, clips and the replay buffer (engine_recplay.cpp)
            pumpSession();   // sessions (RB1): idle = one setting read
            enter(PassPhase::Wire);
            pumpWireB();      // (wire-b: the limit mask of every open radio: engine_wire_b.cpp)
            pumpWireC();      // wire-c (engine_wire_c.cpp)
            enter(PassPhase::Smeter);
            pollSmeterCal();  // (a calibration being measured: engine_smeter.cpp)
            timed.end();
            cascade::core::stall::setPassPhase(PassPhase::Idle);
            for (const auto& r : receivers_) {  // the pass is over: what is asked between passes is not counted against one
                if (r) { r->radioOps_.endPass(); }
            }
            break;
    }
}

// THE LOOP. Free-running (the product): a pass at least every `period`, at once when anything wakes it (a submit, a session's
// close, a posted piece of work, runPassNow), and never two passes' STARTS closer than `floor` (a wake inside the floor waits for the
// floor's end; a runPassNow's does not). Stepped (a bounded run): no pass of its own; the three parts of a pass, one for each
// stepPass, in the order the front end asks.
//
// WHY THE WAKE FLAG IS CLEARED WHEN THE PASS STARTS, not after the wait: a submit that lands while a pass is running sets the flag
// after the pass's own clearing, so the next pass is due at once (after the floor) - and a command pushed before the clearing is in
// the queue the pass drains afterwards. Clearing it after the wait would eat exactly that wake.
void Engine::controlLoop(std::chrono::milliseconds period, std::chrono::milliseconds floor, bool stepped) {
    controlThreadId_.store(std::this_thread::get_id());
    cascade::core::stall::registerThreadRole(cascade::core::stall::Role::Control);   // (what a freeze report says this thread is: core/stall_context.hpp)
    using SteadyClock = std::chrono::steady_clock;
    SteadyClock::time_point passStart{};
    bool first = true;
    std::int64_t wakeAtNs = 0;  // the wake the pass now running is serving (0: none - the period ran out, or a runPassNow)
    // THE WAIT, on the pass's own clock where there is one (see passTimer_): `lk` (controlWakeMutex_) is held on entry and on return, and
    // is dropped for the wait itself. It returns when `done()` (the flags, read under the lock) or `deadline`. Without the timer it is the
    // condition variable's wait_until, whose millisecond-granular timeout the PROCESS's timer resolution governs.
    void* const passTimer = stepped ? nullptr : passTimer_.load();
    void* const passEvent = stepped ? nullptr : passWakeEvent_.load();
    [[maybe_unused]] const bool ownClock = passTimer != nullptr && passEvent != nullptr;  // (used by the Windows branch only)
    auto waitUntil = [&](std::unique_lock<std::mutex>& lk, SteadyClock::time_point deadline, auto done) {
#ifdef _WIN32
        if (ownClock) {
            for (;;) {
                if (done()) { return; }
                const auto left = deadline - SteadyClock::now();
                if (left <= SteadyClock::duration::zero()) { return; }
                // A relative due time, in 100 ns units; SetWaitableTimer also un-signals a timer an earlier wait left expired.
                LARGE_INTEGER due;
                due.QuadPart = -std::max<LONGLONG>(1, static_cast<LONGLONG>(std::chrono::duration_cast<std::chrono::nanoseconds>(left).count() / 100));
                if (!::SetWaitableTimer(static_cast<HANDLE>(passTimer), &due, 0, nullptr, nullptr, FALSE)) {
                    controlWakeCv_.wait_until(lk, deadline, done);  // cannot arm it: the old wait, this once
                    return;
                }
                lk.unlock();
                const HANDLE handles[2] = {static_cast<HANDLE>(passTimer), static_cast<HANDLE>(passEvent)};
                (void)::WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                lk.lock();
            }
        }
#endif
        controlWakeCv_.wait_until(lk, deadline, done);
    };
    while (controlRun_.load()) {
        controlWatchdog_.heartbeat();
        if (stepped) {
            // IDLE UNTIL ASKED: the heartbeat goes on while the front end draws (a wait of a quarter second at most), so a front
            // end that is simply busy is not a hung pass - a part that runs long is, and is the watchdog's to report.
            std::unique_lock<std::mutex> lk(controlWakeMutex_);
            while (controlRun_.load() && !stepPending_) {
                controlWakeCv_.wait_for(lk, kSteppedIdleBeat);
                controlWatchdog_.heartbeat();
            }
            if (!controlRun_.load()) { break; }
            const PassPart part = stepPart_;
            stepPending_ = false;
            if (part == PassPart::Front) { passesBegun_.fetch_add(1); }
            lk.unlock();
            if (part == PassPart::Front) {
                while (controlParkForTest_.load() && controlRun_.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (const int stallMs = controlStallForTestMs_.exchange(0); stallMs > 0) {
                    controlInStallForTest_.store(true);
                    std::this_thread::sleep_for(std::chrono::milliseconds(stallMs));
                    controlInStallForTest_.store(false);
                }
            }
            if (!controlRun_.load()) { break; }
            runPassPart(part);
            lk.lock();
            if (part == PassPart::Back) {
                controlPasses_.fetch_add(1);
                controlWatchdog_.notePassCompleted();
                passesEnded_.store(passesBegun_.load());
            }
            ++stepsDone_;
            lk.unlock();
            passDoneCv_.notify_all();
            continue;
        }
        {
            std::unique_lock<std::mutex> lk(controlWakeMutex_);
            const bool firstPass = first;
            if (!first) {
                // THE PASS PERIOD (engine-stage4.md decision 2): a pass every `period`, and at once when an interface submits or
                // closes a session (wakeControl) - so a control lands within one pass's own time of its submit, not a period later.
                //
                // THE FRAME'S KICK (6.9): while frames are kicking the pass, the timer is a fallback that must not fire before the next frame's
                // kick - a 60 Hz frame is 16.7 ms and the period 16 - so with a kick in the last `kickGrace` the wait runs to the kick's grace
                // (a kick resets it) rather than to the period; once the frames have stopped, the wait after the one grace that ran out is the
                // period again. Every kick arrives as a flag and ends the wait like a wake.
                const auto periodDone = [this] { return controlWake_ || controlWakeNow_ || controlKick_ || !controlRun_.load(); };
                const auto periodDeadline = [&] {
                    SteadyClock::time_point deadline = passStart + period;
                    if (const std::int64_t graceNs = kickGraceNs_.load(std::memory_order_relaxed); graceNs > 0) {
                        const std::int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now().time_since_epoch()).count();
                        const std::int64_t kickNs = lastKickNs_.load(std::memory_order_relaxed);
                        if (kickNs != 0 && nowNs - kickNs < graceNs) {
                            deadline = std::max(deadline, SteadyClock::time_point(std::chrono::nanoseconds(kickNs + graceNs)));
                        }
                    }
                    return deadline;
                };
                // HOW LONG THE WAIT ITSELF TOOK is watched too (engine/slow_pass_step.hpp): no step's timing can see a pass thread that was not woken, or was not run.
                const SteadyClock::time_point waitBegan = SteadyClock::now();
                for (;;) {
                    waitUntil(lk, periodDeadline(), periodDone);
                    if (periodDone()) { break; }
                    // THE TIMER RAN OUT - but the deadline this wait was given was fixed when it began, and a kick that arrived during it
                    // may have moved the fallback on: a kick the gap DROPPED (it came within kickGap of a pass the timer had just started)
                    // stamps lastKickNs_ and starts no pass, so without this look the timer fires again at the old deadline, the next
                    // kick again lands inside the gap of that pass, and the pass stays timer-paced for as many frames as it takes the two
                    // phases to drift apart (K1 measured up to 17 timer passes after the frames began; 6.9). The frames are flowing: wait on.
                    if (periodDeadline() <= SteadyClock::now()) { break; }
                }
                // (past the PERIOD and the limit together: a long period is not a late wait, and a wake or a kick only ever ends the wait sooner)
                if (const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - waitBegan); waited >= period + std::chrono::milliseconds(kSlowPassStepMs)) {
                    noteSlowPassStep("the wait ", "between passes", "", static_cast<long long>(waited.count()));
                }
                // THE FLOOR (adopted decision 6): a wake inside it waits the rest of it out; a runPassNow's does not.
                if (floor.count() > 0 && controlRun_.load() && !controlWakeNow_) {
                    waitUntil(lk, passStart + floor, [this] { return controlWakeNow_ || !controlRun_.load(); });
                }
            }
            first = false;
            if (controlWake_ || controlWakeNow_) { passStats_.wakes.fetch_add(1); }
            if (controlKick_) { passStats_.kickedPasses.fetch_add(1); }
            if (!firstPass && !controlWake_ && !controlWakeNow_ && !controlKick_ && controlRun_.load()) { passStats_.timedPasses.fetch_add(1); }
            // The pass's start is stamped here, with the flags cleared, under the lock frameKick judges its gap under.
            passStart = SteadyClock::now();
            passStartNs_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(passStart.time_since_epoch()).count(), std::memory_order_relaxed);
            {
                bool cpuKnown = false;
                const std::uint64_t cpuNs = cascade::core::currentThreadCpuNs(&cpuKnown);
                passStartCpuNs_.store(cpuKnown ? static_cast<std::int64_t>(cpuNs) : -1, std::memory_order_relaxed);
            }
            controlWake_ = false;
            controlWakeNow_ = false;
            controlKick_ = false;
            wakeAtNs = controlWakeAtNs_;
            controlWakeAtNs_ = 0;
            if (!controlRun_.load()) { break; }
            passesBegun_.fetch_add(1);
        }
        if (testHooks_.passStarting != nullptr) { testHooks_.passStarting(); }
        controlWatchdog_.heartbeat();
        while (controlParkForTest_.load() && controlRun_.load()) {
            controlParkedForTest_.store(true);  // (the acknowledgement a test waits for: no pass is running, and none will begin)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        controlParkedForTest_.store(false);
        if (!controlRun_.load()) { break; }
        if (const int stallMs = controlStallForTestMs_.exchange(0); stallMs > 0) {
            controlInStallForTest_.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(stallMs));
            controlInStallForTest_.store(false);
        }
        controlPass();
        controlPasses_.fetch_add(1);
        controlWatchdog_.notePassCompleted();   // (the start-up budget counts passes, not beats)
        {
            const std::uint64_t us = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::now() - passStart).count());
            passStats_.passes.fetch_add(1);
            passStats_.sumUs.fetch_add(us);
            passDurHist_.add(us);
            // SUBMIT TO PUBLISH: from the wake this pass serves to the moment its publish (results included) was done.
            if (wakeAtNs != 0) {
                const std::int64_t pubNs = lastPublishNs_.load(std::memory_order_acquire);
                if (pubNs >= wakeAtNs) {
                    const std::uint64_t lag = static_cast<std::uint64_t>((pubNs - wakeAtNs) / 1000);
                    passStats_.lagCount.fetch_add(1, std::memory_order_relaxed);
                    passStats_.lagSumUs.fetch_add(lag, std::memory_order_relaxed);
                    std::uint64_t lm = passStats_.lagMaxUs.load(std::memory_order_relaxed);
                    while (lag > lm && !passStats_.lagMaxUs.compare_exchange_weak(lm, lag)) {}
                    passLagHist_.add(lag);
                }
            }
            wakeAtNs = 0;
            std::uint64_t prev = passStats_.maxUs.load();
            while (us > prev && !passStats_.maxUs.compare_exchange_weak(prev, us)) {}
            if (us > static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(period).count())) {
                passStats_.overPeriod.fetch_add(1);
            }
        }
        {
            std::lock_guard<std::mutex> lk(controlWakeMutex_);
            passesEnded_.store(passesBegun_.load());
        }
        passDoneCv_.notify_all();
    }
    if (!stepped) {
        const PassStats st = passStats();
        cascade::core::diagLogf("engine pass: %llu passes, mean %.0f us, longest %.0f us, %llu longer than the %d ms period, %llu started by a wake",
                                static_cast<unsigned long long>(st.passes), st.passes > 0 ? static_cast<double>(st.sumUs) / static_cast<double>(st.passes) : 0.0,
                                static_cast<double>(st.maxUs), static_cast<unsigned long long>(st.overPeriod), static_cast<int>(period.count()),
                                static_cast<unsigned long long>(st.wakes));
        cascade::core::diagLogf("engine pass: duration p50 <= %llu us, p99 <= %llu us; submit to publish: %llu served, mean %.0f us, p50 <= %llu us, p99 <= %llu us, longest %llu us",
                                static_cast<unsigned long long>(st.durationP50Us), static_cast<unsigned long long>(st.durationP99Us),
                                static_cast<unsigned long long>(st.lagCount), st.lagCount > 0 ? static_cast<double>(st.lagSumUs) / static_cast<double>(st.lagCount) : 0.0,
                                static_cast<unsigned long long>(st.lagP50Us), static_cast<unsigned long long>(st.lagP99Us), static_cast<unsigned long long>(st.lagMaxUs));
    }
    // THE LAST ACT, by the thread that ticks the transmitter: stop() never
    // runs beside a tick(). The key is already up (stopControlThread let go
    // of it before asking this loop to end); this ends the TX thread. The key
    // rules first, on this thread (they are its), so nothing a pass decided
    // outlives the loop.
    api_->engineStopping();
    transmitter_.stop();
    {
        std::lock_guard<std::mutex> lk(controlExitMutex_);
        controlExited_ = true;
    }
    controlExitCv_.notify_all();
    // Anyone waiting for a pass or a step is told the thread has gone.
    passDoneCv_.notify_all();
}

// THE WAIT A FRONT-END THREAD MAKES FOR THE PASS (stepPass, runPassNow). `lk` holds controlWakeMutex_. If the caller is the front
// end's own thread - the one that installed the plugin UI's applier - it applies any directive the pass posts while it waits: the
// pass is, at that moment, doing what the frame's own apply would have answered (the unload handshake waits for the interface to
// acknowledge), and the interface's frame is blocked in this very call. The post notifies passDoneCv_ (PluginDirectiveLink's
// onPost), so the apply follows it at once; the 20 ms timeout is a safety net, not the mechanism.
bool Engine::waitForPassCounter(std::unique_lock<std::mutex>& lk, const std::function<bool()>& done,
                                std::chrono::milliseconds bound) {
    const auto deadline = std::chrono::steady_clock::now() + bound;
    const bool frontEnd = pluginGuiThread_.load() == std::this_thread::get_id();
    for (;;) {
        if (done()) { return true; }
        if (!controlRun_.load()) { return false; }
        if (std::chrono::steady_clock::now() >= deadline) { return false; }
        if (frontEnd && pluginLink_.hasPending()) {
            std::shared_ptr<const PluginUiApplier> applier;
            {
                std::lock_guard<std::mutex> ak(pluginApplierMutex_);
                applier = pluginApplier_;
            }
            if (applier != nullptr) {
                lk.unlock();
                pluginLink_.applyNewest(*applier);
                lk.lock();
                continue;
            }
        }
        passDoneCv_.wait_for(lk, kPassWaitNet);
    }
}

void Engine::stepPass(PassPart part) {
    if (!controlThreadRunning()) {
        runPassPart(part);  // no control thread: the front end is the pump, as it was before the move
        return;
    }
    if (!controlStepped_.load() || onControlThread()) { return; }  // free-running: the pass runs by itself
    // THE FRAME LOOP WAITS HERE FOR THE PART OF THE PASS THAT RAN ON ITS THREAD BEFORE THE SPLIT, so what the part does - a plugin reload, a recording's start - is the frame's time, and the
    // control thread may open the frame's scopes for the length of the wait (core/frame_timing.hpp, OwnedFrameScope). A thread that is not the frame loop's takes a loan that does nothing.
    cascade::core::FrameLoan frameLoan;
    // One requester at a time: the request slot holds one part.
    std::lock_guard<std::mutex> serial(stepRequestMutex_);
    std::unique_lock<std::mutex> lk(controlWakeMutex_);
    const std::uint64_t ticket = ++stepsAsked_;
    stepPart_ = part;
    stepPending_ = true;
    controlWakeCv_.notify_one();
    (void)waitForPassCounter(lk, [this, ticket] { return stepsDone_ >= ticket; }, std::chrono::milliseconds(60000));
}

bool Engine::runPassNow(std::chrono::milliseconds bound) {
    if (!controlThreadRunning()) {
        controlPass();
        return true;
    }
    if (onControlThread()) { return false; }  // a pass cannot wait for itself
    if (controlStepped_.load()) {
        const std::uint64_t target = passesBegun_.load() + 1;
        stepPass(PassPart::Front);
        stepPass(PassPart::Mute);
        stepPass(PassPart::Back);
        return passesEnded_.load() >= target;
    }
    std::unique_lock<std::mutex> lk(controlWakeMutex_);
    const std::uint64_t target = passesBegun_.load() + 1;
    controlWake_ = true;
    controlWakeNow_ = true;
    controlWakeCv_.notify_one();
    kickControlWait();
    return waitForPassCounter(lk, [this, target] { return passesEnded_.load() >= target; }, bound);
}

void Engine::pauseWaitWatchdog() {
    if (onControlThread()) {
        controlWatchdog_.pause();
    } else {
        host_->pauseWatchdog();
    }
}

void Engine::resumeWaitWatchdog() {
    if (onControlThread()) {
        controlWatchdog_.resume();
    } else {
        host_->resumeWatchdog();
    }
}

void Engine::pump() { controlPass(); }

// --- WHAT A HOST OF THE ENGINE NEEDS OF IT (shell retirement R6; engine.hpp) -------------------------------------------------------------------

ConfigReadback Engine::configReadback() {
    ConfigReadback r;
    r.modeIndex = rx().modeIndex_;
    r.centreHz = rx().pipeline_.activeSource().centerFrequencyHz();
    return r;
}

void Engine::configureHeartbeat() {
    // Armed only with the switch ON and a valid id (an id alone is not consent; brief H1).
    telemetryHeartbeat_.configure(cascade::core::telemetryEndpoint(), telemetryEnabled_ ? telemetryInstallId_ : std::string(), cascade::versionString());
    // AN INTERACTIVE RUN ARMS THE RADIO REPORTS' SEND beside the heartbeat (a bounded run never does). Whether anything is actually posted is
    // radioreport::kRadioReportsLiveSend, which is true in this build (a test or a drive still sends nothing off this computer: core/report_send_guard.hpp).
    cascade::core::radioreport::global().setLiveSend(true);
}

void Engine::requestPluginStatusReport() {
    std::lock_guard<std::mutex> lk(frontEndFactsMutex_);
    if (frontEndFacts_.pluginStatus == nullptr) { frontEndFacts_.pluginStatus = std::make_shared<const PluginStatusFacts>(); }
}

}  // namespace cascade::engine
