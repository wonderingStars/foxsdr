// foxsdr-slint - THE SLINT WINDOW (docs/engine-stage4.md 6.36; phase 2, step 2 of the port): the Workbench main
// screen as a client of the C API table, HOSTED AS THE APPLICATION.
//
// The host owns an EngineService exactly as src/main.cpp does, opens a LOCAL session with VIEW|TUNE|SETTINGS, and
// on a 33 ms tick (host_tick.hpp: run from the event loop, outside Slint's timer pass) heartbeats, read_state()s into the window's properties (through host_logic.hpp, the
// tested unit), read_list()s the lists the screen draws when listSeq moves, read_spectrum()s on a NEW frame only
// (painting into two persistent SharedPixelBuffers per well, alternated so a buffer the renderer still holds is
// never written: the detach count printed at exit is the proof), and drains poll_results. Every key, gesture and
// shortcut of ui/main.slint becomes one submit() here; the app-level opcodes (click-to-tune, edge drag, display
// floor/ceiling, markers) come from core/app_commands.hpp, a constants-only header, through the same submit().
// Nothing of the receiver is reached except through the table.
//
// THE BOOT IS THE IMGUI WINDOW'S, STEP FOR STEP (src/main.cpp): bootProcess(ProcessKind::Host, ...) - which owns the
// single-instance claim, the crash handlers, the diagnostics folders, the stored Diagnostics switch, the sentinel, the
// console handler, the helper and tool modes and the refusal of arguments it does not know - then the service built with
// the window application's options, the settings file's lock (a real session only), the restore, the session on the
// table, the start, the run, the stop. bootProcess decides the settings file now: in a real session the user's own
// per-user file, %APPDATA%\foxsdr\config.json; in a bounded run (`--frames N`) none, unless CASCADE_CONFIG_TEST names one.
// The preview's own settings folder, --config, FOXSDR_SLINT_CONFIG and the refusal to touch the real file are GONE, and
// the window is no longer labelled a preview. A SCRATCH RUN is therefore a bounded run with CASCADE_CONFIG_TEST naming
// the file, or an interactive run with APPDATA, LOCALAPPDATA and USERPROFILE redirected to a scratch profile (the GUI test
// gate's way; slint-run.bat does both). A test never runs this program on the real profile.
//
// THE HOUSEKEEPING the ImGui window does around its frame loop - the update check and its card, the crash-report sweep,
// the two senders, the sentinel's phases and heartbeat, the console's close request, the settings handed to the engine at
// the end - is host_duties.hpp, tested without a window. The tick below calls its poll(); the order at the end is
// finish(), the service's stop(), closed() (tests/test_slint_duties.cpp holds this file's order from its text).

#include <algorithm>
#include "core/drop_warning.hpp"   // lane KM1: the receiver chip says when samples are being dropped
#include "core/stall_context.hpp"
#include "core/relaunch_marker.hpp"
#include "core/telemetry.hpp"
#include "user_wait.hpp"
#include "window_watch.hpp"
#include "core/plain_error.hpp"
#include "safe_text.hpp"
#include <array>
#include "first_frame_guard.hpp"
#include "frame_meter.hpp"
#include "gaps_logic.hpp"
#include "gaps_win.hpp"
#include "host_tick.hpp"
#include <chrono>
#include <thread>
#include <type_traits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <slint.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "stb_image_write.h"

#include "foxsdr_api.h"
#include "core/airband_data.hpp"
#include "core/app_commands.hpp"
#include "core/config_halves.hpp"
#include "core/plugin_menus.hpp"
#include "core/gain_step.hpp"
#include "core/diag_log.hpp"
#include "core/first_sound_host.hpp"
#include "core/i18n.hpp"
#include "core/version.hpp"
#include "core/utf8_text.hpp"
#include "core/view_follow.hpp"
#include "engine/wire_c_open.hpp"
#include "engine/engine_service.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine/process_boot.hpp"
#include "engine/window_service_options.hpp"
#include "extend_publish.hpp"
#include "notices_publish.hpp"   // plugins' notices: the sheet at Install / Update and the Notices headings
#include "core/store_fixtures.hpp"   // a bounded run's plugin store served from a folder
#include "host_duties.hpp"
#include "host_logic.hpp"
#include "input_script.hpp"
#include "key_dispatch.hpp"
#include "look_logic.hpp"
#include "bandplan_slint.hpp"
#include "channels_publish.hpp"
#include "core/channel_ui.hpp"
#include "gui/tuning_reads.hpp"
#include "gui/mute_key.hpp"   // the MUTE lamp's key: its words (lane FS2)
#include "gui/ui_scale.hpp"
#include "kit_publish.hpp"
#include "vehicle_publish.hpp"   // vehicle mode (CV1c)
#include "vehicle_win.hpp"
#include "cjk_register.hpp"
#include "patch_publish.hpp"
#include "radio_view.hpp"
#include "transmit_publish.hpp"
#include "scope_publish.hpp"
#include "view3d_publish.hpp"
#include "simple_around.hpp"
#include "simple_squelch.hpp"
#include "simple_view_choice.hpp"
#include "simple_view_publish.hpp"
#include "simple_waterfall_publish.hpp"
#include "mode_switch_publish.hpp"
#include "core/window_mode.hpp"
#include "core/window_mode_store.hpp"
#include "workspace_logic.hpp"
#include "workspace_publish.hpp"
#include "radio_mix_logic.hpp"
#include "radio_mix_publish.hpp"
#include "link_logic.hpp"
#include "workspace_prefs.hpp"
#include "layouts_prefs.hpp"
#include "export_logic.hpp"
#include "spectrum_extras.hpp"
#include "screenlook_logic.hpp"   // what the screen remembers of the spectrum and waterfall choices
#include "core/display_range.hpp"
#include "mark_layout.hpp"
#include "core/disk_job.hpp"
#include "lanec_publish.hpp"   // screen lane C (docs/multi-radio-records/screen-c.md)
#include "lanek_publish.hpp"   // screen lane K (docs/multi-radio-records/screen-k.md)
#include "lanel_publish.hpp"   // screen lane L (docs/multi-radio-records/screen-l.md)
#include "setup_publish.hpp"   // the plugin setup walkthrough (docs/setup-walkthrough.md)
#include "setup_win_run.hpp"   // 0.99.121 SW1: the first-run setup window
#include "net_radio_setup_publish.hpp"   // the setup screen of a radio found on the local network (lane F2 of 0.99.118)
#include "core/file_pick.hpp"
#include "desk_logic.hpp"
#include "lanem_logic.hpp"     // screen lane M (docs/multi-radio-records/screen-m.md): a mark's credit line
#include "lanem_publish.hpp"   // screen lane M: the controls of the wiring second passes
#include "s1_publish.hpp"     // screen lane S1 (wave 8): the receive controls the engine had commands for
#include "core/health_events.hpp"   // screen lane S2: a picture or a log line that could not be written is counted
#include "lanes2_folder.hpp"   // screen lane S2: the folder chooser (the real dialog; a test stands in)
#include "lanes2_publish.hpp"   // screen lane S2: the spectrum and tuning controls
#include "engine/s4b_notify_win.hpp"   // screen lane S4b: the real desktop notification (a real run only)
#include "s4b_macro_rec.hpp"
#include "s4b_publish.hpp"     // screen lane S4b: the locked-out frequencies and the servers other programs connect to
#include "setup_auto.hpp"       // RADIO SETUP opens by itself for a person with no usable radio, on the first three launches
#include "s4_publish.hpp"      // screen lane S4: the scanner's saved hits, the outputs and the alerts
#include "s5_publish.hpp"      // screen lane S5: radios and sources a user could not reach or set
#include "lanes3_publish.hpp"   // screen lane S3: recording and playback controls
#include "core/status_clock.hpp"
#include "knob_host.hpp"       // lane X, G5-16: the controllers
#include "tester_host.hpp"    // lane X, WG2-1492: the tester usage recorder
#include "lanex_help.hpp"
#include "tour_publish.hpp"   // the first-launch tour (LANE UI): the welcome card, the radio check and eight stops
#include "lanex_publish.hpp"   // lane X (docs/multi-radio-records/lane-x.md): the in-window help and the speed test
#include "sysmenu_win.hpp"   // window gaps lane 1: the title rail's own system menu (ledger row 14)
#include "window_guard.hpp"   // the outside-resize guard: a size asked from outside never exceeds the graphics limit
#include "sysmenu_win.hpp"   // window gaps lane 1: the title rail's own system menu (ledger row 14)
#include "gaps1_publish.hpp"   // window gaps lane 1: the start-up questions (did not close normally, Link this FoxSDR?) and the plugin fault cards
#include "core/sys_first_run.hpp"
#include "core/zoom_select.hpp"
#include "workspace_testseam.hpp"
#include "plugin_kit.hpp"
#include "handover_sheet.hpp"   // 0.99.113: who owns the one Handover sheet
#include "handover_host.hpp"   // engine fixes 7: Legacy as a choice in the Layouts menu
#include "radio_move_host.hpp"   // field fix A2: a radio held by another FoxSDR window - move it here, or leave it
#include "radio_refusal_gate.hpp"   // 0.99.113: a refused radio choice says why - the popup's one gate (mayShowRefusalPopup)
#include "core/radio_refusal_popup.hpp"
#include "core/window_handover.hpp"
#include "core/sentinel.hpp"
#include "signal_publish.hpp"
#include "signatures.hpp"
#include "system_publish.hpp"
#include "tools_publish.hpp"

#include "main.h"  // generated from ui/main.slint by slint_target_sources
#include "input_target.hpp"   // after main.h: the scripted input drives the generated MainWindow's elements (docs 6.47)
#include "find_publish.hpp"   // a search row's control brought into view and marked
#include "find_table.hpp"     // the features, their words and their places: Ctrl+K and Help read one table

using namespace foxsdr::slinthost;

// THE TUNE STEPS, with the words the menu shows (docs 6.52): the key wore fmtKHz's "25.0 kHz" while its menu row said "25 kHz" - one table
// names both, so the key reads what the row the user picked read; a step the table does not hold (a saved value) falls back to fmtKHz.
constexpr std::array<std::pair<const char*, double>, 9> kTuneSteps{{{"1 kHz", 1000}, {"5 kHz", 5000}, {"6.25 kHz", 6250}, {"9 kHz", 9000}, {"10 kHz", 10000}, {"12.5 kHz", 12500}, {"25 kHz", 25000}, {"50 kHz", 50000}, {"100 kHz", 100000}}};
static std::string tuneStepLabel(double hz) {
    for (const auto& s : kTuneSteps) { if (std::fabs(hz - s.second) < 1e-9) { return s.first; } }
    return fmtKHz(hz);
}

namespace {

std::string lower(std::string s) {
    for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    return s;
}

std::string fmt(const char* f, double v) { std::string s; cascade::core::formatUtf8(s, f, v); return s; }   // a std::string, never a fixed buffer (test_i18n)
slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }

// (Signatures - publish a model only when its content changed - is signatures.hpp, shared with the plugin kit's publisher.)
std::string sigOf(const std::vector<Tick>& t) { std::string s; for (const auto& k : t) { s += fmt("%.6f|", k.frac) + k.label + ";"; } return s; }
std::int64_t nowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

constexpr double kZoomPerNotch = foxsdr::slinthost::kZoomStepPerNotch;   // the panes' wheel zooms by the same factor (workspace_logic.hpp)
// The bookmark names' stacking rule works in pixels (docs 6.52): the plot is taken at the trace's painted width, and a caption glyph (Theme.font-cap,
// 10 px) at 6 px - the window never hands its plot width back here, and the rule needs only the proportions to decide which names touch.
// (The painted width is the radio's own: RadioView::wells.size.traceW, radio_view.hpp.)
constexpr double kSpectrumCapCharPx = 6.0;

// What the host reads from the table's lists when listSeq moves.
struct ListsSnapshot {
    std::string gainStage, gainUnit; double gainMin = 0, gainMax = 1, gainStep = 1; bool haveGain = false;
    std::string antenna; int antennaCount = 0;
    bool converter = false; std::string converterName; double converterLoHz = 0;
    struct Band { std::string name; double startHz, stopHz; std::string service; std::uint32_t colour = 0; };   // service and colour: the plan list's detail and value[2] (the band-plan palettes, window-gaps-2)
    std::vector<Band> bands;
    struct Mark { std::string name; double hz, widthHz; std::uint32_t rgba; bool span, dashed, spectrumOnly; std::string plugin; std::string credit; };   // plugin: the module that set it (the list item's detail); credit: the plugin's credit line for the mark (screen lane M, row 21)
    std::vector<Mark> marks;
    struct Bookmark { std::uint64_t id; std::string name; double hz; bool favourite; };
    std::vector<Bookmark> bookmarks;
    struct Marker { std::uint64_t id; std::string note; double hz; };
    std::vector<Marker> markers;
    std::vector<std::string> decodersFed;
    std::vector<std::string> muteCauses;
    std::vector<std::string> pluginNames;
    int webPort = 0; bool webListening = false; std::string webRefused;
    int catPort = 0; bool catListening = false;
    std::string recorderValue, recorderDetail; bool recording = false;
    unsigned fittedPlugins = 0;
};

enum class MenuKind { None, Counter, Trace, Marker, MarkerClear, TuneStep, App, Modes, Layouts, MarkTab, Channels };
enum class Face { Plain, Drum, Nixie };

struct PaletteAction { std::string kind, title, detail; std::function<void()> run; };

}  // namespace

int main(int argc, char** argv) {
    using namespace cascade::engine;

    // RUST_BACKTRACE is deliberately NOT set here: measured with RUST_BACKTRACE=1 on a real Slint panic in this build
    // (test_slint_safe_text --raw), the backtrace is the single line "stack backtrace:" (no symbols), so it adds nothing to a
    // report. The panic line and its message already carry the location.

    // THE START-UP GUARD (first_frame_guard.hpp): this program started as the guard of another copy of itself does nothing but wait - before
    // the boot, so it takes no instance claim, reads no setting and arms nothing.
    if (argc >= 2 && std::strcmp(argv[1], foxsdr::slintguard::kGuardArg) == 0) { return foxsdr::slintguard::runGuardMain(argc, argv); }
    // ...and the mark the guard leaves on the one program it starts again, read and cleared before anything this program starts could inherit it.
    const foxsdr::slintguard::Mark gfxMark = foxsdr::slintguard::takeMark();
    foxsdr::slintguard::WindowStart windowStart(gfxMark);

    // EVERYTHING before the window: the console, the helper modes, the crash handlers, the instance claim, the argument parse, the tool
    // modes, the stderr capture, the console handler and the sentinel - in that order, in bootProcess (src/main.cpp). A helper, a tool
    // mode, a refused argument or a link handed to the instance already running ends the process here.
    const BootResult boot = bootProcess(ProcessKind::Host, argc, argv);
    if (boot.exit) { return boot.exitCode; }
    if (gfxMark.present && !gfxMark.remembered) {   // (a remembered start was not a restart: first_frame_guard says why on stderr)
        cascade::core::diagLogf("window: started again by the start-up guard - process %lu ended with 0x%08lX before its window had appeared; this run draws with Skia's software renderer",
                                gfxMark.firstPid, gfxMark.firstExit);
    }
    BoundedRun bounded(boot.frames);
    // The settings file this run owns: boot's answer, whatever it is (see the header comment).
    const std::string configPath = boot.configPath;
    // ENGINE FIXES 7, LEGACY IS A CHOICE (core/window_handover.hpp): declared FIRST so it is destroyed LAST - a window that chose the other window starts it from this object's destructor,
    // after the engine service (the settings lock, the radios), the plugin kit and the screen are gone.
    cascade::core::handover::HandoverAtExit handoverExit;
    // The start of the main entry: a person who last chose Legacy gets Legacy. Nothing exists yet - no lock, no radio, no window. A window started BY a hand-over never hands back (the loop
    // guard), and a Legacy program that is not there leaves the person in this window.
    const bool setupOffer = boot.frames < 0 && !configPath.empty() && cascade::core::setup::setupNeed(std::filesystem::path(configPath).parent_path()) == cascade::core::setup::SetupNeed::Update;   // the one offer comes first
    if (!setupOffer && !boot.handover.present && !configPath.empty() && cascade::core::handover::readChoice(configPath) == cascade::core::handover::Window::Legacy &&
        cascade::core::handover::preflight(cascade::core::handover::Window::Legacy).empty()) {
        cascade::core::handover::Request r;
        r.from = cascade::core::handover::Window::New;
        r.target = cascade::core::handover::Window::Legacy;
        r.configPath = configPath;
        r.safePlugins = boot.safePlugins;
        handoverExit.set(r);
        cascade::core::sentinelSetEnabled(false);   // nothing of this run was started: its ending is not a report
        std::fprintf(stderr, "foxsdr-slint: the Legacy window was the last one chosen: opening it\n");
        return 0;
    }

    // THE ENGINE'S SERVICE, as src/main.cpp holds it: built first, destroyed last; the window is its client. The diagnostics directory is
    // empty unless this run is ALLOWED to write - which is not the same as whether the user wants it: the stored switch decides that.
    WindowServiceRun run;
    run.configPath = boot.configPath;
    run.diagnosticsDir = boot.mayWrite ? cascade::core::diagCrashDir() : std::string();
    run.frames = boot.frames;
    run.safePlugins = boot.safePlugins;
    if (boot.safePlugins) { std::fprintf(stderr, "foxsdr-slint: safe mode - no plugin will be loaded in this session\n"); }
    ServiceOptions options = windowServiceOptions(run);
    options.windowKind = "new";   // WHICH WINDOW (radio reports, contract 3.11)
    // A BOUNDED RUN'S PASS FREE-RUNS HERE. windowServiceOptions steps a bounded run's pass by the window's frames (the ImGui window runs each
    // part of the pass itself, through the host's hooks); this window has none of that and only reads what the engine publishes, so its N ticks
    // are N heartbeats of a pass that runs on its own thread - what FOXSDR_PASS=free asks of the ImGui window, and what a real session has.
    if (boot.frames >= 0) { options.stepped = false; }
    // A SETUP IS ABOUT TO SHOW: it writes the plugin folder itself, so the engine fetches nothing until it has gone (askForAircraftPlugin, below).
    const bool setupWillShow = boot.frames < 0 && !bounded.bounded() && !configPath.empty() &&
                               cascade::core::setup::setupNeed(std::filesystem::path(configPath).parent_path()) != cascade::core::setup::SetupNeed::NotNeeded;
    options.ownPluginsAfterSetup = setupWillShow;
    EngineService service(options);

    // THE SETTINGS FILE'S LOCK (src/main.cpp), for a real session only: the headless engine shares this file by design and refuses to run
    // beside the window on it, so the window application says it is here by taking the lock it looks for. BEST EFFORT, never a refusal (the
    // service's options say so: a second window has always been allowed); a refusal's sentence is shown here and in About all the same, for
    // the day a host asks for a strict lock. A bounded run takes none and stays as hermetic as it was.
    std::string lockSentence;
    const bool lockAsked = boot.frames < 0 && service.persistent();
    bool lockAccepted = true;
    if (lockAsked) {
        lockAccepted = service.acquireConfig(lockSentence);
        if (!lockAccepted) { std::fprintf(stderr, "foxsdr-slint: %s\n", lockSentence.c_str()); }
    }

    // THE RESTORE (the plugin scan, the settings file's load, the receiver's half applied...), then CASCADE_CONFIG_TEST's read-back line.
    if (!bounded.bounded()) { service.engine().startHandoffServer("slint"); }   // field fix A2: before the saved radio is opened, so a radio held by another FoxSDR window can be offered to this one
    const EngineService::Restored restored = service.restore();
    // SCREEN LANE K: a NEW profile (EngineService::Restored::newProfile - the restore decides it, before anything of this run writes the settings file): the setup opens at the first tick.
    const bool laneKFirstRun = boot.frames < 0 && restored.newProfile;
    if (boot.announceConfig && service.persistent()) { EngineService::announce(restored); }

    // THE FREQUENCY LOCK (slint-gaps.md item 3): every publisher is handed this copy of the table, whose submit and submit_text refuse the tuning commands of a locked radio (gaps_logic.hpp)
    const FoxEngineApi* const rawApi = engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
    const FoxEngineApi* api = foxsdr::slintlanec::deltaLockApi(foxsdr::slintgaps::lockedApi(rawApi), &foxsdr::slintlanec::deltaMaskNow, &foxsdr::slintlanec::deltaRadioOf);   // screen lane C, T8: the delta lock sits over the frequency lock
    api = foxsdr::slints4b::recordingApi(api);   // screen lane S4b: the macro recorder's tap (it does nothing until the person turns recording on)
    FoxEngine* handle = service.engine().apiHandle();
    if (!bounded.bounded()) { service.engine().setDesktopNotifier(std::make_shared<cascade::engine::s4b::DesktopNotifier>()); }   // screen lane S4b: a real run shows a raised alert on the desktop; a bounded (scripted) run and every test show none
    if (api == nullptr || handle == nullptr) { std::fprintf(stderr, "foxsdr-slint: no API table\n"); return 1; }
    // A bounded (scripted) run and every test open NO browser and no folder: a confirmed open of a plugin's request is only recorded (`state openask.opened`).
    const auto openRecord = std::make_shared<cascade::engine::wirec::OpenRecord>();
    if (bounded.bounded()) {
        const char* const file = std::getenv("FOXSDR_OPEN_RECORD");
        service.engine().setPluginOpener(cascade::engine::wirec::recordingOpener(file != nullptr ? file : "", openRecord));
    }

    FoxSessionParams p{};
    p.structSize = sizeof(p);
    p.flags = FOXAPI_SESSION_LOCAL | FOXAPI_SESSION_FRAME;   // FRAME: our heartbeat kicks the free-running pass, as the window's does
    // The plugin kit's grants too (docs 6.37): TRANSMIT for the transmit grant key, ADMIN for the retired-plugin rows and the catalogue URL.
    p.grants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS | FOXAPI_GRANT_TRANSMIT | FOXAPI_GRANT_ADMIN;
    p.clientName = "FoxSDR Slint interface";
    p.clientVersion = cascade::versionString();
    FoxSession* session = nullptr;
    if (api->open_session(handle, &p, &session) != FOXAPI_OK || session == nullptr) {
        std::fprintf(stderr, "foxsdr-slint: open_session failed\n");
        return 1;
    }
    // The two events the window asks to be told (API 0.3 8.7, 8.14): the receiver tuned off a muting plugin's preset (the "Sound is muted"
    // question), and a plugin's preset was applied (its windows open). The kit drains them once a tick.
    (void)api->subscribe(session, FOXAPI_EVENT_MASK(FOXAPI_EVENT_MUTE_TUNE_AWAY) | FOXAPI_EVENT_MASK(FOXAPI_EVENT_PRESET_APPLIED));

    // THE PLUGIN KIT'S PORT, attached on this thread after the restore and BEFORE the start (src/main.cpp: the engine replays its current
    // directive to a late attach, and a control thread already running would race it). Without the extension the kit stands on a null port
    // and the window has no plugin windows, as the ImGui window has none then.
    // A DRIVE SCRIPT'S PLUGIN STORE (core/store_fixtures.hpp), a bounded run only: FOXSDR_STORE_FIXTURES=<folder> serves https://fixtures.invalid/ from the folder
    // and fails every other address, before the engine starts and can ask for anything. A real session never reads the variable.
    bool fixtureStore = false;
    if (const char* e = std::getenv("FOXSDR_STORE_FIXTURES"); e != nullptr && e[0] != '\0' && bounded.bounded()) {
        fixtureStore = cascade::core::serveStoreFixtures(e);
        std::fprintf(stderr, "foxsdr-slint: the plugin store %s\n", fixtureStore ? "is served from a fixture folder; every other address fails" : "fixture folder is not there");
    }
    foxsdr::slintkit::PluginKit kit({api, handle, session, configPath});
    const bool kitAttached = kit.attach();
    if (!kitAttached) { std::fprintf(stderr, "foxsdr-slint: no plugin UI extension - no plugin windows in this session\n"); }

    // THE ENGINE STARTS HERE: the receiver (a real session), the usage heartbeat, the settings forced to disk once with the unclean-exit
    // marker false, the first pass, the control thread and the keeper thread. A start that fails is stopped all the same (src/main.cpp): the
    // receiver this process started is stopped, and the marker says the run ended cleanly.
    std::string why;
    if (!service.start(why)) {
        std::fprintf(stderr, "foxsdr-slint: %s\n", why.c_str());
        service.stop();
        api->close_session(session);
        return 1;
    }

    // THE HOUSEKEEPING (host_duties.hpp): the interface's half read from the table, the update check, the crash sweep armed, the sentinel
    // left at "creating the window". The close it asks for (the installer has started, the console asked) is the event loop's end.
    LiveWorld world(api, session);
    world.setDiagnosticsDir(run.diagnosticsDir);   // brief 83: the Diagnostics switch moves the log file and the sentinel only where this run may write
    world.setOwnerWindowProvider([] { return foxsdr::slintgaps::findMainWindow(); });   // the owner of the Microsoft Store's own dialogs (a Store copy)
    HostDuties duties(world, [] { slint::quit_event_loop(); });
    {
        DutyStart s;
        s.configPath = configPath;
        s.configLoaded = restored.loaded;
        s.diagnosticsDir = run.diagnosticsDir;
        s.version = cascade::versionString();
        s.frames = boot.frames;
        s.lastRunUnclean = restored.lastRunUnclean;
        s.lock = lockReportFor(lockAsked, lockAccepted, lockSentence, lockAsked ? readLockHolder(configPath) : std::string(), currentProcessId());
        duties.start(s);
    }

    // THE INTERFACE LANGUAGE, as the ImGui window applies it (gui/app_window_language.cpp applyPendingLanguage): the stored `language`
    // setting - "auto" follows the operating system, anything else is a code from resources/lang - read from the interface's half the
    // engine serves (fact.config.interface; only when there is a settings file and it loaded, otherwise AppConfig's default, "auto"),
    // FOXSDR_LANGUAGE over it for this run only (a capture and test seam, never written back), and cascade::i18n::setLanguage's answer
    // is the code in force. It is chosen BEFORE the window is created, because the start-up guard is started before that and is given its
    // one sentence in the person's language. The words of the screen are the .po files tools/slint-po.py makes from the same catalogues and
    // the Slint compiler bundles (src/slint/CMakeLists.txt), chosen below with select_bundled_translation, which Slint only allows once a
    // component exists. English is the source text and has no .po: nothing is selected for it.
    // FOXSDR_LANG_FILE (a translator's catalogue from disk) is NOT honoured: the bundle is compiled in, so a file read here could not
    // reach a single word on this window and the log line would claim a language the screen does not show.
    std::string inForce;
    {
        std::string languageSetting = "auto";
        if (!configPath.empty() && restored.loaded) {
            std::string document, error;
            cascade::core::AppConfig half;
            if (world.fact("fact.config.interface", document) && !document.empty() && cascade::core::parseInterfaceHalf(document, half, error)) {
                languageSetting = half.language;
            }
        }
        if (const char* env = std::getenv("FOXSDR_LANGUAGE"); env != nullptr && env[0] != '\0') { languageSetting = env; }
        // A CJK language is drawable only where the machine has a face for it (docs 6.62): a saved Japanese on a machine with no Japanese face is kept but not applied, as the classic window does.
        cascade::i18n::setDrawablePredicate(&foxsdr::slintfonts::languageDrawable);
        inForce = cascade::i18n::setLanguage(languageSetting);
    }

    // 0.99.121, lane SW1: THE FIRST-RUN SETUP WINDOW (src/slint/setup_win_run.hpp), shown BEFORE the main window is made: a new or half-done profile gets the whole setup, an existing profile only the
    // "Your radio is not working. Fix it now?" sheet (RK1's rules: once a day, never while a radio works). Closing it means "open FoxSDR anyway"; nothing is sent. Not in a bounded (scripted) run.
    std::unique_ptr<foxsdr::setupwin::SetupSession> rerunSetup;
    std::unique_ptr<foxsdr::setupwin::SetupSession> placeSession;   // the place entry on its own, opened by the Simple view's "Tell FoxSDR where you are" (SV1's placeOpen)
    // THE SAVED SIMPLE CHOICE, as the setup writes it (the join of SV1 and SW1): once the Simple view exists, through it (the face on screen and the saved entry change together); before that - the
    // first-run setup runs BEFORE the main window and the Simple view are made - through the same one writer of the entry (simple_view_choice.hpp) over the interface half's view3d text.
    std::function<void(bool)> simpleChoiceLive;   // set where the Simple view is made, below
    const auto setupInputs = [&] {
        foxsdr::setupwin::RunInputs ri;
        ri.api = api;
        ri.engine = handle;
        ri.session = session;
        ri.configPath = configPath;
        foxsdr::setupwin::arrivedFrom(ri, boot.handover);
        ri.createWindow = [&] {
            const foxsdr::slintguard::RendererChoice renderer(gfxMark.present);
            return SetupWindow::create();
        };
        ri.prepareWindow = [&](SetupWindow& w) {
            const foxsdr::slintfonts::Registered faces = foxsdr::slintfonts::registerForLanguage(w.window(), inForce);
            w.global<Theme>().set_cjk_family(ss(faces.family));
        };
        // SV1's saved Simple / Standard choice (store 2 of the chosen look, core/setup_look.hpp): told Simple (on) or Standard (off) by the one rule (windowmode::setMode); never told Classic.
        ri.saveViewChoice = [&](cascade::core::setup::Look look) { return foxsdr::setupwin::saveSetupViewChoice(duties, look, simpleChoiceLive); };
        return ri;
    };
    bool setupOffered = false, setupPlays = false;
    if (boot.frames < 0 && !bounded.bounded() && !configPath.empty()) {
        const foxsdr::setupwin::RunOutcome r = foxsdr::setupwin::runAtStart(setupInputs());
        setupOffered = r.firstTimeSetup;
        setupPlays = cascade::core::setup::setupLeavesARadioPlaying(r.firstTimeSetup, r.setupFinished, r.finish.playing, r.radioLeftSelected);
        if (r.backToLegacy && cascade::core::handover::preflight(cascade::core::handover::Window::Legacy).empty()) {   // a Legacy person, offered setup once, goes back to their window
            cascade::core::handover::Request back;
            back.from = cascade::core::handover::Window::New;
            back.target = cascade::core::handover::Window::Legacy;
            back.safePlugins = boot.safePlugins;
            handoverExit.set(back);
            duties.finish(); kit.release(); service.stop(); duties.closed(); api->close_session(session);   // the end of main, in its order
            return 0;
        }
        foxsdr::setupwin::askForAircraftPlugin(setupInputs(), setupWillShow);   // the setup is off the screen: the engine may write the plugin folder now
    }

    // THE START-UP GUARD, STARTED BEFORE THE WINDOW EXISTS (first_frame_guard.hpp): creating the window and drawing its first frames are where a
    // graphics driver or a program hooked into it can end this process.
    if (!bounded.skipsLoop() && foxsdr::slintguard::shouldGuard(bounded.bounded(), std::getenv(foxsdr::slintguard::kBoundedEnv), gfxMark.present) &&
        !windowStart.arm(bounded.bounded(), foxsdr::slintguard::gaveUpSentence())) {
        cascade::core::diagLogf("window: the start-up guard could not be started");
    }
    auto ui = [&] {
        const foxsdr::slintguard::RendererChoice renderer(gfxMark.present);   // the one restart draws without the graphics card
        return MainWindow::create();
    }();
    {
        const char* how = "english";
        if (inForce != "en") { how = foxsdr::slintsafe::selectBundledTranslation(inForce) ? "bundled" : "not bundled"; }
        std::fprintf(stderr, "foxsdr-slint: language %s (%s)\n", inForce.c_str(), how);
        // THE CJK FACES (docs 6.62): the system's own, chosen as the classic window chooses them, registered with this window (nothing for a language that needs none).
        const foxsdr::slintfonts::Registered faces = foxsdr::slintfonts::registerForLanguage(ui->window(), inForce);
        ui->global<Theme>().set_cjk_family(ss(faces.family));
        if (!faces.labels.empty()) { std::fprintf(stderr, "foxsdr-slint: CJK faces %s, font-family \"%s\"\n", faces.labels.c_str(), faces.family.c_str()); }
    }

    ui->set_version(ss(cascade::versionString()));
    ui->set_preview(false);   // this window boots as the host now; the property stays for a labelled beta
    ui->set_about_text(ss(aboutText(duties.about())));

    // THE UPDATE CARD'S EIGHT PROPERTIES, from the duties' model and only when it changed (a replaced list model recreates every repeater
    // item behind it). The card's two keys (below) and the tick both call this: what the duties decided is on screen the same tick.
    // THE PLUGIN KIT'S PAGES (kit_publish.hpp): the DECODE bank, the docked and torn-off pages and the "Sound is muted" question, built from
    // the kit's state after each tick and wired to it once.
    foxsdr::slintkit::KitPublisher publisher(*ui, kit);
    if (std::getenv("FOXSDR_SLINT_DECODE_DRAWER") != nullptr && bounded.bounded()) { publisher.openPluginDrawerForCapture(); }
    // slint-gaps.md items 5 and 7: the map pages' Line / Ribbon keys save mapTrailStyle in the interface half; a bounded run's FOXSDR_FILE_PICK is the answer of the BROWSE FILES key (no dialog)
    publisher.setTrailStyleSink([&duties](int style) {
        cascade::core::AppConfig half = duties.interfaceHalf();
        if (half.mapTrailStyle != style) { half.mapTrailStyle = style; (void)duties.saveInterfaceHalf(half); }
    });
    // THE MAP LIST'S COLUMNS (0.99.118): the list's Columns menu saves mapListColumns in the interface half, the key the classic window shares; the
    // layout is handed back from the half every tick (below), so what is on screen is always what was saved.
    publisher.setListColumnsSink([&duties](const std::string& text) {
        cascade::core::AppConfig half = duties.interfaceHalf();
        if (half.mapListColumns != text) { half.mapListColumns = text; (void)duties.saveInterfaceHalf(half); }
    });
    if (const char* pick = std::getenv("FOXSDR_FILE_PICK"); pick != nullptr && bounded.bounded()) { publisher.setFilePickSeam(pick); }
    publisher.setInlineFolderReads(bounded.bounded());
    // THE PLUGIN SETUP WALKTHROUGH (docs/setup-walkthrough.md): opened from a plugin's page or from Needed libraries. A bounded run checks at once and
    // opens no page and no folder (`state setup.opened` says which key asked).
    std::unique_ptr<foxsdr::slintsetup::SetupPublisher> setupGuide;
    {
        foxsdr::slintsetup::SetupPublisher::Env se;
        se.ui = &*ui;
        se.lists = [&kit]() -> const foxsdr::slintkit::KitLists& { return kit.lists(); };
        se.editSetting = [&kit](const std::string& file, const foxsdr::slintkit::SettingSpec& field, const std::string& value) { kit.editSetting(file, field, value); };
        const bool boundedRun = bounded.bounded();
        se.openUrl = [boundedRun](const std::string& url) {
            std::string why;
            return boundedRun || foxsdr::slintdesk::openAddress(url, &why);
        };
        se.openFolder = [boundedRun](const std::string& folder) {
            std::string why;
            return boundedRun || foxsdr::slintdesk::openFolder(folder, &why);
        };
        if (!boundedRun) {   // a native dialog cannot be answered by a test: a bounded run has only the FOXSDR_FILE_PICK seam
            se.pickFile = [](bool programs, const std::string& startFrom, std::string& chosen) {
                cascade::core::FilePickRequest rq;
                rq.title = cascade::i18n::tr("Choose a file");
                rq.programsName = cascade::i18n::tr("Programs (*.exe)");
                rq.allFilesName = cascade::i18n::tr("All files (*.*)");
                rq.programs = programs;
                rq.startFrom = startFrom;
                return foxsdr::slintwait::dialog([&] { return cascade::core::pickFile(rq, chosen); });
            };
        }
        se.machine = cascade::core::setup::defaultEnv();
        se.checksInline = boundedRun;
        setupGuide = std::make_unique<foxsdr::slintsetup::SetupPublisher>(std::move(se));
        setupGuide->wire();
        if (const char* pick = std::getenv("FOXSDR_FILE_PICK"); pick != nullptr && boundedRun) { setupGuide->setFilePickSeam(pick); }
        publisher.setSetupSink([&setupGuide](const std::string& file) { (void)setupGuide->open(file); });
    }
    if (const char* sd = std::getenv("FOXSDR_SLINT_SAVE_DELAY_MS"); sd != nullptr && bounded.bounded()) { publisher.setSaveDelayForTest(std::atoi(sd)); }
    publisher.wire();
    // THE PLUGIN MENUS' TWO MODES (core/plugin_menus.hpp): the saved choice, or what an empty one means (an existing profile has none: Expert); the switch saves the person's answer
    publisher.setMenus(cascade::core::effectivePluginMenus(duties.interfaceHalf().pluginMenus) == cascade::core::PluginMenus::Simple);
    publisher.setMenusSink([&duties](bool simple) {
        cascade::core::AppConfig half = duties.interfaceHalf();
        const std::string word = cascade::core::pluginMenusWord(simple ? cascade::core::PluginMenus::Simple : cascade::core::PluginMenus::Expert);
        if (half.pluginMenus != word) { half.pluginMenus = word; (void)duties.saveInterfaceHalf(half); }
    });
    // WHAT THE 3D VIEWS REMEMBER (docs 6.65): the view, camera and small choices of every globe view, in the framework's one interface-half text (view3d_prefs.hpp)
    publisher.setViewPrefsHooks([&duties] { return duties.interfaceHalf().view3d; },
                                [&duties](const std::string& text) {
                                    cascade::core::AppConfig half = duties.interfaceHalf();
                                    if (half.view3d == text) { return; }
                                    half.view3d = text;
                                    (void)duties.saveInterfaceHalf(half);
                                });
    // A bounded run's self-capture: the pages FOXSDR_SLINT_OPEN names are opened once the plugins are known, and FOXSDR_SLINT_SHOT=1 saves a
    // screenshot of the window at the last tick (the screenshot key's own path). Never set in a release; the GUI test gate's idiom.
    // FOXSDR_SLINT_STORE_PAGE=<catalogue id> (below) opens the store page on that plugin, so it names the page "store" for the kit as well.
    const char* storePageEnv = std::getenv("FOXSDR_SLINT_STORE_PAGE");
    {
        std::string openSpec;
        if (const char* e = std::getenv("FOXSDR_SLINT_OPEN")) { openSpec = e; }
        if (storePageEnv != nullptr && storePageEnv[0] != '\0' && (',' + openSpec + ',').find(",store,") == std::string::npos) { openSpec += (openSpec.empty() ? "" : ",") + std::string("store"); }
        if (!openSpec.empty()) { publisher.openFromEnv(openSpec); }
    }
    const bool shotAtEnd = std::getenv("FOXSDR_SLINT_SHOT") != nullptr;
    // THE SIGNAL BANK'S BODIES (signal_publish.hpp): the Source, Radio, Audio filters, Sinks, Transmit, Recorder and Frequency correction models, the Radio-setup
    // page and the import dialog, published from signal_logic's reads once a tick (after the kit's) and wired to the engine's ops.
    foxsdr::slintsignal::SignalPublisher signalBank(*ui, kit, api, session);
    // E39: the folded advisory is remembered in the interface half (sourceAdvisoryFolded)
    signalBank.setAdvisoryFoldStore([&duties] { return duties.interfaceHalf().sourceAdvisoryFolded; },
                                    [&duties](const std::string& sig) {
                                        cascade::core::AppConfig half = duties.interfaceHalf();
                                        if (half.sourceAdvisoryFolded != sig) { half.sourceAdvisoryFolded = sig; (void)duties.saveInterfaceHalf(half); }
                                    });
    if (std::getenv("FOXSDR_SLINT_SDRPLAY_TEST") != nullptr && bounded.bounded()) {   // slint-gaps.md item 9: the key is shown as if the driver had trouble, and a stand-in takes the place of the elevated restart (nothing is ever asked of Windows)
        signalBank.forceSdrPlayKeyForTest("SDRplayAPIService");
        signalBank.setSdrPlayLauncherForTest(nullptr);
    }
    signalBank.setBounded(bounded.bounded());   // the I/Q row's file seams (FOXSDR_FILE_PICK, FOXSDR_FILE_CLIPBOARD) exist only in a bounded run
    signalBank.wire();
    if (std::getenv("FOXSDR_SLINT_SETUP") != nullptr) { signalBank.raiseSetupForCapture(); }     // a bounded run's capture of the Radio-setup page
    if (std::getenv("FOXSDR_SLINT_IMPORT") != nullptr) { signalBank.raiseImportForCapture(); }   // ...and of the recorder's import dialog

    const auto applyUpdateCard = [&] {
        if (!duties.takeCardChange()) { return; }
        const UpdateCardModel& c = duties.card();
        std::vector<slint::SharedString> notes;
        for (const auto& n : c.notes) { notes.push_back(ss(n)); }
        ui->set_update_shown(c.shown);
        ui->set_update_headline(ss(c.headline));
        ui->set_update_critical(c.critical);
        ui->set_update_withdrawn(c.withdrawn);
        ui->set_update_notes(std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(notes)));
        ui->set_update_primary(ss(c.primary));
        ui->set_update_progress(c.progress);
        ui->set_update_note(ss(c.note));
        ui->set_update_error(ss(c.error));
    };
    // THE TEAM MESSAGE CARD (window gaps, lane 1): the first message the Seen list does not cover; Seen saves at once and brings the next
    const auto applyTeamCard = [&] {
        if (!duties.takeTeamChange()) { return; }
        const foxsdr::slinthost::TeamMessageModel& t = duties.teamMessage();
        std::vector<slint::SharedString> lines;
        for (const auto& l : t.lines) { lines.push_back(ss(l)); }
        ui->set_team_message_shown(t.shown);
        ui->set_team_message_date(ss(t.date));
        ui->set_team_message_important(t.important);
        ui->set_team_message_lines(std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(lines)));
    };

    // THE POPUP FOR A MESSAGE TO ONE RADIO (0.99.110): the matched, unseen message, oldest first; the sheet itself waits behind any other sheet (ui/main.slint modal-busy)
    const auto applyRadioMessage = [&] {
        if (!duties.takeRadioMessageChange()) { return; }
        const foxsdr::slinthost::RadioMessageModel& r = duties.radioMessage();
        ui->set_radio_message_shown(r.shown);
        ui->set_radio_message_date(ss(r.date));
        ui->set_radio_message_text(ss(r.text));
        ui->set_radio_message_radio(ss(r.radio));
    };

    // ---- host state ----
    FoxReceiverState state{}; state.structSize = sizeof(state);
    // THE MUTE KEY PRESSED OVER A PLUGIN'S HOLD (lane MU1): the Mute key is the user's own mute and still toggles it, but a plugin that holds the receiver's sound
    // is not something it can undo. The press is answered where the way out is: the status bar's note goes to the warn tone for a few seconds (ui hold-attention).
    std::chrono::steady_clock::time_point holdAttentionUntil{};
    constexpr std::chrono::seconds kHoldAttention{4};
    ListsSnapshot lists;
    std::uint64_t lastListSeq = ~0ull;
    std::uint32_t lastListRadio = 0;         // the radio the lists were last read for (screen stage S6, B1): a new selection re-reads them
    // THE RADIOS' PICTURES (radio_view.hpp, docs/multi-radio-records/screen-s1-s2.md): everything one radio's picture needs - its state, spectrum, trace, the two
    // pixel buffers, the zoom window, the signature cache of its figures - is a RadioView; `state` below stays the SELECTED radio's state, read once a tick for the
    // strip, the panels and the banks. Slots are made on first use; with one radio only slot 0 exists and the window is today's.
    RadioSet radios;
    const auto selected = [&]() -> RadioView& { return radios.selectedView(); };
    // THE RADIO WORKSPACE (docs/multi-radio-records/screen-s3.md, stage S3): the radios the engine has, the layout and the page, the selection, the panes' rows in the model of ui/workspace.slint. With ONE radio
    // (today's engine) nothing here shows: layout One is the receiver view as it was. The engine's multi-radio stage is not in this tree: see the SEAM notes below.
    Workspace workspace(radios);
    foxsdr::slintworkspace::WorkspacePublisher workspacePublisher(*ui);
    // THE STRIP, THE AUDIO MIX, THE CARD (docs/multi-radio-records/screen-s4.md, stage S4): what the engine says about each radio (fact.radio.<n>.*, read with the radios), the host's own record of the solo
    // radio (the engine publishes no read-back of it), the engine's last refusal to an add (shown unchanged), and the question before a running radio is removed.
    foxsdr::slintworkspace::DeckPublisher deckPublisher(*ui);
    std::array<RadioFacts, kMaxRadios> radioFacts{};
    int soloRadio = 0;                       // the radio heard alone, 0 = nobody: read back from the engine's fact.radio.solo (screen stage S6, B4), so it is true after a restart and when another client changes it
    long soloAskedTick = 0;
    bool soloPending = false;                // a SOLO was asked and not yet answered: the fact is not trusted until the engine has answered
    std::string addNote;
    std::array<std::string, kMaxRadios> radioDecoder;   // what each radio's pane chip says: the first decoder FED on that radio (read_radio_list, screen stage S6)
    std::string restoreText;                 // fact.radio.restore: the saved radios whose device was missing at start, one "Radio n: ..." line each
    std::function<void(int)> addSheetCapture;   // FOXSDR_SLINT_ADD_SHEET=1 (a bounded run: the clip sweep reaches the card in any language, whose key labels are translated): opens the sheet, then asks for the sound card
    std::string lastAddAnswer;               // "<status>:<message>" of the newest RADIO_ADD answer (a bounded run reads it: workspace.lastadd)
    bool addOpen = false, addSwitchLayout = false;
    int removeConfirm = 0;
    std::uint64_t addTicket = 0, lastTicket = 0;
    std::vector<DeviceRow> deviceRows;
    std::array<FoxReceiverState, kMaxRadios> deckStates{};
    std::array<bool, kMaxRadios> deckHave{};
    std::vector<int> chipRadios;               // the radio of each status chip the deck put in front of today's (a click on the chip selects it)
    // STAGE S5 (docs/multi-radio-records/screen-s5.md): Link tuning (linked radios move together and keep their gaps), what the screen remembers of the workspace (the saved layout, in the 3D views' interface-half
    // setting), a bounded run's tuning ranges (the product cannot ask a device for its range) and the note Start together leaves for the record (the time between the radios' first frames, measured in a bounded run).
    LinkGroup linkGroup;
    WorkspaceMemory wsMemory;
    // LANE S1 (docs/multi-radio-records/screen-s1.md): the user's layouts, each radio's store of levels for the waterfall export and its export job, the persistence trace's decay, the names a "+N" tab lists
    foxsdr::slintlayouts::LayoutBook layoutBook;
    std::string layoutNote;
    bool layoutNoteBad = false;
    int layoutRenaming = -1;
    std::array<foxsdr::slintexport::SpectrumStore, kMaxRadios> spectrumStores;
    int exportLengthIdx = 1, exportFormatIdx = 0;
    std::string exportNote, exportContextSig;
    bool exportNoteBad = false;
    cascade::core::DiskJob<foxsdr::slintexport::Outcome> exportJob{"Waterfall export"};
    std::string exportTypedPath;                  // what was typed when the last export was asked (for the sentence about it)
    std::string exportLastPath;                   // the file the last export wrote (a bounded run's drive reads it back: export.fileinfo, export.peakoffset)
    int persistenceDecayIdx = 1;                  // 0 fast, 1 medium, 2 slow
    std::vector<std::pair<std::string, double>> markTabItems;   // the names the open "+N" menu lists
    int markTabRadio = 0;                         // the radio that tab belongs to (1-based; 0 = layout One's selected radio)
    int testMarks = 0;
    bool testMarksDashed = true;
    if (const char* e = std::getenv("FOXSDR_SLINT_TEST_MARKS"); e != nullptr && bounded.bounded()) { testMarks = std::clamp(std::atoi(e), 0, 512); }
    if (const char* e = std::getenv("FOXSDR_SLINT_TEST_MARKS_DASHED"); e != nullptr && bounded.bounded()) { testMarksDashed = std::atoi(e) != 0; }
    std::array<LinkRange, kMaxRadios> testRanges{};
    long wsSaveSince = -1;
    std::string noteText, dropNote, helpUrlOverride;   // the transient note under the counter; the last drop's verdict; a bounded run's help address
    int dropsTaken = 0, dropsRefused = 0, helpOpened = 0, dropEventsRefused = 0;
    std::function<void(const std::string&)> handleDrop;
    bool dropInstalled = false;
    struct DropStep { int tick = 0; std::string path; bool done = false; };
    std::vector<DropStep> dropSeam;   // FOXSDR_SLINT_DROP=<tick>:<path>[;<tick>:<path>...] (a bounded run): the drop handler is called directly, a real drag cannot be scripted
    if (const char* d = std::getenv("FOXSDR_SLINT_DROP"); d != nullptr && bounded.bounded()) {
        std::string all = d;
        std::size_t at = 0;
        while (at < all.size()) {
            std::size_t end = all.find(';', at);
            if (end == std::string::npos) { end = all.size(); }
            const std::string piece = all.substr(at, end - at);
            const std::size_t colon = piece.find(':');
            if (colon != std::string::npos && colon > 0) { dropSeam.push_back({std::atoi(piece.substr(0, colon).c_str()), piece.substr(colon + 1), false}); }
            at = end + 1;
        }
    }
    const char* const helpTest = bounded.bounded() ? std::getenv("FOXSDR_SLINT_HELP_TEST") : nullptr;   // =<tick>: the app menu's Help entry is activated at that tick (a popup's rows are not reachable by label)
    // the counter menu's Copy and Paste frequency use the OS clipboard; a bounded run keeps its own, so the desk's clipboard is neither read nor changed
    std::string fakeClip;
    const bool fakeClipOn = bounded.bounded();
    const auto clipSet = [&](const std::string& t) { if (fakeClipOn) { fakeClip = t; } else { (void)foxsdr::slintgaps::setClipboardText(t); } };
    const auto clipGet = [&]() { return fakeClipOn ? fakeClip : foxsdr::slintgaps::clipboardText(); };
    std::vector<std::pair<int, int>> menuSeam;   // FOXSDR_SLINT_MENU=<tick>:<id>[;...] (a bounded run): a menu entry is activated through the menu's own callback
    if (const char* m = bounded.bounded() ? std::getenv("FOXSDR_SLINT_MENU") : nullptr; m != nullptr) {
        std::string all = m;
        std::size_t at = 0;
        while (at < all.size()) {
            std::size_t end = all.find(';', at);
            if (end == std::string::npos) { end = all.size(); }
            const std::string piece = all.substr(at, end - at);
            const std::size_t colon = piece.find(':');
            if (colon != std::string::npos && colon > 0) { menuSeam.emplace_back(std::atoi(piece.substr(0, colon).c_str()), std::atoi(piece.substr(colon + 1).c_str())); }
            at = end + 1;
        }
    }
    const bool helpSeam = helpTest != nullptr;
    const int helpAtTick = helpTest != nullptr ? std::atoi(helpTest) : 0;   // a bounded run does not open a browser: the address is kept for the script
    long lockSeen = 0;          // slint-gaps.md item 3: the lock's refusal count last seen, and the tick of the last refusal (the note under the counter)
    int noteTick = -1000;
    std::string togetherNote = "no start together";
    // TEST ONLY (workspace_testseam.hpp): a BOUNDED run's FOXSDR_SLINT_TEST_RADIOS=<2..8> makes radios 2 to N from made-up answers, so the drive harness can show, drive and shoot the panes before stage 4
    // has live radios. Never in a session: the gate is the bounded run, and no control reaches it.
    std::unique_ptr<SeamRadios> seam;
    if (const int n = testRadiosFromEnv(std::getenv("FOXSDR_SLINT_TEST_RADIOS"), bounded.bounded()); n > 0) {
        seam = std::make_unique<SeamRadios>(n);
        std::fprintf(stderr, "foxsdr-slint: TEST SEAM: %d radios, radios 2 to %d are made up (FOXSDR_SLINT_TEST_RADIOS)\n", n, n);
    }
    FoxReceiverState realState{}; realState.structSize = sizeof(realState);   // the engine's own read_state, before the seam puts a made-up radio's in `state`
    std::array<int, kMaxRadios> paneTicks{};                                   // per slot: how many ticks its pictures were read and painted (the drive script's read-back)
    std::array<std::pair<float, float>, kMaxRadios> paneHover;                 // per slot: the pointer over its spectrum or waterfall, fractions; -1 when not over it
    for (auto& h : paneHover) { h = {-1.f, -1.f}; }
    int lastShownLayout = -1, lastSelectedSlot = -1;
    std::unique_ptr<PaneGestures> paneGestures;                                // the panes' gestures (workspace_logic.hpp), wired below
    std::string paneGainOfSelected;                                            // the strip's gain figure, for the selected radio's pane
    int traceMode = 1;                        // 0 normal 1 peak hold 2 average
    double averageLengthS = 1.0;
    // LANE B (docs/multi-radio-records/screen-b.md): the spectrum and waterfall choices of the Display body (SpectrumLook), the window's like the trace mode
    int paletteIdx = 0, speedIdx = 0, stampMode = 0, traceShape = 0, peakIdx = 0, zoomIdx = 0;   // colour map, line speed, stamps (0 age, 1 UTC, 2 local), trace shape, peak labels (0 off, 1 = 3, 2 = 5, 3 = 8)
    bool lookSnr = false, lookPower = false, lookTrack = false, lookHistory = false, lookRefShown = true, lookCompact = false, railWasFolded = false;
    std::string lookStatus, lookHistoryPath, lookZoomSig;
    bool rangeManual = false;
    bool bandPlanOn = true;
    double tuneStepHz = kDefaultTuneStepHz;   // Ctrl+Up/Down and the Tune step picker (10 kHz, as the key table's text says)
    bool showNudges = true;
    bool lastSwitches = true;   // the saved counterSwitches last applied to showNudges
    int askedCounter = 1;       // the saved counterScale (1 or 2) as asked; Theme.counter-scale is what the strip can hold of it
    std::uint32_t lastRibbonRgba = 0;   // the colour of the first band of the last ribbon built (a drive script reads it: gaps.ribboncolour)
    bool haveRibbon = false;
    // WHAT THE SCREEN REMEMBERS (screenlook_logic.hpp; a tester, 0.99.117: "my settings are lost"): the trace mode, the Display body's waterfall and trace choices, the band zoom and the
    // Tune step come back from the interface's half of the settings, and so does the RANGE switch (waterfallRangeMode, the setting the classic window shares). keepScreenChoices writes
    // them, and every gesture that changes one calls it.
    std::string zoomPick;                            // the Band zoom pick as it is kept: what it names, not its place in the list
    foxsdr::slintscreen::ZoomRestore zoomRestore;    // puts it back once there is a spectrum and the list offers it
    std::string netKindPick;                         // (lane UB1) the type picked under "Network radios" on the SYSTEM page
    {
        const cascade::core::AppConfig& half = duties.interfaceHalf();
        foxsdr::slintscreen::ScreenChoices start;
        start.traceMode = traceMode;
        start.tuneStepHz = tuneStepHz;
        const foxsdr::slintscreen::ScreenChoices c = foxsdr::slintscreen::parseScreenChoices(half.screenLook, start);
        traceMode = c.traceMode; paletteIdx = c.palette; speedIdx = c.speed; stampMode = c.stamps; traceShape = c.shape; peakIdx = c.peaks; tuneStepHz = c.tuneStepHz; zoomPick = c.zoom;
        netKindPick = c.netKind;
        zoomRestore.arm(zoomPick);
        rangeManual = half.waterfallRangeMode == "manual";
    }
    const auto keepScreenChoices = [&] {
        cascade::core::AppConfig half = duties.interfaceHalf();
        const std::string text = foxsdr::slintscreen::screenChoicesText({traceMode, paletteIdx, speedIdx, stampMode, traceShape, peakIdx, tuneStepHz, zoomPick, netKindPick});
        const std::string range = rangeManual ? "manual" : "auto";
        if (half.screenLook == text && half.waterfallRangeMode == range) { return; }
        half.screenLook = text;
        half.waterfallRangeMode = range;
        (void)duties.saveInterfaceHalf(half);
    };
    if (const char* e = std::getenv("FOXSDR_SLINT_TUNE_STEP"); e != nullptr && bounded.bounded()) { const double v = std::atof(e); if (v >= 1.0 && v <= 1.0e7) { tuneStepHz = v; } }   // a bounded run only: the Link scripts keep their 12.5 kHz arithmetic
    Face face = Face::Plain;
    bool followBandPlan = true;                // the engine's switch (fact.bandPlan.followMode), read when the lists move
    // (THE PICTURE FOLLOWS A RETUNE THAT LEAVES IT, core/view_follow.hpp, 2026-11-09: the radio's lastTunedHz and lastBandDragTick are its RadioView's.)
    int tickNo = 0;
    // FI4, SOUND IN UNDER 30 SECONDS (core/first_sound.hpp): on a NEW profile with a radio, find it, open it, tune the strongest FM station and play it. Decided once, at
    // the second tick, from what the engine says then. A bounded run does it only with FOXSDR_FIRST_SOUND=1; FOXSDR_FIRST_SOUND=0 switches it off in any run.
    // FOXSDR_FAKE_FIRST_SOUND_LINE=playing|none (bounded runs only) shows one of its two lines where the result's line is shown, so a drive can see it without a radio.
    std::unique_ptr<cascade::core::firstsound::FirstSoundHost> firstSound;
    std::unique_ptr<foxsdr::slintkit::LiveTable> firstSoundTable;
    bool firstSoundDecided = false;
    int bankIndex = 0;
    if (const char* bankEnv = std::getenv("FOXSDR_SLINT_BANK")) { bankIndex = std::clamp(std::atoi(bankEnv), 0, 4); }   // a bounded run's self-capture: the bank to show
    // SIGNAL's Source, Radio and Sinks rows open (Audio filters and Recorder closed), as the ImGui window; TOOLS' Bookmarks, Scanner and Airband (rows 2, 3, 4); EXTEND's Web access and CAT (the contract: both open); SYSTEM's Display and Key bindings (the LOGICAL rows of
    // the contract: 0 Display ... 5 Key bindings ... 9 About - the rail's positions differ only while the Beta tester row is hidden)
    std::map<int, std::set<int>> openSections{{0, {1, 2, 4}}, {2, {2, 3, 4}}, {3, {0, 1}}, {4, {0, 5}}};
    // A bounded run's self-capture: FOXSDR_SLINT_SECTIONS=<bank>:<i,j,k>[;<bank>:<i,j,k>] sets the open rows of a bank (next to FOXSDR_SLINT_BANK).
    if (const char* sectionsEnv = std::getenv("FOXSDR_SLINT_SECTIONS")) {
        std::string spec = sectionsEnv;
        std::size_t at = 0;
        while (at < spec.size()) {
            std::size_t end = spec.find(';', at);
            if (end == std::string::npos) { end = spec.size(); }
            const std::string part = spec.substr(at, end - at);
            const std::size_t colon = part.find(':');
            if (colon != std::string::npos) {
                const int bank = std::clamp(std::atoi(part.substr(0, colon).c_str()), 0, 4);
                std::set<int> rows;
                std::size_t p = colon + 1;
                while (p <= part.size()) {
                    std::size_t comma = part.find(',', p);
                    if (comma == std::string::npos) { comma = part.size(); }
                    const std::string num = part.substr(p, comma - p);
                    if (!num.empty()) { rows.insert(std::atoi(num.c_str())); }
                    p = comma + 1;
                }
                openSections[bank] = rows;
            }
            at = end + 1;
        }
    }
    MenuKind menuKind = MenuKind::None;
    std::unique_ptr<foxsdr::slintchannels::ChannelsPublisher> channelsp;   // lane CH1: the "Channels" control (made below, once the window's pieces exist)
    double menuHz = 0; int menuMarkerNear = -1;
    OutputRate outputRate;
    std::string simpleTrouble;     // ...and the chosen radio's own, for the Simple view (lane SV2)
    auto simpleSource = foxsdr::simpleview::SourceKind::Radio;   // ...and whether it is a real radio at all (lane SV2)
    std::string dropSentence;      // the "samples are being dropped" sentence of the first radio that has an episode ("" none): core/drop_warning.hpp, fact.radio.<n>.dropNote (lane KM1)
    std::string standInSentence;   // the receiver's error line while the signal generator stands in for a radio that did not open ("" otherwise): hw-findings item 4; read a few times a second
    std::string faultSentence;   // (lane HL1) a stopped HPSDR stream's sentence, for the status bar
    std::vector<std::string> muteKeyLines;   // the saved key bindings the MUTE lamp's key last read its key's name from
    std::string muteKeyName;
    bool muteKeyRead = false;
    double hoverX = -1, hoverY = -1;
    std::vector<PaletteAction> paletteActions;
    foxsdr::slintfind::Reveal findReveal(ui);   // where the last search row led
    std::string statusLineBand;
    Signatures sigs;

    // THE SYSTEM BANK'S BODIES (system_publish.hpp): Display, Language & country, Updates, Serial ports, Key bindings, Diagnostics, Usage reporting, Beta tester and the
    // two report pages, published from system_logic's reads over the interface half the duties hold (once a tick, after the signal bank's) and wired to the effects
    // system_logic names. A bounded run sends and opens nothing.
    std::unique_ptr<foxsdr::slintgaps1::Publisher> gaps1;         // window gaps lane 1 (made below, once the window's pieces exist; the SYSTEM bank's tester link reaches it)
    foxsdr::slintsystem::SystemPublisher::Hooks systemHooks;
    systemHooks.updateCardChanged = [&] { applyUpdateCard(); };
    systemHooks.rangeManual = [&] { rangeManual = true; ui->set_range_manual(true); };
    systemHooks.testerLink = [&](const std::string& appToken) { if (gaps1) { gaps1->linkRequested(appToken); } };   // a pasted tester link: "Link this FoxSDR?"
    // LANE X, WG2-1492: the tester usage recorder (tester_host.hpp). It records only while a tester code is set; nothing is sent from here.
    foxsdr::slinttester::TesterDuty testerDuty;
    std::uint64_t testerWebSeen = 0, testerCatSeen = 0;
    const auto monoSeconds = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    foxsdr::slintsystem::SystemPublisher systemBank(*ui, kit, duties, world, api, session, bounded.bounded(), systemHooks);
    systemBank.setTesterPreviewSource([&]() -> std::pair<std::string, int> { return {testerDuty.previewJson(monoSeconds(), std::time(nullptr)), 0}; });
    systemBank.setLastRunUnclean(restored.lastRunUnclean);
    systemBank.wire();
    for (const int row : openSections[4]) { systemBank.sectionOpened(row); }   // a section that starts open asks for what it shows (the Serial ports scan)
    // A bounded run's self-captures (never set in a release): the Language dropdown picks <code> at tick 60 (the whole path, re-published in that language), and
    // FOXSDR_SLINT_REPORT opens the bug page ("feature" or "0" opens the feature request page instead).
    std::string languageChangeCapture;
    if (const char* e = std::getenv("FOXSDR_SLINT_LANGUAGE_CHANGE"); e != nullptr && e[0] != '\0') { languageChangeCapture = e; }
    if (const char* e = std::getenv("FOXSDR_SLINT_REPORT"); e != nullptr && e[0] != '\0') {
        systemBank.raiseReportForCapture((std::string(e) == "feature" || std::string(e) == "0") ? 0 : 1);
    }
    int captureTicks = 0;

    // THE TOOLS BANK'S BODIES (tools_publish.hpp): the Radar fold's position offers, Bookmarks, Scanner, Airband and the Markers sheet, published from tools_logic's reads
    // (once a tick, after the system bank's, whose GPS row the Radar fold shows) and wired to the effects tools_logic names. The Bookmarks Import key with an empty box
    // opens the SIGNAL bank's import dialog. A bounded run writes no clipboard and opens no folder. FOXSDR_SLINT_MARKERS=1 opens the Markers sheet for a capture.
    // THE SCOPE MODES (scope_publish.hpp, docs 6.57): the DEMOD SCOPE window and the radar scope, opened by the TOOLS rows' keys (the hooks below) and published once a tick.
    // FOXSDR_SLINT_DEMOD_SCOPE=<signal 0-4> opens the demod window on that input for a bounded run's capture.
    foxsdr::slintscope::ScopePublisher scopeBank(*ui, kit, api, session, duties, bounded.bounded());
    scopeBank.wire();
    if (const char* e = std::getenv("FOXSDR_SLINT_DEMOD_SCOPE"); e != nullptr && bounded.bounded()) { scopeBank.openDemodForCapture(e[0] >= '0' && e[0] <= '4' ? e[0] - '0' : -1); }
    // THE 3D VIEWS (view3d_publish.hpp, docs 6.64): the receiver's waterfall as a surface; the views of the other pages are published here too as they land
    foxsdr::slintview3d::View3DPublisher view3dBank(*ui, duties, bounded.bounded(), kit);
    view3dBank.wire();
    view3dBank.setRadarPickHook([&](const std::string& id) { scopeBank.selectContact(id); });   // a click on an aircraft in the 3D airspace (row 3042)
    foxsdr::slinttools::ToolsPublisher::Hooks toolsHooks;
    toolsHooks.demodScopeClicked = [&] { scopeBank.toggleDemod(); };
    toolsHooks.radarScopeClicked = [&] { scopeBank.toggleRadar(); };
    toolsHooks.selectedRadio = [&] { return static_cast<std::uint32_t>(radios.selected) + 1u; };   // the Airband section: is its monitor on the selected radio (AB1, 0.99.121)
    toolsHooks.clipboard = clipSet;   // the Markers window's "Copy markers to clipboard" (a bounded run keeps the text in its stand-in: `state clip`)
    toolsHooks.openImportDialog = [&](const std::string& preset) { signalBank.openImportForPreset(preset); };
    // the two spectrum options are the interface half's (docs 6.52): read at start, saved on each tick of a box, read again every tick by the spectrum's marks
    toolsHooks.onSpectrum = duties.interfaceHalf().bookmarkMarkers;
    toolsHooks.stackNames = duties.interfaceHalf().bookmarkStackNames;
    toolsHooks.saveBookmarkOptions = [&duties](bool onSpectrum, bool stackNames) {
        cascade::core::AppConfig half = duties.interfaceHalf();
        half.bookmarkMarkers = onSpectrum;
        half.bookmarkStackNames = stackNames;
        (void)duties.saveInterfaceHalf(half);
    };
    foxsdr::slinttools::ToolsPublisher toolsBank(*ui, kit, api, session, bounded.bounded(), toolsHooks);
    toolsBank.wire();
    signalBank.setPresetImport([&](const std::string& path, const std::string& preset) { toolsBank.importIntoPreset(path, preset); });   // the import dialog opened for an Airband preset (docs 6.61)
    if (std::getenv("FOXSDR_SLINT_MARKERS") != nullptr) { toolsBank.openMarkers(); }
    // A bounded run's self-capture of the gestures that touch nothing but the window (never set in a release): at tick 60 the Bookmarks search is typed, the Radar fold's
    // position boxes are filled (the Set RX here key is NOT pressed) and the Airband code, frequency and name boxes are typed - the whole path of a gesture: callback,
    // Effect, local state, forced re-read, model, repeater.
    const bool toolsProbe = std::getenv("FOXSDR_SLINT_TOOLS_PROBE") != nullptr;
    // A bounded run's self-capture of a RETUNE WHILE ZOOMED (never set in a release; src/slint/tests/drive_retune_run.cpp reads it):
    // FOXSDR_SLINT_RETUNE_PROBE="<notches>;<MHz>[;off]" zooms the picture <notches> notches about its middle at tick 40, unticks the Radio
    // body's "Follow the band plan's mode when retuning" at tick 50 when "off" is given (the checkbox's own callback), and types <MHz> into
    // the counter at tick 60 (the counter's whole typed path). The bounded run's summary line then says where the picture, the tune and the
    // mode ended - the tester's complaint of 2026-11-09 (the picture left on the old band, the mode not following) made measurable.
    std::string retuneProbe;
    if (const char* e = std::getenv("FOXSDR_SLINT_RETUNE_PROBE"); e != nullptr && e[0] != '\0') { retuneProbe = e; }
    int retuneProbeTicks = 0;
    const auto retuneProbeField = [&](std::size_t i) -> std::string {
        std::size_t start = 0;
        for (std::size_t k = 0; k < i; ++k) {
            const std::size_t sep = retuneProbe.find(';', start);
            if (sep == std::string::npos) { return std::string(); }
            start = sep + 1;
        }
        const std::size_t end = retuneProbe.find(';', start);
        return retuneProbe.substr(start, end == std::string::npos ? std::string::npos : end - start);
    };
    int toolsProbeTicks = 0;
    // a section that starts open asks for what it shows: the Radar fold's GPS row needs the Serial ports scan
    if (openSections[2].count(1) > 0) { systemBank.sectionOpened(4); }

    // THE EXTEND BANK'S BODIES AND THE PLUGIN STORE PAGE (extend_publish.hpp): Web access and CAT control, and the store's model handed to the kit's page of kind 9 (the DECODE
    // bank's "Plugin store" row opens it), published from extend_logic's reads once a tick - BEFORE the kit's publish, so the page is built from this tick's model - and wired
    // to the effects extend_logic names. A bounded run sends nothing (the first-open catalogue read, the pictures, the keys' commands are kept and said once by op).
    // FOXSDR_SLINT_STORE_PAGE=<catalogue id> opens the page on that plugin once the catalogue lists it (the page only: nothing is asked of the network).
    foxsdr::slintextend::ExtendPublisher extendBank(*ui, kit, publisher, api, session, bounded.bounded());
    extendBank.wire();
    // PLUGINS' NOTICES (docs/PLUGIN-API.md "Notices"): one sheet when Install or Update is pressed, a "Notices" heading on each plugin's page, and the search
    // box's rows. The store's presses and a retired module's UPDATE go past it; it reads and answers through the kit's local port.
    foxsdr::slintnotices::NoticesPublisher notices(*ui, kit);
    notices.wire();
    notices.setPlanSource([&extendBank] { return extendBank.noticePlan(); });
    // THE NEWEST VERSION ON A PRESS: a press asks for the catalogue again first, and its sheet is built from what that read made.
    notices.setListSource([&extendBank] { return extendBank.listState(); }, [&extendBank] { return extendBank.askForCatalogue(); });
    extendBank.setNotices(&notices);
    publisher.setNotices(&notices);
    if (fixtureStore) { extendBank.allowFixtureStore(); }
    if (storePageEnv != nullptr && storePageEnv[0] != '\0') { extendBank.openStorePageForCapture(storePageEnv); }
    if (const char* e = std::getenv("FOXSDR_SLINT_STORE_LOCAL"); e != nullptr && e[0] != '\0') { extendBank.useLocalCatalogueForCapture(e); }
    // FOXSDR_SLINT_EXTEND_PROBE=<file>;<file>... also runs each file through the store's picture decode (the worker, its words and the strip's mapping)
    if (const char* e = std::getenv("FOXSDR_SLINT_EXTEND_PROBE"); e != nullptr && std::strchr(e, '.') != nullptr) {
        std::vector<std::string> files;
        std::string rest = e;
        while (!rest.empty()) {
            const std::size_t semi = rest.find(';');
            const std::string one = rest.substr(0, semi);
            rest = semi == std::string::npos ? std::string() : rest.substr(semi + 1);
            if (!one.empty()) { files.push_back(one); }
        }
        extendBank.probePictures(files);
    }
    // A bounded run's self-capture of the gestures that touch nothing but the window (never set in a release): at tick 60 the web port and user boxes are typed, the store's
    // search is typed and its SITES fold opened with an address in the field - the callback, the Effect, the draft, the forced re-read, the model, the repeater. Nothing
    // is sent (no key that sends is pressed, and a bounded run would not send it).
    const bool extendProbe = std::getenv("FOXSDR_SLINT_EXTEND_PROBE") != nullptr;
    int extendProbeTicks = 0;

    // THE PATCH PAGE (patch_publish.hpp): the band, the canvas and the inspector of view 1 and the Patch presets page of kind 10, published from patch_logic's reads (once a tick,
    // BEFORE the kit's publish, so the presets page is built from this tick's model) and wired to the calls patch_logic names. The page's commands (the draft's graph, the
    // view-shown flag) go through the kit's submit; a bounded run sends only those two (the rest are logged by op and not sent). FOXSDR_SLINT_VIEW=patch starts on the patch view;
    // FOXSDR_SLINT_OPEN=patch-presets (the kit's openFromEnv) opens the presets page; FOXSDR_SLINT_PATCH_PROBE=1 runs the scripted pointer pass of a bounded run (patch_publish.cpp).
    foxsdr::slintpatch::PatchPublisher patchBank(*ui, kit, publisher, duties, api, session, bounded.bounded());
    patchBank.wire();
    // THE TRANSMIT PAGE (transmit_publish.hpp): page kind 11 of the kit, opened by the Transmit row's switch; its key is the engine's hold, re-asserted by this object's tick.
    foxsdr::slinttransmit::TransmitPublisher transmitBank(*ui, publisher, duties, api, session, bounded.bounded());
    transmitBank.wire();
    if (const char* e = std::getenv("FOXSDR_SLINT_VIEW"); e != nullptr && lower(e) == "patch") { ui->set_view_index(1); }
    patchBank.setViewShown(ui->get_view_index() == 1);   // the engine starts out believing "showing": the first tick offers the truth
    if (std::getenv("FOXSDR_SLINT_PATCH_PROBE") != nullptr) { patchBank.enableProbe(); }

    // ---- commands: every key becomes one submit() ----
    // `radio` is the radio's number (slot + 1) a pane's gesture aims at; 0 = the selected radio, the engine's focus (FoxCommand.target, radio_view.hpp aimAt).
    const auto submit = [&](FoxCommand c, std::uint32_t radio = 0) {
        c.structSize = sizeof(c);
        // TEST SEAM: a command aimed at (or, for the strip, following the selection to) a made-up radio changes ITS state; the engine has no such radio
        if (seam) {
            const int slot = radio != 0 ? static_cast<int>(radio) - 1 : radios.selected;
            if (seam->fake(slot)) {
                if (foxsdr::slintgaps::FrequencyLock::instance().refuses(c, radio)) { lastTicket = 0; return; }
                if (seam->apply(slot, c, realState)) { return; }
            }
        }
        aimAt(c, radio);
        FoxSubmitResult r{}; r.structSize = sizeof(r);
        const int32_t rc = api->submit(session, &c, 1, &r);
        lastTicket = rc < 0 ? 0 : r.ticket;
        if (rc < 0) { std::fprintf(stderr, "foxsdr-slint: submit op 0x%04x refused by the call: %d\n", c.op, rc); }
        else if (r.status == FOXAPI_BUSY) { std::fprintf(stderr, "foxsdr-slint: submit op 0x%04x: the session's queue is full\n", c.op); }
    };
    const auto op = [&](std::uint32_t code) { FoxCommand c{}; c.op = code; return c; };
    // SCREEN LANE C (docs/multi-radio-records/screen-c.md): the scanner block, the memories, the quick memories, the delta lock, the clock and the two sheets
    const std::string laneCDir = configPath.empty() ? std::string() : std::filesystem::path(configPath).parent_path().string();
    foxsdr::slintlanec::LaneCPublisher::Env laneCEnv;
    laneCEnv.ui = &*ui;
    laneCEnv.api = api;
    laneCEnv.session = session;
    laneCEnv.storePath = laneCDir.empty() ? std::string() : (std::filesystem::path(laneCDir) / "lanec.json").string();
    laneCEnv.scanLogPath = laneCDir.empty() ? std::string() : (std::filesystem::path(laneCDir) / "scan-log.csv").string();
    laneCEnv.bounded = bounded.bounded();
    laneCEnv.submit = [&](const FoxCommand& c, std::uint32_t radio) { submit(c, radio); };
    laneCEnv.submitLong = [&](const FoxCommand& cin, std::uint32_t radio, const std::string& longText) {   // engine lane E1: a text longer than the command slot
        FoxCommand c = cin;
        c.structSize = sizeof(c);
        aimAt(c, radio);
        FoxSubmitResult r{};
        r.structSize = sizeof(r);
        if (!FOXAPI_HAS(api, submit_text) || api->submit_text(session, &c, longText.data(), static_cast<uint32_t>(longText.size()), &r) < 0) { cascade::core::diagLogf("scanner: the engine did not take the memories' thresholds"); }
    };
    laneCEnv.nowMs = [] { return static_cast<double>(nowMs()); };
    laneCEnv.unixNow = [] { return static_cast<std::int64_t>(std::time(nullptr)); };
    laneCEnv.openIq = [&](const std::string& path) { signalBank.openDroppedRecording(path); };
    laneCEnv.recorderDir = [&] { std::string d; foxsdr::slintkit::LiveTable t(api, session); if (!t.fact("fact.recorder.dir", d)) { d.clear(); } return d; };
    laneCEnv.selectedRadio = [&] { return workspace.selectedRadio(); };
    foxsdr::slintlanec::LaneCPublisher laneC(std::move(laneCEnv));
    const bool laneCOff = bounded.bounded() && std::getenv("FOXSDR_SLINT_LANEC_OFF") != nullptr;
    laneC.wire();
    // SCREEN LANE K (docs/multi-radio-records/screen-k.md): constructed further down, once the skin and the radios exist; the menus and the tick reach it through this pointer
    std::unique_ptr<foxsdr::slintlanek::LaneKPublisher> laneKp;
    std::unique_ptr<foxsdr::slintlanel::LaneLPublisher> laneLp;   // screen lane L
    std::unique_ptr<foxsdr::slintnetradio::NetRadioSetupPublisher> netRadioSetup;   // lane F2 of 0.99.118: the setup screen of a radio found on the local network
    std::unique_ptr<foxsdr::slintlanem::LaneMPublisher> laneMp;   // screen lane M
    std::unique_ptr<foxsdr::slints1::S1Publisher> laneS1p;        // screen lane S1 (wave 8)
    std::unique_ptr<foxsdr::slints2::LaneS2Publisher> laneS2p;    // screen lane S2
    cascade::core::DiskJob<foxsdr::slintexport::Outcome> autosaveJob{"Waterfall autosave"};   // screen lane S2: the picture the autosave writes (the export key keeps its own job)
    std::unique_ptr<foxsdr::slints4b::S4bPublisher> s4bp;           // screen lane S4b
    std::unique_ptr<foxsdr::slints4::S4Publisher> s4p;            // screen lane S4
    std::unique_ptr<foxsdr::slints5::S5Publisher> s5p;            // screen lane S5
    std::unique_ptr<foxsdr::slintknobs::KnobHost> knobHost;       // lane X, G5-16: the controllers (declared before the publisher that points at it)
    std::unique_ptr<foxsdr::slinttour::TourPublisher> tourp;   // the first-launch tour
    std::unique_ptr<foxsdr::slintlanex::LaneXPublisher> laneXp;   // lane X: the help sheet, the speed test
    std::array<int, 5> helpLastRow{-1, -1, -1, -1, -1};            // lane X: the section last clicked in each bank (the help opens at its topic)
    std::function<std::string(const std::string&, std::string&)> sysMenuState;   // window gaps lane 1: `state sysmenu.<asks|items>`
    std::pair<std::uint32_t, double> lastScannerState{0u, 0.0};   // screen lane S4: the selected radio's scanner state and the frequency it is on (set once a tick)
    std::unique_ptr<foxsdr::slintlanes3::LaneS3Publisher> laneS3p;   // screen lane S3
    foxsdr::slintlanes3::PlayState lastPlayState;   // screen lane S3: the selected radio's file and recorder state (set once a tick)
    double lastFilePositionSec = 0.0;   // screen lane M: the selected radio's position in the file it plays (set once a tick)
    double lastZoomSelected = 0.0;   // the span the last dragged selection zoomed to (state lk.zoomspan)
    const bool laneKOff = bounded.bounded() && std::getenv("FOXSDR_SLINT_LANEK_OFF") != nullptr;
    const bool laneS2Off = bounded.bounded() && std::getenv("FOXSDR_SLINT_S2_OFF") != nullptr;   // screen lane S2 left out (a bounded run only: the frame-cost comparison)
    // WINDOW GAPS LANE 1: a bounded run's "Sound is muted" question (FOXSDR_SLINT_MUTE_QUESTION=<name>;<key>), asked of a made-up plugin; never in a real session
    if (const char* mq = std::getenv("FOXSDR_SLINT_MUTE_QUESTION"); mq != nullptr && bounded.bounded()) {
        const std::string spec(mq);
        const std::size_t semi = spec.find(';');
        publisher.forceMuteQuestion(spec.substr(0, semi), semi == std::string::npos ? spec : spec.substr(semi + 1));
    }
    publisher.setClipboardSink([&](const std::string& t) { clipSet(t); });   // W16c: the Decoder output page's Copy key (clipSet is the window's clipboard, or the bounded run's stand-in)
    // THE ENGINE AS THE WORKSPACE SEES IT (workspace_logic.hpp EngineReads): the facts fact.radio.count and fact.radio.<n>.state, and RADIO_FOCUS. With the test seam they are answered from the made-up radios.
    // SEAM FOR ENGINE STAGE 4: nothing else changes when stage 4 is merged: the facts name the radios it opens and RADIO_FOCUS moves the session's focus for real.
    const EngineReads engineReads{
        [&](const char* name, std::string& out) -> int {
            if (seam) {
                const std::string n = name;
                if (n == "fact.radio.count") { out = std::to_string(seam->count()); return static_cast<int>(out.size()); }
                for (int r = 1; r <= seam->count(); ++r) { if (n == "fact.radio." + std::to_string(r) + ".state") { out = "running"; return static_cast<int>(out.size()); } }
                return -1;
            }
            // DRIVE FIXES 4, item 7: the buffer was 64 bytes, so an engine sentence longer than 63 characters was cut ("rtl_tcp server at 127.0.0.1:9 did not open: could not reach the" on a pane's notice).
            // The engine's text slot is FOXAPI_TEXT_CHARS (256); the sentence is read whole, and the call reports the full length as it always did.
            char buf[FOXAPI_TEXT_CHARS * 2] = {};
            const int32_t n = api->get_setting(session, name, buf, sizeof(buf));
            if (n < 0) { return n; }
            out.assign(buf, static_cast<std::size_t>(std::max<int32_t>(0, std::min<int32_t>(n, static_cast<int32_t>(sizeof(buf)) - 1))));
            return n;
        },
        [&](std::uint32_t radio) -> int32_t {
            if (seam) { return seam->focus(radio); }
            FoxCommand c{}; c.structSize = sizeof(c); c.op = FOXAPI_OP_RADIO_FOCUS; c.ival[0] = static_cast<std::int64_t>(radio);
            FoxSubmitResult r{}; r.structSize = sizeof(r);
            const int32_t rc = api->submit(session, &c, 1, &r);
            return rc < 0 ? rc : r.status;
        }};
    // THE RADIOS THAT EXIST, from the engine's facts. A slot that has emptied loses its picture; a selected radio that has gone hands the selection to the lowest one that is left AND the session's
    // focus follows (the engine keeps a removed radio's number as the session's focus and answers NO_DEVICE until it is told another).
    const auto refreshRadios = [&] {
        const std::uint32_t before = workspace.mask();
        const int selBefore = radios.selected;
        workspace.readFacts(engineReads);
        const std::uint32_t after = workspace.mask();
        for (int s = 0; s < kMaxRadios; ++s) { radioFacts[static_cast<std::size_t>(s)] = ((after >> s) & 1u) != 0u ? readRadioFacts(engineReads, s + 1) : RadioFacts{}; }
        { std::string v; restoreText.clear(); if (engineReads.fact("fact.radio.restore", v) >= 0) { restoreText = v; } }
        for (int s = 0; s < kMaxRadios; ++s) {   // each pane's decoder chip: the first decoder fed ON THAT RADIO (the selected radio's list is not every radio's)
            radioDecoder[static_cast<std::size_t>(s)].clear();
            if (((after >> s) & 1u) == 0u || (seam && seam->fake(s))) { continue; }
            for (std::uint32_t i = 0; i < 256; ++i) {
                FoxListItem it{}; it.structSize = sizeof(it);
                const int32_t n = readListFor(api, session, static_cast<std::uint32_t>(s) + 1u, FOXAPI_LIST_DECODERS, i, &it);
                if (n <= static_cast<int32_t>(i)) { break; }
                if ((it.flags & FOXAPI_ITEM_FED) != 0u) { radioDecoder[static_cast<std::size_t>(s)] = it.name; break; }
            }
        }
        if (soloPending && tickNo > soloAskedTick + 45) { soloPending = false; }   // an answer that never came must not blind the read-back for good
        if (!soloPending) {   // THE SOLO READ-BACK (fact.radio.solo): true after a restart and when another client changes it; an engine without the fact leaves the host's own record
            std::string v;
            if (engineReads.fact("fact.radio.solo", v) >= 0) { soloRadio = soloFromFact(v, after); }
        }
        if (soloRadio != 0 && ((after >> (soloRadio - 1)) & 1u) == 0u) { soloRadio = 0; }   // the engine clears the solo of a radio that goes
        for (int s = 0; s < kMaxRadios; ++s) {
            if (((before >> s) & 1u) != 0u && ((after >> s) & 1u) == 0u) {
                radios.reset(s);
                spectrumStores[static_cast<std::size_t>(s)].clear();
                paneTicks[static_cast<std::size_t>(s)] = 0;
                paneHover[static_cast<std::size_t>(s)] = {-1.f, -1.f};
            }
        }
        if (radios.selected != selBefore) { (void)engineReads.focus(static_cast<std::uint32_t>(radios.selected) + 1u); }
    };
    // The engine's answer to the card's RADIO_ADD: a refusal is kept and shown as the engine worded it (it names every holder; nothing here rewords it); an add that was taken closes the sheet,
    // refreshes the radios at once and, for the first radio beside the first, turns the layout from One to Side by side. Any answer to a removal refreshes the radios too.
    const auto deckOnAnswer = [&](const FoxCommandResult& r) {
        if (r.op == FOXAPI_OP_RADIO_ADD) { lastAddAnswer = std::to_string(r.status) + ":" + r.message; }   // every add's answer, for `state workspace.lastadd`
        if (r.op == FOXAPI_OP_RADIO_ADD && addTicket != 0 && r.ticket == addTicket) {
            addTicket = 0;
            const AddOutcome outcome = addOutcome(r.status, r.message);
            if (outcome.accepted) {
                addNote.clear();
                addOpen = false;
                refreshRadios();
                if (addSwitchLayout && workspace.radioCount() > 1) { workspace.setLayout(kLayoutTwo); }
                addSwitchLayout = false;
            } else {
                addNote = outcome.note;   // the engine's words, unchanged
                addSwitchLayout = false;
            }
        } else if (r.op == FOXAPI_OP_RADIO_REMOVE || r.op == FOXAPI_OP_RADIO_ADD || r.op == FOXAPI_OP_RADIO_AUDIO || r.op == FOXAPI_OP_RADIO_SOLO) {
            if (r.op == FOXAPI_OP_RADIO_SOLO) { soloPending = false; }
            refreshRadios();
            if (r.op == FOXAPI_OP_RADIO_REMOVE && r.status == FOXAPI_OK && wsMemory.userSelected(workspace.selectedRadio(), workspace.page())) { wsSaveSince = static_cast<long>(tickNo); }
        }
    };
    // Selecting a radio is the session's focus (design 3.2): the engine is asked, and the window's selection follows when it says yes.
    // (a selection the USER made is part of the saved layout; one the engine forced - a radio went away - is not: workspace_prefs.hpp)
    const auto selectRadio = [&](int radio) {
        if (workspace.select(radio, engineReads)) { if (wsMemory.userSelected(workspace.selectedRadio(), workspace.page())) { wsSaveSince = static_cast<long>(tickNo); } }
    };
    // (`from`: FOXAPP_TUNE_FROM_* when the figure was typed or a bookmark's name clicked, for the radio report of a tune refused as out of range; 0 says nothing)
    const auto setFrequency = [&](double hz, int from = 0) { FoxCommand c = op(FOXAPI_OP_SET_FREQUENCY); c.num[0] = hz; if (from != 0) { c.ival[1] = from; } submit(c); };
    const auto stepTune = [&](int dir, double step) { FoxCommand c = op(FOXAPI_OP_STEP_TUNE); c.ival[0] = dir; c.num[0] = step; submit(c); };
    const auto setMode = [&](std::uint32_t demod) { FoxCommand c = op(FOXAPI_OP_SET_MODE); c.ival[0] = static_cast<int64_t>(demod); submit(c); };
    const auto setVolume = [&](double v) { FoxCommand c = op(FOXAPI_OP_SET_VOLUME); c.num[0] = std::clamp(v, 0.0, 1.0); submit(c); };
    const auto setSquelch = [&](double db) { FoxCommand c = op(FOXAPI_OP_SET_SQUELCH); c.num[0] = db; submit(c); };
    const auto setDisplayRange = [&](double lo, double hi) { FoxCommand c = op(FOXAPI_OP_SET_DISPLAY_RANGE); c.num[0] = lo; c.num[1] = hi; submit(c); };

    // THE SIMPLE VIEW (simple_view_publish.hpp, 0.99.121, lane SV1): another face on this same engine and these same plugins. Its keys send what the Standard view's keys send (the acts below), the saved choice
    // is a raw entry of the view3d text, and the FM look it offers again is the first run's own (core/first_sound_host.hpp), started with the same four functions.
    std::unique_ptr<foxsdr::simpleview::SimpleViewPublisher> simpleBank;   // (made below; the hooks that reach it run only after it exists)
    // SIMPLE'S SQUELCH IS OPEN (0.99.122; simple_squelch.hpp): Simple has no squelch control, so while it plays a station of its Radio page the radio's squelch is opened,
    // and leaving Simple gives back what was there unless somebody has set it since.
    foxsdr::simplesquelch::Keeper simpleSquelch;
    bool simpleStationPicked = false;
    const auto simpleSquelchSend = [&](const std::vector<foxsdr::simplesquelch::Send>& list) {
        using W = foxsdr::simplesquelch::What;
        for (const auto& s : list) {
            FoxCommand c = op(s.what == W::Threshold ? FOXAPI_OP_SET_SQUELCH : FOXAPP_OP_SET_SQUELCH_AUTO);
            if (s.what == W::Threshold) { c.num[0] = s.db; } else { c.ival[0] = s.what == W::AutoOn ? 1 : 0; }
            submit(c, static_cast<std::uint32_t>(s.radio));
        }
    };
    const auto simpleSquelchAutoOn = [&] { std::string v; return world.fact("fact.squelch.auto", v) && v == "1"; };
    const auto simpleSquelchGiveBack = [&] {
        if (!simpleSquelch.holds()) { return; }
        simpleSquelchSend(simpleSquelch.leave([&](int r) -> std::optional<foxsdr::simplesquelch::Now> {
            if (r == radios.selected + 1) { return foxsdr::simplesquelch::Now{state.squelchDb, simpleSquelchAutoOn()}; }
            FoxReceiverState st{}; st.structSize = sizeof(st);
            if (!FOXAPI_HAS(api, read_radio_state) || api->read_radio_state(session, static_cast<std::uint32_t>(r), &st) < 0) { return std::nullopt; }
            return foxsdr::simplesquelch::Now{st.squelchDb, false};
        }));
    };
    // The radio the four per-radio lists (gains, antennas, sample rates, decoders) are read for: the SELECTED one - asked for by number, not by where the session's focus is. A made-up radio of the test
    // seam has no lists of its own in the engine, so it reads the focus (as before).
    const auto listRadioNow = [&]() -> std::uint32_t { return (seam && seam->fake(radios.selected)) ? 0u : static_cast<std::uint32_t>(radios.selected) + 1u; };
    foxsdr::simpleview::Hooks simpleHooks;
    simpleHooks.band = cascade::core::firstsound::fmBandFor(cascade::core::firstsound::systemCountry());
    simpleHooks.radioTrouble = [&] { return simpleTrouble; };
    simpleHooks.source = [&] { return simpleSource; };
    simpleHooks.setupRadio = [&] { ui->invoke_menu_activated(612); };   // "Run the first-time setup again": it opens at the radio page
    simpleHooks.act = [&](const std::vector<foxsdr::simpleview::Act>& acts) {
        using K = foxsdr::simpleview::ActKind;
        for (const foxsdr::simpleview::Act& a : acts) {
            if (a.kind != K::Volume && a.kind != K::SetBandwidth && !(a.kind == K::Run && a.value == 0.0)) { simpleStationPicked = true; }   // a station, a band or Play
            switch (a.kind) {
                case K::Run: { FoxCommand c = op(FOXAPI_OP_RUN); c.ival[0] = a.value != 0.0 ? 1 : 0; submit(c); break; }
                case K::SetMode: setMode(static_cast<std::uint32_t>(a.value)); break;
                case K::SetCentre: { FoxCommand c = op(FOXAPI_OP_SET_CENTRE); c.num[0] = a.value; submit(c); break; }
                case K::Tune: setFrequency(a.value); break;
                case K::Volume: setVolume(a.value); break;
                case K::SetBandwidth: { FoxCommand c = op(FOXAPI_OP_SET_BANDWIDTH); c.num[0] = a.value; submit(c); break; }
            }
        }
    };
    // THE GAIN ROW (job SG1, simple_gain.hpp): the chosen radio's stage as the Standard view's gain dial reads it
    simpleHooks.gain = [&]() -> std::optional<foxsdr::simplegain::Dev> {
        if ((state.flags & FOXAPI_RX_DEVICE_OPEN) == 0u || !lists.haveGain) { return std::nullopt; }
        std::vector<foxsdr::simplegain::Stage> stages;
        for (std::uint32_t i = 0; i < 16u; ++i) {
            FoxListItem it{}; it.structSize = sizeof(it);
            if (readListFor(api, session, listRadioNow(), FOXAPI_LIST_GAINS, i, &it) <= 0) { break; }
            stages.push_back({it.name, it.value[0], it.value[1], it.value[2], it.value[3]});
        }
        const int at = foxsdr::simplegain::stageFor(stages, state.centreHz);
        if (at < 0) { return std::nullopt; }
        const foxsdr::simplegain::Stage& s = stages[static_cast<std::size_t>(at)];
        return foxsdr::simplegain::Dev{static_cast<int>(radios.selected) + 1, s.name, s.lo, s.hi, s.step, s.db,
                                       (state.flags & FOXAPI_RX_AGC_SUPPORTED) != 0u, (state.flags & FOXAPI_RX_DEVICE_AGC) != 0u};
    };
    // NOT the Standard view's gain write: this one is never saved as the radio's own gain, so a gain a Simple page asked for cannot outlive the page
    simpleHooks.gainSend = [&](const std::vector<foxsdr::simplegain::Send>& sends) {
        for (const foxsdr::simplegain::Send& s : sends) {
            FoxCommand c = op(s.isAuto ? FOXAPI_OP_SET_DEVICE_AGC : FOXAPP_OP_SET_GAIN_NO_READBACK);
            if (s.isAuto) { c.ival[0] = s.on ? 1 : 0; }
            else { std::snprintf(c.text, sizeof(c.text), "%s", s.stage.c_str()); c.num[0] = s.db; }
            submit(c, static_cast<std::uint32_t>(s.radio));
        }
    };
    simpleHooks.quietPage = [&](const std::string& key) { FoxCommand c = op(FOXAPP_OP_QUIET_PAGE_PLUGIN); std::snprintf(c.text, sizeof(c.text), "%s", key.c_str()); submit(c); };
    simpleHooks.loadText = [&duties] { return duties.interfaceHalf().view3d; };
    simpleHooks.saveText = [&duties](const std::string& text) {
        cascade::core::AppConfig half = duties.interfaceHalf();
        if (half.view3d == text) { return; }
        half.view3d = text;
        (void)duties.saveInterfaceHalf(half);
    };
    simpleHooks.loadMemory = [&duties] { return duties.interfaceHalf().simpleMemory; };
    simpleHooks.saveMemory = [&duties](const std::string& text) {
        cascade::core::AppConfig half = duties.interfaceHalf();
        if (half.simpleMemory == text) { return; }
        half.simpleMemory = text;
        (void)duties.saveInterfaceHalf(half);
    };
    simpleHooks.spectrum = [&](std::uint64_t since, FoxSpectrumInfo& info, float* bins, std::uint32_t cap) { return api->read_spectrum(session, since, &info, bins, cap); };
    simpleHooks.lookAgain = [&] {
        if (!firstSoundTable) { return; }   // the first run's look has not been set up yet (the window's first two ticks)
        cascade::core::firstsound::FirstSoundHost::Io io;
        io.readList = [t = firstSoundTable.get()](std::uint32_t list, std::uint32_t index, FoxListItem* out) { return t->readList(list, index, out); };
        io.fact = [t = firstSoundTable.get()](const std::string& key, std::string& out) { return t->fact(key, out); };
        io.submit = [&](const FoxCommand& c) { submit(c); };
        io.spectrum = [&](std::uint64_t since, FoxSpectrumInfo& info, float* bins, std::uint32_t cap) { return api->read_spectrum(session, since, &info, bins, cap); };
        firstSound = std::make_unique<cascade::core::firstsound::FirstSoundHost>(std::move(io), cascade::core::firstsound::fmBandFor(cascade::core::firstsound::systemCountry()));
        firstSound->lookAgain();   // with the radio that is open (0.99.121 ended at once when one was, so no sweep ever ran)
    };
    simpleHooks.looking = [&] { return firstSound && !firstSound->finished(); };
    simpleHooks.lookNote = [&] { return firstSound ? firstSound->refusal() : std::string(); };
    // "Tell FoxSDR where you are": the setup's own country-and-town entry, on its own (setup_win_run.hpp openPlaceEntry; non-modal, held here while it is up). Only when no window could be made does
    // it fall back to the Standard view's Radar fold (TOOLS), where the receiver's position is entered by hand, so the key never does nothing.
    simpleHooks.placeOpen = [&] {
        if (placeSession && placeSession->active()) { return; }
        placeSession = foxsdr::setupwin::openPlaceEntry(setupInputs(), [](bool) {});
        if (!placeSession) { simpleBank->setSimple(false); bankIndex = 2; ui->set_bank_index(2); }
    };
    // on AM the station keys, Previous / Next and the big figure follow the stations the waterfall marks (the page is made below)
    foxsdr::swf::Publisher<::SimpleWaterfallModel, ::SwfMark, ::SwfTick>* swfForKeys = nullptr;
    simpleHooks.bandList = [&] {
        foxsdr::simpleview::BandList list;
        if (swfForKeys == nullptr || !swfForKeys->onAm()) { return list; }
        list.am = true;
        for (const foxsdr::swf::Known& k : swfForKeys->amStations()) { list.stations.push_back({k.hz, k.name}); }
        return list;
    };
    simpleBank = std::make_unique<foxsdr::simpleview::SimpleViewPublisher>(*ui, publisher, kit, std::move(simpleHooks));
    simpleChoiceLive = [&](bool simple) { simpleBank->setSimple(simple); };
    simpleBank->wire();
    // 0.99.122: WHAT LIES BEHIND THE SIMPLE VIEW (simple_around.hpp). A menu entry, a layout or a search row whose page is drawn in the Standard view is SHOWN there: the Standard view comes
    // up with a key in the title bar that goes back. It is a visit, not a choice: the saved entry stays Simple, so the next start is Simple.
    bool simpleVisit = false;
    const auto visitStandard = [&] {
        if (!simpleBank->simple()) { return; }
        const std::string kept = duties.interfaceHalf().view3d;
        simpleBank->setSimple(false);
        cascade::core::AppConfig half = duties.interfaceHalf();
        half.view3d = kept;
        (void)duties.saveInterfaceHalf(half);
        simpleVisit = true;
        ui->set_simple_visit_label(ss(std::string("< ") + cascade::i18n::tr("Simple view")));
        ui->set_simple_visit_tip(ss(cascade::i18n::tr("Show only what a beginner needs")));
        ui->set_simple_visit(true);
    };
    const auto endVisit = [&] { simpleVisit = false; ui->set_simple_visit(false); };
    ui->on_simple_visit_ended([&] { simpleBank->setSimple(true); endVisit(); });

    // THE SIMPLE VIEW'S WATERFALL (0.99.122, lane WF1; simple_waterfall_publish.hpp): the picture under the station keys. It reads and draws only while the Simple view's Radio face is up, and
    // every key of it is one of the engine's own commands. Its stations are found by the Simple view's own rule, from the same frames.
    foxsdr::simpleview::StationList swfStations(cascade::core::firstsound::fmBandFor(cascade::core::firstsound::systemCountry()));
    foxsdr::swf::Hooks swfHooks;
    swfHooks.region = foxsdr::swf::regionFor(cascade::core::firstsound::systemCountry());
    swfHooks.shown = [&] { const auto& g = ui->global<::SimpleView>(); return g.get_active() && g.get_face() == 0 && (std::string_view(g.get_radio_note()).empty() || std::string_view(g.get_sound_stop_label()).empty()); };
    swfHooks.act = [&](const std::vector<foxsdr::swf::Act>& acts) {
        using K = foxsdr::swf::ActKind;
        for (const foxsdr::swf::Act& a : acts) {
            switch (a.kind) {
                case K::SetMode: setMode(static_cast<std::uint32_t>(a.value)); break;
                // the band's own filter, not one the user set by hand: the mode's remembered width is left alone
                case K::SetBandwidth: { FoxCommand c = op(FOXAPI_OP_SET_BANDWIDTH); c.num[0] = a.value; c.ival[0] = FOXAPP_BANDWIDTH_RECALLED; submit(c); break; }
                case K::SetCentre: { FoxCommand c = op(FOXAPI_OP_SET_CENTRE); c.num[0] = a.value; submit(c); break; }
                case K::SetOffset: { FoxCommand c = op(FOXAPI_OP_SET_VFO_OFFSET); c.num[0] = a.value; submit(c); break; }
            }
        }
    };
    swfHooks.fact = [&](const std::string& key, std::string& value) { return engineReads.fact(key.c_str(), value) >= 0; };
    swfHooks.spectrum = [&](std::uint64_t since, FoxSpectrumInfo& info, float* bins, std::uint32_t cap) { return api->read_spectrum(session, since, &info, bins, cap); };
    swfHooks.radio = [&] { return static_cast<int>(radios.selected) + 1; };
    swfHooks.now = monoSeconds;
    swfHooks.bookmarks = [&] {
        std::vector<foxsdr::swf::Known> out;
        out.reserve(lists.bookmarks.size());
        for (const auto& b : lists.bookmarks) { out.push_back({b.hz, 0.0, b.name, true}); }
        return out;
    };
    swfHooks.feedStations = [&](const float* bins, std::size_t n, double centreHz, double spanHz) { swfStations.addFrame(bins, n, centreHz, spanHz); };
    swfHooks.stations = [&] {
        std::vector<foxsdr::swf::Known> out;
        for (const auto& s : swfStations.listed()) { out.push_back({s.hz, s.snrDb, std::string(), false}); }
        return out;
    };
    swfHooks.clearStations = [&] { swfStations.clear(); };
    swfHooks.source = [&] { return static_cast<int>(simpleSource); };
    swfHooks.realStations = [&] { return foxsdr::simpleview::sourceFace(simpleSource).stations; };
    swfHooks.loadMemory = [&duties] { return foxsdr::slintview3d::ViewPrefs::parse(duties.interfaceHalf().view3d).raw(foxsdr::slintview3d::kRawSimpleWaterfall); };
    swfHooks.saveMemory = [&duties](const std::string& text) {
        cascade::core::AppConfig half = duties.interfaceHalf();
        foxsdr::slintview3d::ViewPrefs prefs = foxsdr::slintview3d::ViewPrefs::parse(half.view3d);
        prefs.setRaw(foxsdr::slintview3d::kRawSimpleWaterfall, text);
        const std::string next = prefs.serialize();
        if (next == half.view3d) { return; }
        half.view3d = next;
        (void)duties.saveInterfaceHalf(half);
    };
    foxsdr::swf::Publisher<::SimpleWaterfallModel, ::SwfMark, ::SwfTick> swfPage(ui->global<::SimpleWaterfallModel>(), std::move(swfHooks));
    swfPage.wire();
    swfForKeys = &swfPage;   // (and from here the Simple view's station keys follow the picture's band)
    if (const char* sv = std::getenv("FOXSDR_SLINT_SIMPLE"); sv != nullptr && bounded.bounded()) { simpleBank->setSimple(std::string(sv) != "0"); }   // a bounded run's self-capture (scratch profile only; never set in a release)

    // ---- the view window and its fractions ----
    // (the selected radio's picture; a pane's gestures call the same methods on the pane's own RadioView)
    const auto currentView = [&]() -> ViewWindow { return selected().currentView(); };
    const auto frac = [&](double hz) { return selected().frac(hz); };
    const auto hzAtFrac = [&](double f) { return selected().hzAtFrac(f); };
    const auto dbAtFrac = [&](double f) -> double { return selected().dbAtFrac(f); };
    const auto zoomView = [&](double factor, double aboutFrac) { selected().zoom(factor, aboutFrac); };
    // a marker at `hz`, from the waterfall's right-click entry and from the Markers sheet's key alike (an earlier one within two pixels is the engine's to answer)
    const auto dropMarkerAt = [&](double hz) {
        FoxCommand c = op(FOXAPP_OP_MARKER_DROP);
        c.num[0] = hz;
        c.num[1] = selected().plot.w > 0 ? 2.0 * currentView().spanHz / selected().plot.w : 0.0;
        submit(c);
    };

    // ---- the RANGE switch ----
    // Manual puts the user's own floor and ceiling back in force (the pair the Display body's sliders set, kept in the file whichever is in force); Automatic puts the standard window
    // (-110 to 0 dB) in force and leaves that pair alone. Either way the switch is remembered.
    const auto chooseRange = [&](bool manual) {
        if (manual && !rangeManual) { setDisplayRange(duties.interfaceHalf().dbMin, duties.interfaceHalf().dbMax); }
        if (!manual) { setDisplayRange(-110, 0); }
        rangeManual = manual;
        ui->set_range_manual(manual);
        keepScreenChoices();
    };
    ui->set_range_manual(rangeManual);
    ui->set_trace_mode(traceMode);
    // AT THE START the engine holds the file's pair. Manual: that is what is wanted. Automatic: the standard window goes into force, and the interface's half is handed over once, so that
    // the engine's next save keeps the user's pair rather than writing the window in force over it.
    if (!rangeManual) {
        const cascade::core::AppConfig half = duties.interfaceHalf();
        if (half.dbMin != -110.0f || half.dbMax != 0.0f) {
            setDisplayRange(-110, 0);
            (void)duties.saveInterfaceHalf(half);
        }
    }

    // ---- the lists, re-read when listSeq moves ----
    const auto readList = [&](std::uint32_t list, const std::function<void(const FoxListItem&)>& each) {
        for (std::uint32_t i = 0; i < 4096; ++i) {
            FoxListItem it{}; it.structSize = sizeof(it);
            const int32_t n = readListFor(api, session, listRadioNow(), list, i, &it);   // the SELECTED radio's gains, antennas, rates and decoders (screen stage S6, B1)
            if (n <= static_cast<int32_t>(i)) { break; }   // read_list answers HOW MANY there are and fills `it` only for index < that count
            each(it);
        }
    };
    const auto refreshLists = [&] {
        ListsSnapshot l;
        readList(FOXAPI_LIST_GAINS, [&](const FoxListItem& it) { if (!l.haveGain) { l.haveGain = true; l.gainStage = it.name; l.gainUnit = it.detail; l.gainMin = it.value[0]; l.gainMax = it.value[1]; l.gainStep = it.value[2]; } });
        readList(FOXAPI_LIST_ANTENNAS, [&](const FoxListItem& it) { ++l.antennaCount; if (it.flags & FOXAPI_ITEM_ACTIVE) { l.antenna = it.name; } });
        readList(FOXAPI_LIST_CONVERTERS, [&](const FoxListItem& it) { if ((it.flags & FOXAPI_ITEM_ACTIVE) && it.value[0] != 0) { l.converter = true; l.converterName = it.name; l.converterLoHz = it.value[1]; } });
        readList(FOXAPI_LIST_BAND_PLAN, [&](const FoxListItem& it) { l.bands.push_back({it.name, it.value[0], it.value[1], it.detail, static_cast<std::uint32_t>(it.value[2])}); });
        readList(FOXAPI_LIST_MARKERS, [&](const FoxListItem& it) {
            // screen lane M, row 21: the credit a plugin owes its data source, fact.plugin.marker.credit.<n> with n the mark's place in the list from 1
            std::string credit;
            {
                char cb[96] = {};
                const std::string key = "fact.plugin.marker.credit." + std::to_string(l.marks.size() + 1);
                const int32_t cn = api->get_setting(session, key.c_str(), cb, sizeof(cb));
                if (cn > 0) { credit.assign(cb, static_cast<std::size_t>(std::min<int32_t>(cn, 95))); }
            }
            l.marks.push_back({it.name, it.value[0], it.value[1], static_cast<std::uint32_t>(it.value[2]), (it.flags & FOXAPI_ITEM_SPAN) != 0, (it.flags & FOXAPI_ITEM_DASHED) != 0, (it.flags & FOXAPI_ITEM_SPECTRUM_ONLY) != 0, std::string(it.detail), credit});
        });
        // TEST ONLY (a bounded run's FOXSDR_SLINT_TEST_MARKS=<n>): n made-up marks fed BELOW the plugin ABI (which caps a plugin at 64), spread over the selected radio's band with crowds, so the names' declutter
        // and its cost can be shown at 64 and 256 marks without a plugin that sets them
        if (testMarks > 0) {
            std::uint32_t seed = 20261111u;
            const auto next = [&] { seed = seed * 1664525u + 1013904223u; return static_cast<double>(seed >> 8) / 16777216.0; };
            const double span = state.sampleRateHz > 0 ? state.sampleRateHz : 2.0e6, lo = state.centreHz - span / 2.0;
            for (int i = 0; i < testMarks; ++i) {
                const double crowd = (i % 3 == 0) ? 0.25 + 0.02 * next() : next();   // a third of them crowd one place, so the stacking and the "+N" tab have something to do
                char name[24];
                std::snprintf(name, sizeof(name), "STN%03d %s", i, (i % 4 == 0) ? "Eng" : "Fr");
                l.marks.push_back({name, lo + crowd * span, 0.0, 0xffc864ffu, false, testMarksDashed && (i % 5) == 0, false, "made up"});   // (one in five dashed, as a plugin may: FOXSDR_SLINT_TEST_MARKS_DASHED=0 draws none dashed)
            }
        }
        readList(FOXAPI_LIST_BOOKMARKS, [&](const FoxListItem& it) { l.bookmarks.push_back({it.id, it.name, it.value[0], (it.flags & FOXAPI_ITEM_FAVOURITE) != 0}); });
        readList(FOXAPI_LIST_FREQ_MARKERS, [&](const FoxListItem& it) { l.markers.push_back({it.id, it.name, it.value[0]}); });
        readList(FOXAPI_LIST_DECODERS, [&](const FoxListItem& it) { if (it.flags & FOXAPI_ITEM_FED) { l.decodersFed.push_back(it.name); } });
        readList(FOXAPI_LIST_MUTE_CAUSES, [&](const FoxListItem& it) { l.muteCauses.push_back(it.detail[0] != '\0' ? it.detail : it.name); });   // the MODULE FILE (detail): FOXAPP_OP_DECODER_STOP names a plugin by it, not by its display name - until lane MU2 the key sent the name and a holder that was not also starved was never stopped (-9, "no plugin with that name")
        readList(FOXAPI_LIST_PLUGINS, [&](const FoxListItem& it) { ++l.fittedPlugins; l.pluginNames.push_back(it.name); });
        readList(FOXAPI_LIST_SERVERS, [&](const FoxListItem& it) {
            if (it.id == 1) { l.webPort = static_cast<int>(it.value[0]); l.webListening = (it.flags & FOXAPI_ITEM_ACTIVE) != 0; if (it.flags & FOXAPI_ITEM_FAULT) { l.webRefused = it.detail; } }
            if (it.id == 2) { l.catPort = static_cast<int>(it.value[0]); l.catListening = (it.flags & FOXAPI_ITEM_ACTIVE) != 0; }
        });
        readList(FOXAPI_LIST_RECORDINGS, [&](const FoxListItem& it) {
            if (!(it.flags & FOXAPI_ITEM_ACTIVE)) { return; }
            l.recording = true;
            const int kind = static_cast<int>(it.value[0]);
            const std::string what = kind == 1 ? "IQ" : kind == 2 ? "AUDIO" : "PATCH";
            l.recorderValue = l.recorderValue.empty() ? what : (l.recorderValue == what ? what : "IQ + AUDIO");
            if (it.flags & FOXAPI_ITEM_FULL) { l.recorderValue = "FULL"; }
            if (it.flags & FOXAPI_ITEM_STALLED) { l.recorderValue = "STALLED"; }
            const int secs = static_cast<int>(it.value[3]);
            l.recorderDetail = fmt("%d", secs / 60) + ":" + fmt("%02d", secs % 60) + " elapsed \xC2\xB7 " + fmt("%.1f MB written", it.value[1] / 1e6);
        });
        lists = std::move(l);
    };

    // ---- the sections panel: five banks of rows from the table's state ----
    const auto sectionsFor = [&](int bank) {
        std::vector<SectionRow> rows;
        const auto add = [&](int i, const char* name, std::string chip, ChipTone tone) {
            // The SIGNAL bank's chips are the host's own (signal_logic: the Source chip, the filters count, the sink state, the recorder, the ppm): the signal publisher
            // reads them with the models; the fallbacks below stand until its first read.
            if (bank == 0) {
                const auto face = signalBank.face(i);
                if (face.valid) { chip = face.chip; tone = face.tone; }
            }
            // The TOOLS bank's chips are the host's too (tools_logic: the scope tap word, OFF, the bookmark count, SCAN / IDLE, LISTEN / IDLE).
            if (bank == 2) {
                const auto face = toolsBank.face(i);
                if (face.valid) { chip = face.chip; tone = face.tone; }
            }
            // The EXTEND bank's too (extend_logic: Web access ON / FAIL / OFF, CAT FAIL / OFF / "N CLI" / ON - the ImGui rail rows' own words).
            if (bank == 3) {
                const auto face = extendBank.face(i);
                if (face.valid) { chip = face.chip; tone = face.tone; }
            }
            rows.push_back({ss(cascade::i18n::tr(name)), ss(chip), tone, openSections[bank].count(i) > 0, LampState::Off, false});
        };
        const bool running = (state.flags & FOXAPI_RX_RUNNING) != 0;
        switch (bank) {
            case 0:
                add(0, FOX_TR_NOOP("Patch"), (state.flags & FOXAPI_RX_PATCH_RUNNING) ? cascade::i18n::tr("PATCH RUNNING") : cascade::i18n::tr("RECEIVER VIEW"), (state.flags & FOXAPI_RX_PATCH_RUNNING) ? ChipTone::Warn : ChipTone::Neutral);
                add(1, FOX_TR_NOOP("Source"), (state.flags & FOXAPI_RX_DEVICE_OPEN) ? lower(state.deviceName).find("rtl") != std::string::npos ? "RTL-SDR" : "OPEN" : "GENERATOR", (state.flags & FOXAPI_RX_DEVICE_OPEN) ? ChipTone::Good : ChipTone::Neutral);
                add(2, FOX_TR_NOOP("Radio"), modeName(state.demodMode), ChipTone::Warn);
                add(3, FOX_TR_NOOP("Audio filters"), (state.flags & (FOXAPI_RX_NR | FOXAPI_RX_NOTCH | FOXAPI_RX_AUTO_NOTCH)) ? "ON" : "OFF", (state.flags & (FOXAPI_RX_NR | FOXAPI_RX_NOTCH | FOXAPI_RX_AUTO_NOTCH)) ? ChipTone::Good : ChipTone::Neutral);
                add(4, FOX_TR_NOOP("Sinks"), (state.flags & FOXAPI_RX_SINK_OPEN) ? "OPEN" : "CLOSED", (state.flags & FOXAPI_RX_SINK_OPEN) ? ChipTone::Good : ChipTone::Neutral);
                add(5, FOX_TR_NOOP("Transmit"), (state.flags & FOXAPI_RX_TX_AVAILABLE) ? ((state.flags & FOXAPI_RX_TX_KEYED) ? "ON AIR" : "READY") : "NO TX", (state.flags & FOXAPI_RX_TX_KEYED) ? ChipTone::Err : (state.flags & FOXAPI_RX_TX_AVAILABLE) ? ChipTone::Good : ChipTone::Neutral);
                add(6, FOX_TR_NOOP("Recorder"), lists.recording ? "REC" : "OFF", lists.recording ? ChipTone::Err : ChipTone::Neutral);
                add(7, FOX_TR_NOOP("Frequency correction"), "--", ChipTone::Neutral);   // the chip is the signal publisher's (the ppm model's: OFF, ON or PPM +1.5)
                break;
            case 1:
                add(0, FOX_TR_NOOP("Plugin store"), "--", ChipTone::Neutral);
                add(1, FOX_TR_NOOP("Fitted modules"), std::to_string(lists.fittedPlugins) + " FITTED", lists.fittedPlugins > 0 ? ChipTone::Good : ChipTone::Neutral);
                add(2, FOX_TR_NOOP("Decoders"), state.decodersRunning > 0 ? std::to_string(state.decodersRunning) + " RUNNING" : "IDLE", state.decodersRunning > 0 ? ChipTone::Good : ChipTone::Neutral);
                add(3, FOX_TR_NOOP("Target details"), "--", ChipTone::Neutral);
                add(4, FOX_TR_NOOP("Maps"), "--", ChipTone::Neutral);
                add(5, FOX_TR_NOOP("Decoder output"), std::to_string(state.decoderLinesTotal) + " LINES", ChipTone::Neutral);
                break;
            case 2:
                add(0, FOX_TR_NOOP("Demod scope"), "--", ChipTone::Neutral);
                add(1, FOX_TR_NOOP("Radar"), "--", ChipTone::Neutral);
                add(2, FOX_TR_NOOP("Bookmarks"), std::to_string(lists.bookmarks.size()), ChipTone::Neutral);
                add(3, FOX_TR_NOOP("Scanner"), (state.flags & FOXAPI_RX_SCANNER_ACTIVE) ? "SCANNING" : "OFF", (state.flags & FOXAPI_RX_SCANNER_ACTIVE) ? ChipTone::Good : ChipTone::Neutral);
                add(4, FOX_TR_NOOP("Airband"), "--", ChipTone::Neutral);
                add(5, cascade::i18n::tr("Export"), "--", ChipTone::Neutral);   // lane S1: the waterfall as a file
                break;
            case 3:
                add(0, FOX_TR_NOOP("Web access"), lists.webListening ? "PORT " + std::to_string(lists.webPort) : "OFF", lists.webListening ? ChipTone::Good : ChipTone::Neutral);
                add(1, FOX_TR_NOOP("CAT"), lists.catListening ? "PORT " + std::to_string(lists.catPort) : "OFF", lists.catListening ? ChipTone::Good : ChipTone::Neutral);
                break;
            default: {
                // THE SYSTEM BANK, in the contract's order (main.slint places the bodies by these indices): 0 Display, 1 Language & country, 2 Frequency correction,
                // 3 Updates, 4 Serial ports, 5 Key bindings, 6 Diagnostics, 7 Usage reporting, 8 Beta tester (only while the tester feature is on), 9 About.
                // The chips are the host's (system_logic: the models' own words); row 2's is the SIGNAL family's ppm chip.
                static const char* const names[10] = {FOX_TR_NOOP("Display"), FOX_TR_NOOP("Language & country"), FOX_TR_NOOP("Frequency correction"), FOX_TR_NOOP("Updates"), FOX_TR_NOOP("Serial ports"), FOX_TR_NOOP("Key bindings"), FOX_TR_NOOP("Diagnostics"), FOX_TR_NOOP("Usage reporting"), FOX_TR_NOOP("Beta tester"), FOX_TR_NOOP("About")};
                for (int logical = 0; logical < 10; ++logical) {
                    if (logical == 8 && !systemBank.testerShown()) { continue; }
                    std::string chip = logical == 9 ? "" : "--";
                    ChipTone tone = ChipTone::Neutral;
                    if (logical == 2) {
                        const auto f = signalBank.face(7);
                        if (f.valid) { chip = f.chip; tone = f.tone; }
                    } else if (logical != 9) {
                        const auto f = systemBank.face(logical);
                        if (f.valid) { chip = f.chip; tone = f.tone; }
                    }
                    rows.push_back({ss(cascade::i18n::tr(names[logical])), ss(chip), tone, logical != 9 && openSections[4].count(logical) > 0, LampState::Off, false});
                }
                // SCREEN LANE K: five sections after About (logical rows 10 to 14; the window's system-extra-base says where they start)
                {
                    const char* const kNames[5] = {cascade::i18n::tr("Settings and backup"), cascade::i18n::tr("Performance"), cascade::i18n::tr("Accessibility"), "", cascade::i18n::tr("Spectrum tools")};   // "": the Community row has nothing to show, so it is not drawn (it keeps its logical place)
                    for (int k = 0; k < 5; ++k) { rows.push_back({ss(kNames[k]), ss(""), ChipTone::Neutral, openSections[4].count(10 + k) > 0, LampState::Off, false}); }
                }
                // SCREEN LANE L: eleven more sections after lane K's (logical rows 15 to 25)
                {
                    const char* const lNames[11] = {cascade::i18n::tr("Tuning and memories"), cascade::i18n::tr("Scanning"), cascade::i18n::tr("Recording and files"), cascade::i18n::tr("Measurement"), cascade::i18n::tr("Sweep"), cascade::i18n::tr("Network radios"), cascade::i18n::tr("Outputs and tracks"), cascade::i18n::tr("Needed libraries"), cascade::i18n::tr("System"), cascade::i18n::tr("Web"), cascade::i18n::tr("Ham tools")};
                    for (int k = 0; k < 11; ++k) { rows.push_back({ss(lNames[k]), ss(""), ChipTone::Neutral, openSections[4].count(15 + k) > 0, LampState::Off, false}); }
                }
                break;
            }
        }
        return rows;
    };

    // ---- the menus: one Menu, filled per kind, dispatched by id ----
    const auto entry = [](MenuItemKind kind, int id, const char* label, const char* hint = "", bool checked = false, bool enabled = true, float value = 0.f) {
        return MenuEntry{kind, id, ss(label), ss(hint), checked, enabled, value};
    };
    const auto displayBlock = [&](std::vector<MenuEntry>& e) {
        e.push_back(entry(MenuItemKind::Separator, 0, ""));
        e.push_back(entry(MenuItemKind::Heading, 300, cascade::i18n::tr("Display")));
        e.push_back(entry(MenuItemKind::Radio, 301, cascade::i18n::tr("Range: Automatic"), "", !rangeManual));
        e.push_back(entry(MenuItemKind::Radio, 302, cascade::i18n::tr("Range: Manual"), "", rangeManual));
        e.push_back(entry(MenuItemKind::Heading, 0, (std::string(cascade::i18n::tr("Floor")) + " " + fmt("%.0f dB", state.dbMin)).c_str()));
        e.push_back(entry(MenuItemKind::Slider, 303, cascade::i18n::tr("Floor"), "", false, rangeManual, static_cast<float>(std::clamp((state.dbMin + 160.0) / 140.0, 0.0, 1.0))));
        e.push_back(entry(MenuItemKind::Heading, 0, (std::string(cascade::i18n::tr("Ceiling")) + " " + fmt("%.0f dB", state.dbMax)).c_str()));
        e.push_back(entry(MenuItemKind::Slider, 304, cascade::i18n::tr("Ceiling"), "", false, rangeManual, static_cast<float>(std::clamp((state.dbMax + 100.0) / 120.0, 0.0, 1.0))));
        e.push_back(entry(MenuItemKind::Item, 305, cascade::i18n::tr("Reset display to defaults")));
    };
    const auto abBlock = [&](std::vector<MenuEntry>& e) {   // lane B (S21): the A and B measurement markers, set where the menu was opened
        e.push_back(entry(MenuItemKind::Separator, 0, ""));
        e.push_back(entry(MenuItemKind::Item, 411, std::string(cascade::i18n::tr("Set marker A here")).c_str(), (fmtNum(menuHz / 1e6, 4) + " MHz").c_str(), false, menuHz > 0));
        e.push_back(entry(MenuItemKind::Item, 412, std::string(cascade::i18n::tr("Set marker B here")).c_str(), (fmtNum(menuHz / 1e6, 4) + " MHz").c_str(), false, menuHz > 0));
        e.push_back(entry(MenuItemKind::Item, 413, std::string(cascade::i18n::tr("Clear markers A and B")).c_str(), "", false, selected().ab.aSet || selected().ab.bSet));
    };
    const auto openMenu = [&](MenuKind kind, float x, float y) {
        std::vector<MenuEntry> e;
        menuKind = kind;
        switch (kind) {
            case MenuKind::Counter:
                e.push_back(entry(MenuItemKind::Heading, 0, cascade::i18n::tr("TUNED - HERTZ")));
                e.push_back(entry(MenuItemKind::Checked, 101, cascade::i18n::tr("Enlarge figures"), "", duties.interfaceHalf().counterScale >= 2));
                e.push_back(entry(MenuItemKind::Checked, 102, cascade::i18n::tr("Normal size"), "", duties.interfaceHalf().counterScale < 2));
                e.push_back(entry(MenuItemKind::Checked, 103, cascade::i18n::tr("Show tuner switches"), "", showNudges));
                e.push_back(entry(MenuItemKind::Heading, 0, cascade::i18n::tr("Counter face")));
                e.push_back(entry(MenuItemKind::Radio, 111, cascade::i18n::tr("Nixie tubes"), "", face == Face::Nixie));
                e.push_back(entry(MenuItemKind::Radio, 112, cascade::i18n::tr("Neon"), "", face == Face::Drum));
                e.push_back(entry(MenuItemKind::Radio, 113, cascade::i18n::tr("Plain"), "", face == Face::Plain));
                e.push_back(entry(MenuItemKind::Separator, 0, ""));
                e.push_back(entry(MenuItemKind::Checked, 104, cascade::i18n::tr("Enlarge every reading"), "", duties.interfaceHalf().readingsScale > 1.0f));
                e.push_back(entry(MenuItemKind::Separator, 0, ""));
                e.push_back(entry(MenuItemKind::Item, 105, cascade::i18n::tr("Copy frequency"), fmt("%.6f MHz", state.tunedHz / 1e6).c_str()));
                e.push_back(entry(MenuItemKind::Item, 106, cascade::i18n::tr("Paste frequency"), "", false, foxsdr::slintgaps::pasteFrequencyOffered(clipGet())));   // (drive fixes 2, item 5: it was `!!clipGet().empty()`, offered only while the clipboard was empty)
                e.push_back(entry(MenuItemKind::Separator, 0, ""));
                e.push_back(entry(MenuItemKind::Checked, 107, cascade::i18n::tr("Lock the tuning step"), "", laneC.stepLocked()));
                e.push_back(entry(MenuItemKind::Checked, 108, cascade::i18n::tr("Delta lock"), "", laneC.deltaOn(workspace.selectedRadio())));
                break;
            case MenuKind::Trace:
                e.push_back(entry(MenuItemKind::Checked, 201, cascade::i18n::tr("Normal"), "", traceMode == 0));
                e.push_back(entry(MenuItemKind::Checked, 202, cascade::i18n::tr("Peak hold"), "", traceMode == 1));
                e.push_back(entry(MenuItemKind::Checked, 203, cascade::i18n::tr("Average"), "", traceMode == 2));
                e.push_back(entry(MenuItemKind::Checked, 206, std::string(cascade::i18n::tr("Persistence")).c_str(), "", traceMode == 3));
                e.push_back(entry(MenuItemKind::Checked, 207, std::string(cascade::i18n::tr("Min hold")).c_str(), "", traceMode == 4));   // lane B (S5)
                e.push_back(entry(MenuItemKind::Separator, 0, ""));
                e.push_back(entry(MenuItemKind::Item, 204, cascade::i18n::tr("Reset trace"), "", false, traceMode != 0));
                e.push_back(entry(MenuItemKind::Heading, 0, cascade::i18n::tr("Average length")));
                {
                    const std::array<std::pair<const char*, double>, 7> presets{{{"100 ms", 0.1}, {"200 ms", 0.2}, {"500 ms", 0.5}, {"1 s", 1.0}, {"2 s", 2.0}, {"5 s", 5.0}, {"10 s", 10.0}}};
                    for (std::size_t i = 0; i < presets.size(); ++i) { e.push_back(entry(MenuItemKind::Radio, 211 + static_cast<int>(i), presets[i].first, "", std::fabs(averageLengthS - presets[i].second) < 1e-9)); }
                    e.push_back(entry(MenuItemKind::Slider, 218, cascade::i18n::tr("Average length"), "", false, true, static_cast<float>(std::clamp(std::log(averageLengthS / 0.05) / std::log(200.0), 0.0, 1.0))));
                }
                e.push_back(entry(MenuItemKind::Heading, 0, std::string(cascade::i18n::tr("Persistence decay")).c_str()));
                e.push_back(entry(MenuItemKind::Radio, 221, std::string(cascade::i18n::tr("Fast")).c_str(), "", persistenceDecayIdx == 0));
                e.push_back(entry(MenuItemKind::Radio, 222, std::string(cascade::i18n::tr("Medium")).c_str(), "", persistenceDecayIdx == 1));
                e.push_back(entry(MenuItemKind::Radio, 223, std::string(cascade::i18n::tr("Slow")).c_str(), "", persistenceDecayIdx == 2));
                abBlock(e);
                displayBlock(e);
                break;
            case MenuKind::Layouts: {   // lane S1: every layout is one item (the stock ones first), then the way to the sheet
                const std::vector<foxsdr::slintlayouts::Layout> all = layoutBook.all();
                e.push_back(entry(MenuItemKind::Heading, 0, std::string(cascade::i18n::tr("Layouts")).c_str()));
                for (std::size_t i = 0; i < all.size(); ++i) { e.push_back(entry(MenuItemKind::Item, 1000 + static_cast<int>(i), all[i].name.c_str())); }
                e.push_back(entry(MenuItemKind::Separator, 0, ""));
                e.push_back(entry(MenuItemKind::Item, 1990, std::string(cascade::i18n::tr("Save the current layout...")).c_str()));
                e.push_back(entry(MenuItemKind::Item, 1991, std::string(cascade::i18n::tr("Manage layouts...")).c_str()));
                e.push_back(entry(MenuItemKind::Separator, 0, ""));
                e.push_back(entry(MenuItemKind::Item, 1993, cascade::i18n::tr("Classic"), std::string(cascade::i18n::tr("The previous FoxSDR layout")).c_str()));   // engine fixes 7: closes this window, opens the Legacy one
                break;
            }
            case MenuKind::MarkTab: {   // lane S1: the names a "+N" tab stands for; a pick tunes to that mark
                e.push_back(entry(MenuItemKind::Heading, 0, std::string(cascade::i18n::tr("Names that did not fit")).c_str()));
                for (std::size_t i = 0; i < markTabItems.size() && i < 60; ++i) {
                    e.push_back(entry(MenuItemKind::Item, 9000 + static_cast<int>(i), markTabItems[i].first.c_str(), fmt("%.4f MHz", markTabItems[i].second / 1e6).c_str()));
                }
                break;
            }
            case MenuKind::Marker: {
                menuMarkerNear = -1;
                for (std::size_t i = 0; i < lists.markers.size(); ++i) {
                    const ViewWindow v = currentView();
                    if (std::fabs(fracOf(lists.markers[i].hz, v.centreHz, v.spanHz) - fracOf(menuHz, v.centreHz, v.spanHz)) * selected().plot.w <= 6.0) { menuMarkerNear = static_cast<int>(i); break; }
                }
                e.push_back(entry(MenuItemKind::Item, 401, cascade::i18n::tr("Drop marker here"), fmt("%.3f MHz", menuHz / 1e6).c_str(), false, menuHz > 0 && lists.markers.size() < 200));
                if (menuMarkerNear >= 0) { e.push_back(entry(MenuItemKind::Item, 402, cascade::core::formatText(cascade::i18n::tr("Remove marker M%d"), static_cast<int>(lists.markers[static_cast<std::size_t>(menuMarkerNear)].id)).c_str())); }
                e.push_back(entry(MenuItemKind::Separator, 0, ""));
                e.push_back(entry(MenuItemKind::Item, 403, cascade::i18n::tr("List markers..."), std::to_string(lists.markers.size()).c_str()));
                e.push_back(entry(MenuItemKind::Item, 404, cascade::i18n::tr("Copy markers to clipboard"), "", false, !lists.markers.empty()));
                e.push_back(entry(MenuItemKind::Submenu, 405, cascade::i18n::tr("Clear all markers"), "", false, !lists.markers.empty()));
                abBlock(e);
                displayBlock(e);
                break;
            }
            case MenuKind::MarkerClear:
                e.push_back(entry(MenuItemKind::Item, 406, cascade::core::formatText(cascade::i18n::tr("Yes, remove all %zu"), lists.markers.size()).c_str()));
                break;
            case MenuKind::TuneStep: {
                e.push_back(entry(MenuItemKind::Heading, 0, cascade::i18n::tr("Tune step")));
                for (std::size_t i = 0; i < kTuneSteps.size(); ++i) { e.push_back(entry(MenuItemKind::Radio, 501 + static_cast<int>(i), kTuneSteps[i].first, "", std::fabs(tuneStepHz - kTuneSteps[i].second) < 1e-9)); }
                break;
            }
            case MenuKind::Modes:   // the compact strip's picker: the eight modes as radio items
                e.push_back(entry(MenuItemKind::Heading, 0, cascade::i18n::tr("Mode")));
                for (int m = 0; m < 8; ++m) { e.push_back(entry(MenuItemKind::Radio, 701 + m, modeName(demodOfIndex(m)), "", modeIndex(state.demodMode) == m)); }
                break;
            case MenuKind::App:   // the top-level menu: About FoxSDR holds the AboutSlint widget the licence requires
                e.push_back(entry(MenuItemKind::Item, 660, cascade::i18n::tr("Vehicle mode...")));   // CV1c
                e.push_back(entry(MenuItemKind::Item, 601, (std::string(cascade::i18n::tr("About FoxSDR")) + "...").c_str()));
                e.push_back(entry(MenuItemKind::Item, 602, cascade::i18n::tr("Key bindings"), "F7"));
                e.push_back(entry(MenuItemKind::Item, 603, cascade::i18n::tr("Save a screenshot"), "Ctrl W"));
                e.push_back(entry(MenuItemKind::Item, 610, cascade::i18n::tr("Help topics"), "Ctrl F1"));   // lane X: the help that opens in this window, with no network
                if (tourp && tourp->entryAllowed()) { e.push_back(entry(MenuItemKind::Item, 611, cascade::i18n::tr("Take the tour"))); }
                e.push_back(entry(MenuItemKind::Item, 612, cascade::i18n::tr("Run the first-time setup again")));   // 0.99.121 SW1: the setup window, from the running program   // the first-launch tour, by hand (not while the website has switched it off)
                e.push_back(entry(MenuItemKind::Item, 605, cascade::i18n::tr("Help: the manual")));
                e.push_back(entry(MenuItemKind::Item, 606, cascade::i18n::tr("Keyboard shortcuts"), "Shift F1"));
                e.push_back(entry(MenuItemKind::Item, 607, (std::string(cascade::i18n::tr("Recordings")) + "...").c_str()));
                e.push_back(entry(MenuItemKind::Item, 650, cascade::i18n::tr("Sky positions...")));          // screen lane J
                e.push_back(entry(MenuItemKind::Item, 651, cascade::i18n::tr("Antenna calculator...")));     // screen lane J
                e.push_back(entry(MenuItemKind::Separator, 0, ""));
                e.push_back(entry(MenuItemKind::Item, 604, cascade::i18n::tr("Quit")));
                break;
            default: break;
        }
        ui->set_menu_entries(std::make_shared<slint::VectorModel<MenuEntry>>(std::move(e)));
        ui->invoke_open_menu(x, y);
    };
    // THE SKIN BY NAME (look_logic skinName): the six looks the window can wear (window-gaps-2.md, rows 148 to 152).
    const auto skinValueOf = [&](const std::string& name) -> Skin {
        if (name == "highcontrast") { return ui->global<HighContrast>().get_value(); }
        if (name == "night") { return ui->global<NightWatch>().get_value(); }
        if (name == "glass") { return ui->global<GlassCockpit>().get_value(); }
        if (name == "daylight") { return ui->global<DaylightLab>().get_value(); }
        if (name == "field") { return ui->global<FieldRadio>().get_value(); }
        return ui->global<Workbench>().get_value();
    };
    const auto applyFace = [&] {
        Skin s = ui->global<Theme>().get_skin();
        s.digit_face = face == Face::Nixie ? DigitFace::Nixie : face == Face::Drum ? DigitFace::Drum : DigitFace::Plain;
        ui->global<Theme>().set_skin(s);
    };
    // THE WINDOW'S LOOK (docs 6.61, look_logic.hpp): the saved theme names the skin, the saved tuner style the counter face, the saved interface size the
    // window's scale. Read from the interface half once a tick (a pick in SYSTEM > Display is saved there at once) and at the first tick: what changed since the
    // last look is applied, nothing else - so a counter face picked from the menu stays until the saved style moves.
    foxsdr::slintlook::ScaleFollower scaleFollower;
    foxsdr::slintlook::SizeMirror sizeMirror;   // the real window size into win-w / win-h, without the shrink a pinned interface size caused (look_logic.hpp)
    // USER BUG C: the smallest window THIS SESSION. kMinWindowW / kMinWindowH, lowered at start to the work area where the screen is smaller than that (the window is then maximised).
    float winMinW = kMinWindowW, winMinH = kMinWindowH;
    bool startMaximised = false;   // the start-time fit maximised the window (the work area is under the smallest window)
    bool windowUserTouched = false;   // the user has laid hands on the window (a title drag, an edge drag, a maximise / minimise key or shortcut): the start-time fit lets go of it for good (review C2)
    // The work area the window is fitted to: the monitor's (gaps_win.hpp windowWorkRect). FOXSDR_SLINT_WORK_AREA=<w>x<h> or <w>x<h>+<x>+<y> (physical pixels) stands in for it in a bounded run ONLY (the test seam).
    const auto workRectNow = [&](foxsdr::slintlook::WorkRect& r) -> bool {
        if (bounded.bounded()) {
            if (const char* env = std::getenv("FOXSDR_SLINT_WORK_AREA"); env != nullptr && *env != '\0') {
                int w = 0, h = 0, x = 0, y = 0;
                if (std::sscanf(env, "%dx%d+%d+%d", &w, &h, &x, &y) >= 2 && w > 0 && h > 0) { r.left = x; r.top = y; r.right = x + w; r.bottom = y + h; return true; }
            }
        }
        return foxsdr::slintgaps::windowWorkRect(r.left, r.top, r.right, r.bottom);
    };
    // USER BUG C3: THE SCALE THE WINDOW SHOULD HAVE, with the screen in view. Interface size "Auto" follows Windows' scale, but where the monitor's work area at that scale is smaller than the layout
    // (1024 x 640 logical) the scale is lowered to the largest step that holds it (look_logic.hpp autoScaleToFit); a chosen size is never touched. Windows' own scale of this monitor is asked of the system
    // (gaps_win windowDpiScale), so the lowered number this program dispatched cannot hide a move to another monitor. FOXSDR_SLINT_OS_SCALE=<scale> (1.5) stands in for it in a bounded run ONLY (the test
    // seam: the hidden desktop is at 100 %): the follower then believes the system is at that scale and dispatches what it would have to.
    float seamNativeScale = 0.0f;   // bounded seam only: the scale the window really had before any dispatch (the hidden desktop's own), which is what the system converts a logical size with
    const auto osScaleForMirror = [&]() { return seamNativeScale > 0.0f ? seamNativeScale : scaleFollower.os(); };
    const auto planNow = [&](const std::string& choice, float cur) {
        bool chosen = false;
        for (const int step : cascade::gui::uiscale::kSteps) { chosen = chosen || choice == std::to_string(step); }
        int workW = 0, workH = 0;
        foxsdr::slintlook::WorkRect wr;
        if (!chosen && workRectNow(wr)) { workW = wr.right - wr.left; workH = wr.bottom - wr.top; }
        float hint = 0.0f;
        if (bounded.bounded()) {
            if (const char* env = std::getenv("FOXSDR_SLINT_OS_SCALE"); env != nullptr && *env != '\0') { const float v = static_cast<float>(std::atof(env)); if (v >= 0.5f && v <= 4.0f) { hint = v; } }
            if (hint > 0.0f && seamNativeScale <= 0.0f) { seamNativeScale = cur; }
        }
        if (hint <= 0.0f) { hint = foxsdr::slintgaps::windowDpiScale(); }
        return scaleFollower.plan(choice, cur, workW, workH, kMinWindowW, kMinWindowH, hint);
    };
    // VEHICLE MODE (CV1c, vehicle_publish.hpp). A bounded run keeps its "start with Windows" entry in memory: no test and no drive ever writes the registry.
    std::unique_ptr<foxsdr::slintvehicle::Autostart> vehicleAutostart;
    if (bounded.bounded()) { vehicleAutostart = std::make_unique<foxsdr::slintvehicle::MemoryAutostart>(); }
    else { vehicleAutostart = foxsdr::slintvehicle::makeRunKeyAutostart(); }
    bool vehicleWasMaximised = false;
    foxsdr::slintvehicle::Env vehicleEnv;
    vehicleEnv.api = api;
    vehicleEnv.session = session;
    vehicleEnv.kit = &kit;
    vehicleEnv.configPath = configPath;
    vehicleEnv.version = cascade::versionString();
    vehicleEnv.exePath = foxsdr::slintvehicle::executablePath();
    vehicleEnv.storeCopy = world.inPackage();
    vehicleEnv.autostart = vehicleAutostart.get();
    vehicleEnv.fullscreen = [&](bool on) {
        windowUserTouched = true;   // the start-time fit lets go of the window
        if (on) { vehicleWasMaximised = ui->window().is_maximized(); }
        ui->window().set_fullscreen(on);
        if (!on && vehicleWasMaximised) { ui->window().set_maximized(true); }
    };
    foxsdr::slintvehicle::Publisher vehicle(*ui, std::move(vehicleEnv));
    vehicle.wire();
    bool lookVehicleNight = false;
    foxsdr::slintlook::EdgeDrag edgeDrag;       // the drag of a window edge: the size from the press and the pointer's place (drive fixes 7; look_logic.hpp)
    bool edgeDragBySystem = false;              // this drag follows the system's pointer (gaps_win.hpp systemPointer), not the edge's own moves
    std::string lookTheme, lookStyle;
    bool lookHc = false, winHc = false;   // slint-gaps.md item 11: the high-contrast skin in force, and Windows' own setting (polled once a second; FOXSDR_SLINT_WINDOWS_HC=1 stands in for it in a bounded run)
    std::string skinNow = "workbench";
    bool lookStarted = false;
    const auto applyLook = [&] {
        const cascade::core::AppConfig& half = duties.interfaceHalf();
        const bool hcNow = wsMemory.saved().highContrast || winHc;
        const bool vehicleNight = vehicle.night();   // vehicle mode's red night colours go over every other choice while the mode is on
        if (!lookStarted || half.uiTheme != lookTheme || half.tunerDisplayStyle != lookStyle || hcNow != lookHc || vehicleNight != lookVehicleNight) {
            const bool themeMoved = !lookStarted || half.uiTheme != lookTheme || hcNow != lookHc || vehicleNight != lookVehicleNight;
            lookVehicleNight = vehicleNight;
            lookHc = hcNow;
            lookStarted = true;
            lookTheme = half.uiTheme;
            lookStyle = half.tunerDisplayStyle;
            if (themeMoved) {
                const foxsdr::slintlook::SkinId id = vehicleNight ? foxsdr::slintlook::SkinId::NightWatch : hcNow ? foxsdr::slintlook::SkinId::HighContrast : foxsdr::slintlook::skinOfTheme(half.uiTheme);
                ui->global<Theme>().set_skin(skinValueOf(foxsdr::slintlook::skinName(id)));
                skinNow = foxsdr::slintlook::skinName(id);
                if (laneKp && !vehicleNight) { laneKp->restyle(); }   // lane K: the palette and the reduced effects go over the new base (never over vehicle mode's red)
                std::fprintf(stderr, "foxsdr-slint: look: theme '%s' is drawn in the %s skin\n", half.uiTheme.c_str(), foxsdr::slintlook::skinName(id));
            }
            const foxsdr::slintlook::CounterFace cf = foxsdr::slintlook::faceOfStyle(half.tunerDisplayStyle);
            face = cf == foxsdr::slintlook::CounterFace::Drum ? Face::Drum : cf == foxsdr::slintlook::CounterFace::Plain ? Face::Plain : Face::Nixie;
            applyFace();
        }
        const float cur = ui->window().scale_factor();
        const foxsdr::slintlook::ScalePlan plan = planNow(half.interfaceScale, cur);
        systemBank.setOsScale(plan.os);   // the Auto row says what the system reports, never the pinned number
        systemBank.setAutoFitScale(plan.lowered ? plan.want : 0.0f);   // ... or, where Auto was lowered to fit the screen, what it was lowered to (user bug C3)
        if (plan.change) {
            const auto sz = ui->window().size();
            ui->window().dispatch_scale_factor_change_event(plan.want);
            if (!ui->window().is_maximized()) {   // the logical size stays: the window grows with the scale, never past the screen and never below the smallest window at the new scale
                const auto ns = scaleFollower.sizeAfter(sz.width, sz.height, cur, plan.want);
                foxsdr::slintlook::WorkRect work;
                const bool haveWork = workRectNow(work);
                if (haveWork) {
                    // USER BUG C: the same fit as at start - the size the scale asks for, held to the work area, placed inside it (drive fixes 6, item 2: a window that grew keeps its top-left, so a right-sized
                    // window could still end past the bottom or right edge - 150 % on a 1440 high screen: 74 px), and where the work area is under the smallest window at this scale (250 % on a
                    // 1440 high screen: 557 logical pixels of height) the window is maximised and the minimum for the session lowered to what the screen has.
                    const auto pos = ui->window().position();
                    const foxsdr::slintlook::StartFit f = foxsdr::slintlook::fitStartWindow(static_cast<float>(ns.first) / plan.want, static_cast<float>(ns.second) / plan.want, kMinWindowW, kMinWindowH, plan.want, work, pos.x, pos.y);
                    winMinW = f.minW;
                    winMinH = f.minH;
                    startMaximised = startMaximised || f.maximise;
                    ui->window().set_size(slint::PhysicalSize({f.w, f.h}));
                    sizeMirror.asked(f.w, f.h);
                    if (f.x != pos.x || f.y != pos.y) { ui->window().set_position(slint::PhysicalPosition({f.x, f.y})); }
                    if (f.maximise && !(bounded.bounded() && std::getenv("FOXSDR_SLINT_WORK_AREA") != nullptr)) { ui->window().set_maximized(true); }
                } else {
                    const foxsdr::slintlook::WindowFit fit = foxsdr::slintlook::fitWindowToScreen(ns.first, ns.second, plan.want, winMinW, winMinH, 0, 0);
                    ui->window().set_size(slint::PhysicalSize({fit.w, fit.h}));
                    sizeMirror.asked(fit.w, fit.h);
                }
            }
            scaleFollower.applied(plan.want);
            std::fprintf(stderr, "foxsdr-slint: look: interface size '%s' = scale %.2f (the system's %.2f)\n", half.interfaceScale.c_str(), static_cast<double>(plan.want), static_cast<double>(plan.os));
        } else {
            scaleFollower.applied(cur);
        }
    };
    // ======================================================== LANE S1: one-click layouts (layouts_prefs.hpp) and the waterfall's export ========================================================
    layoutBook.load(duties.interfaceHalf().view3d);
    const auto layoutWindow = [&]() {
        foxsdr::slintlayouts::Window w;
        w.bank = bankIndex;
        for (const int row : openSections[bankIndex]) { if (row >= 0 && row < 10) { w.sections |= 1u << row; } }
        w.railFolded = ui->get_rail_folded();
        w.view = ui->get_view_index();
        w.splitPct = static_cast<int>(std::lround(ui->get_split_ratio() * 100.0f));
        w.workspace = workspace.layout();
        w.link = linkGroup.on();
        w.wf3d = ui->global<View3D>().get_wf_on();
        // each radio pane's own 2D / 3D choice, by slot, from the rows the 3D publisher keeps (view3d_publish.cpp: one per radio slot, on or off screen)
        if (const auto panes = ui->global<WorkspaceModel>().get_wf3d()) {
            for (std::size_t i = 0; i < panes->row_count() && i < 8; ++i) {
                if (const auto row = panes->row_data(i); row && row->on) { w.wf3dPanes |= 1 << i; }
            }
        }
        w.selected = workspace.selectedRadio();
        w.openRadios = workspace.mask();
        w.tunedHz = static_cast<std::int64_t>(std::llround(state.tunedHz));
        w.mode = std::max(0, modeIndex(state.demodMode));
        w.patchRunning = (state.flags & FOXAPI_RX_PATCH_RUNNING) != 0;
        return w;
    };
    // The ONLY things a layout can do to the window (layouts_prefs.hpp Actions): there is no member that starts or stops anything.
    const auto layoutActions = [&]() {
        foxsdr::slintlayouts::Actions a;
        a.setBank = [&](int b) { bankIndex = std::clamp(b, 0, 4); ui->set_bank_index(bankIndex); };
        a.setSections = [&](int b, std::uint32_t mask) {
            std::set<int> rows;
            for (int i = 0; i < 10; ++i) { if (((mask >> i) & 1u) != 0u) { rows.insert(i); } }
            const std::set<int> before = openSections[b];
            openSections[b] = rows;
            if (b == 4) { for (const int r : rows) { if (before.count(r) == 0) { systemBank.sectionOpened(r); } } }   // a section that opens asks for what it shows
            if (b == 2 && rows.count(1) > 0 && before.count(1) == 0) { systemBank.sectionOpened(4); }
        };
        a.setRail = [&](bool folded) { ui->set_rail_folded(folded); };
        a.setView = [&](int v) { ui->set_view_index(v); patchBank.setViewShown(v == 1); };
        a.setSplitPct = [&](int p) { ui->set_split_ratio(static_cast<float>(p) / 100.0f); };
        a.setWorkspace = [&](int l) { workspace.setLayout(l); };
        a.setLink = [&](bool on) { linkGroup.setOn(on, workspace.mask()); };
        a.selectRadio = [&](int r) { selectRadio(r); };
        a.setWf3d = [&](bool on) { ui->global<View3D>().invoke_wf_view_selected(on); };
        // through the pane keys' own callback, one pane at a time and only where it differs, so the choice is lit and remembered exactly as a press of the key is
        a.setWf3dPanes = [&](int mask) {
            const auto panes = ui->global<WorkspaceModel>().get_wf3d();
            if (!panes) { return; }
            for (std::size_t i = 0; i < panes->row_count() && i < 8; ++i) {
                const auto row = panes->row_data(i);
                const bool want = ((mask >> i) & 1) != 0;
                if (row && row->on != want) { ui->global<WorkspaceModel>().invoke_wf3d_view_selected(static_cast<int>(i) + 1, want); }
            }
        };
        a.tune = [&](std::int64_t hz) { setFrequency(static_cast<double>(hz)); };
        a.setMode = [&](int m) { setMode(demodOfIndex(m)); };
        return a;
    };
    const auto publishLayouts = [&] {
        auto& lm = ui->global<LayoutsModel>();
        std::vector<LayoutRow> rows;
        const std::vector<foxsdr::slintlayouts::Layout> all = layoutBook.all();
        for (std::size_t i = 0; i < all.size(); ++i) { rows.push_back(LayoutRow{ss(all[i].name), all[i].builtin, !all[i].builtin && layoutRenaming == static_cast<int>(i)}); }
        lm.set_rows(std::make_shared<slint::VectorModel<LayoutRow>>(std::move(rows)));
        lm.set_note(ss(layoutNote));
        lm.set_note_bad(layoutNoteBad);
    };
    const auto layoutsChanged = [&] {   // saved at once (a rare, deliberate act), then shown
        if (layoutBook.dirty()) {
            cascade::core::AppConfig half = duties.interfaceHalf();
            const std::string text = layoutBook.text(half.view3d);
            if (text != half.view3d) { half.view3d = text; (void)duties.saveInterfaceHalf(half); }
            layoutBook.markWritten();
        }
        publishLayouts();
    };
    const auto applyLayoutNamed = [&](const std::string& name) {
        const foxsdr::slintlayouts::Layout* l = layoutBook.find(name);
        if (l == nullptr) { return; }
        const int held = foxsdr::slintlayouts::apply(*l, layoutWindow(), layoutActions());
        layoutNote = cascade::core::formatText(cascade::i18n::tr("Applied the layout %s"), l->name.c_str());
        layoutNoteBad = false;
        if ((held & foxsdr::slintlayouts::kHeldView) != 0) { layoutNote += ". " + std::string(cascade::i18n::tr("The patch is running, so the window stays on its tab")); layoutNoteBad = true; }
        if ((held & foxsdr::slintlayouts::kHeldSelection) != 0) { layoutNote += ". " + std::string(cascade::i18n::tr("The radio that layout names is not open, so the selection stays")); layoutNoteBad = true; }
        publishLayouts();
    };
    // ENGINE FIXES 7: LEGACY IS A CHOICE (src/slint/handover_host.hpp): the Layouts menu's "Legacy" entry (id 1993), the question while something runs, and the sentence a failed switch leaves.
    foxsdr::slinthost::HandoverSheet handoverSheet;   // 0.99.113: who owns the one Handover sheet now (slint/handover_sheet.hpp); its keys go to that owner only
    foxsdr::slinthost::HandoverHost handoverHost(
        {[&] { cascade::core::handover::Busy b; b.recording = lists.recording; b.patch = (state.flags & FOXAPI_RX_PATCH_RUNNING) != 0; return b; },
         [] { slint::quit_event_loop(); },
         [&](const foxsdr::slinthost::HandoverHost::Sheet& s) {
             auto& g = ui->global<Handover>();
             handoverSheet.took(foxsdr::slinthost::HandoverSheet::Who::Legacy);
             g.set_title(ss(s.title)); g.set_text(ss(s.text)); g.set_go_label(ss(s.goLabel)); g.set_stay_label(ss(s.stayLabel)); g.set_open(true);
         },
         [&] { if (handoverSheet.released(foxsdr::slinthost::HandoverSheet::Who::Legacy)) { ui->global<Handover>().set_open(false); } },
         [](const char* s) { return std::string(cascade::i18n::tr(s)); }},
        handoverExit, configPath, boot.safePlugins);
    // FIELD FIX A2 (src/slint/radio_move_host.hpp): the same sheet asks whether to move a radio here from another FoxSDR window, and says when this window's radio was moved away.
    foxsdr::slinthost::RadioMoveHost radioMoveHost(
        {[&](const cascade::core::handoff::Sheet& s) {
             auto& g = ui->global<Handover>();
             handoverSheet.took(foxsdr::slinthost::HandoverSheet::Who::Move);
             g.set_title(ss(s.title)); g.set_text(ss(s.text)); g.set_go_label(ss(s.goLabel)); g.set_stay_label(ss(s.stayLabel)); g.set_open(true);
         },
         [&] { if (handoverSheet.released(foxsdr::slinthost::HandoverSheet::Who::Move)) { ui->global<Handover>().set_open(false); } },
         [&](bool move) { FoxCommand c = op(FOXAPP_OP_RADIO_HANDOFF); c.ival[0] = move ? 1 : 0; submit(c); }});
    // 0.99.113: A REFUSED RADIO CHOICE SAYS WHY (core/radio_refusal.hpp). When the radio the person clicked is refused because a Radio part of the patch names it, the same sheet (the Handover
    // global: title, text, two keys) says so - "Open the Patch page" shows the patch view, "Close" puts the sheet away. It is NOT the hand-off question: it never goes through radioMoveHost, never
    // submits FOXAPP_OP_RADIO_HANDOFF, and changes neither the patch nor who holds the radio. Only the answer to THIS window's own click opens it (the ticket the Source list or the add card noted).
    cascade::core::refusal::RefusalPopup refusalPopup(
        {[&] { return foxsdr::slinthost::mayShowRefusalPopup(handoverSheet.mayRaiseRefusal() && !radioMoveHost.open()); },
         [&](const cascade::core::refusal::Popup& p) {
             auto& g = ui->global<Handover>();
             handoverSheet.took(foxsdr::slinthost::HandoverSheet::Who::Refusal);
             g.set_title(ss(p.title)); g.set_text(ss(p.text)); g.set_go_label(ss(p.goLabel)); g.set_stay_label(ss(p.stayLabel)); g.set_open(true);
         },
         [&] { if (handoverSheet.released(foxsdr::slinthost::HandoverSheet::Who::Refusal)) { ui->global<Handover>().set_open(false); } },
         [&] { ui->set_view_index(1); patchBank.setViewShown(true); },   // the PATCH tab's own route (view_selected)
         [&](int part) { return patchBank.partCaption(part); },          // the caption the Patch page shows on that part
         [&] { patchBank.stopPatch(); }});                                // lane E38: the running-patch question's "Stop the patch"
    signalBank.setChoiceNoted([&](std::uint64_t ticket, const std::string& label) { refusalPopup.noteSubmitted(ticket, label); });
    handoverSheet.setUsers({[&] { radioMoveHost.confirm(); }, [&] { radioMoveHost.cancel(); },
                            [&] { handoverHost.confirm(); }, [&] { handoverHost.cancel(); },
                            [&] { refusalPopup.goToPatchPage(); }, [&] { refusalPopup.dismiss(); },
                            [&] { refusalPopup.superseded(); }});   // a hand-off or Legacy question took the sheet: the popup is dropped, none of its callbacks fires later
    ui->global<Handover>().on_go([&] { handoverSheet.go(); });
    ui->global<Handover>().on_stay([&] { handoverSheet.stay(); });
    // THE MODE CONTROL (0.99.121, lane MS1; mode_switch_publish.hpp): the key at the top left of the title bar. Simple <-> Standard is SV1's own switch (nothing restarts, no engine act, no second writer of the
    // saved choice); Legacy is the hand-over above, with its question and its sentence. A window the hand-over started from Legacy opens in the view that was chosen there (the mark's `view`).
    // THE MODE'S THREE STORES (core/window_mode_store.hpp): ONE function, windowmode::setMode, over this window's three ports. SV1's view switch is the one writer of "simpleview"; the settings
    // word AppConfig::uiLook goes through the interface half like the other small choices above; the window-choice file is the hand-over's own writer. Lane SW1's setLook (the first-run
    // setup's Look step) is folded into it: setLook is a thin call into this same function (core/setup_look.cpp), so the two callers cannot differ.
    const auto modePorts = [&] {
        cascade::core::windowmode::StorePorts p;
        p.setSimple = [&](bool simple) {
            if (simpleVisit && !simple) { simpleBank->setSimple(true); }   // Standard chosen during a visit: back to Simple first, so that the choice below is a change and is saved
            endVisit();
            simpleBank->setSimple(simple);
        };
        p.setUiLook = [&duties](const std::string& word) {
            cascade::core::AppConfig half = duties.interfaceHalf();
            if (half.uiLook != word) { half.uiLook = word; (void)duties.saveInterfaceHalf(half); }
        };
        p.setWindowChoice = [&configPath](cascade::core::handover::Window w) {
            if (!configPath.empty()) { (void)cascade::core::handover::writeChoice(configPath, w); }
        };
        return p;
    };
    foxsdr::modeswitch::ModeSwitchPublisher modeSwitch(*ui, {[&] { return simpleBank->simple(); }, [&](cascade::core::windowmode::Face face) { if (face != cascade::core::windowmode::Face::Simple) { simpleSquelchGiveBack(); } cascade::core::windowmode::setMode(face, modePorts()); }, [&] { handoverHost.choose(); },
        [&](cascade::core::windowmode::Face face) { if (simpleVisit && face == cascade::core::windowmode::Face::Standard) { cascade::core::windowmode::setMode(face, modePorts()); } }});   // Standard chosen during a visit stays, and is saved
    modeSwitch.wire();
    // A window started by a hand-over from Legacy that went well records its face in the three stores (the face the person chose, else the saved one); one started again after a failure records nothing.
    if (const auto arrived = cascade::core::windowmode::arrivalFace(boot.handover, cascade::core::handover::Window::New, simpleBank->simple())) { cascade::core::windowmode::setMode(*arrived, modePorts()); }
    modeSwitch.tick();
    int handoverAt = 0;   // FOXSDR_HANDOVER_AT=<tick>: a drive script chooses Legacy at that tick (window_handover.hpp, test seams)
    if (const char* e = std::getenv(cascade::core::handover::kAtEnv); e != nullptr) { handoverAt = std::atoi(e); }
    std::string handoverFace;   // FOXSDR_HANDOVER_FACE=simple|standard|legacy: at that tick the control chooses that face (the same path the control's list takes; a drive script's seam, window_mode.hpp)
    if (const char* e = std::getenv(cascade::core::windowmode::kFaceEnv); e != nullptr) { handoverFace = e; }
    handoverHost.showNote(cascade::core::handover::noteSentence(boot.handover, cascade::core::handover::Window::New));   // started by a hand-over that could not open the other window
    if (gfxMark.present && (!gfxMark.remembered || gfxMark.noticeDue)) {   // started again by the start-up guard, or on the software renderer because a graphics driver faulted last time (first_frame_guard.hpp): the window says so, once, in the same sheet
        handoverHost.showNotice(foxsdr::slintguard::noticeTitle(gfxMark), foxsdr::slintguard::noticeSentence(gfxMark));
        std::fprintf(stderr, "foxsdr-slint: window notice: %s\n", foxsdr::slintguard::noticeSentence(gfxMark).c_str());
    }
    {
        using SR = foxsdr::slintlayouts::SaveResult;
        auto& lm = ui->global<LayoutsModel>();
        lm.on_menu_requested([&](float x, float y) { openMenu(MenuKind::Layouts, x, y); });
        lm.on_applied([&](int i) {
            const std::vector<foxsdr::slintlayouts::Layout> all = layoutBook.all();
            if (i >= 0 && static_cast<std::size_t>(i) < all.size()) { applyLayoutNamed(all[static_cast<std::size_t>(i)].name); }
        });
        lm.on_saved([&](slint::SharedString nameS, bool tuning) {
            const std::string name = foxsdr::slintlayouts::cleanName(std::string(nameS));
            const SR r = layoutBook.save(name, foxsdr::slintlayouts::capture(layoutWindow(), tuning));
            layoutNoteBad = r != SR::Saved && r != SR::Replaced;
            switch (r) {
                case SR::Saved: layoutNote = cascade::core::formatText(cascade::i18n::tr("Saved the layout %s"), name.c_str()); break;
                case SR::Replaced: layoutNote = cascade::core::formatText(cascade::i18n::tr("Replaced the layout %s"), name.c_str()); break;
                case SR::BadName: layoutNote = cascade::i18n::tr("Type a name for the layout first"); break;
                case SR::ReservedName: layoutNote = cascade::i18n::tr("That is the name of a built-in layout"); break;
                case SR::Full: layoutNote = cascade::core::formatText(cascade::i18n::tr("You can keep %d layouts of your own: delete one first"), static_cast<int>(foxsdr::slintlayouts::kMaxUserLayouts)); break;
            }
            layoutsChanged();
        });
        lm.on_rename_begun([&](int i) {
            const std::vector<foxsdr::slintlayouts::Layout> all = layoutBook.all();
            if (i < 0 || static_cast<std::size_t>(i) >= all.size() || all[static_cast<std::size_t>(i)].builtin) { return; }
            layoutRenaming = i;
            ui->global<LayoutsModel>().set_rename_text(ss(all[static_cast<std::size_t>(i)].name));
            publishLayouts();
        });
        lm.on_rename_committed([&](int i, slint::SharedString textS) {
            const std::vector<foxsdr::slintlayouts::Layout> all = layoutBook.all();
            if (i < 0 || static_cast<std::size_t>(i) >= all.size() || all[static_cast<std::size_t>(i)].builtin) { return; }
            const std::string to = foxsdr::slintlayouts::cleanName(std::string(textS));
            const SR r = layoutBook.rename(all[static_cast<std::size_t>(i)].name, to);
            layoutNoteBad = r != SR::Saved;
            if (r == SR::Saved) { layoutNote = cascade::core::formatText(cascade::i18n::tr("Renamed to %s"), to.c_str()); layoutRenaming = -1; }
            else if (r == SR::BadName) { layoutNote = cascade::i18n::tr("Type a name for the layout first"); }
            else {
                const foxsdr::slintlayouts::Layout* other = layoutBook.find(to);
                layoutNote = (other != nullptr && other->builtin) ? cascade::i18n::tr("That is the name of a built-in layout") : cascade::i18n::tr("Another layout has that name");
            }
            layoutsChanged();
        });
        lm.on_removed([&](int i) {
            const std::vector<foxsdr::slintlayouts::Layout> all = layoutBook.all();
            if (i < 0 || static_cast<std::size_t>(i) >= all.size() || all[static_cast<std::size_t>(i)].builtin) { return; }
            const std::string name = all[static_cast<std::size_t>(i)].name;
            (void)layoutBook.remove(name);
            layoutRenaming = -1;
            layoutNote = cascade::core::formatText(cascade::i18n::tr("Deleted the layout %s"), name.c_str());
            layoutNoteBad = false;
            layoutsChanged();
        });
    }
    publishLayouts();
    // TEST ONLY (a bounded run's FOXSDR_SLINT_LAYOUTS_SHEET=1): the clip sweep reaches the sheet in any language, whose key labels are translated, with the longest note the sheet can show
    if (std::getenv("FOXSDR_SLINT_LAYOUTS_SHEET") != nullptr && bounded.bounded()) {
        layoutNote = cascade::core::formatText(cascade::i18n::tr("Applied the layout %s"), "Quiet listening") + ". " + std::string(cascade::i18n::tr("The patch is running, so the window stays on its tab")) + ". " +
                     std::string(cascade::i18n::tr("The radio that layout names is not open, so the selection stays"));
        layoutNoteBad = true;
        ui->global<LayoutsModel>().set_open(true);
        publishLayouts();
    }

    // THE WATERFALL AS A FILE (export_logic.hpp): the store of levels is filled where the picture is painted (paneTick); a click copies what the file needs and a core::DiskJob writes it, off the frame
    const auto exportBase = [&] { return (std::filesystem::path(configPath).parent_path() / "exports").string(); };
    // THE SURVEY ENGINE'S EXPORT CSV (window gaps lane 4, row 3075): the channel table written beside the other exports, never over a file that is there; what happened is said beside the key
    ui->global<View3D>().on_survey_export_csv([&] {
        const std::string csv = view3dBank.surveyCsv();
        if (csv.empty()) { ui->global<View3D>().set_survey_export_note(ss(cascade::i18n::tr("There is no survey to save."))); return; }
        const foxsdr::slintexport::Outcome o = foxsdr::slintexport::saveText((std::filesystem::path(exportBase()) / "foxsdr-survey-channels").string(), exportBase(), csv, "csv");
        ui->global<View3D>().set_survey_export_note(ss(o.ok ? cascade::core::formatText(cascade::i18n::tr("Saved %s"), o.path.c_str()) : cascade::core::formatText(cascade::i18n::tr("The file could not be written: %s"), o.error.c_str())));
    });
    const auto utcNowMs = [] { return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()); };
    // (declared here, outside the block below: the handlers registered in the block call it long after the block's scope has ended, and a local lambda object that is gone by then is
    // read through a dangling reference - undefined behaviour that MSVC's fixed stack slots hid and GCC's reused ones turned into a crash on Linux)
    const auto precheck = [&](const std::string& path) -> bool {
        exportNoteBad = true;
        if (exportJob.pending()) { return false; }   // one file at a time: the key is dimmed while one is written
        const RadioView& rv = selected();
        if (rv.frame.empty() || !(rv.lastInfo.spanHz > 0)) { exportNote = cascade::i18n::tr("This radio has shown no spectrum, so there is nothing to save"); return false; }
        if (path.find_first_not_of(" \t") == std::string::npos) { exportNote = cascade::i18n::tr("Type where to save first"); return false; }
        return true;
    };
    {
        auto& em = ui->global<ExportModel>();
        em.set_path(ss((std::filesystem::path(exportBase()) / "foxsdr-waterfall").string()));
        em.on_length_selected([&](int i) { exportLengthIdx = std::clamp(i, 0, 3); });
        em.on_format_selected([&](int i) { exportFormatIdx = std::clamp(i, 0, 1); });
        em.on_picture_clicked([&](slint::SharedString typed) {
            const std::string path(typed);
            if (!precheck(path)) { return; }
            RadioView& rv = selected();
            foxsdr::slintexport::PictureSpec spec;
            spec.w = rv.wells.size.wfW;
            spec.h = rv.wells.size.wfH;
            const ViewWindow cur = rv.currentView();
            spec.centreHz = cur.centreHz;
            spec.spanHz = cur.spanHz;
            spec.newestUtcMs = utcNowMs();
            spec.radio = rv.slot + 1;
            spec.dbMin = rv.state.dbMin;
            spec.dbMax = rv.state.dbMax;
            if (rv.frameTimes.size() >= 2 && rv.frameTimes.back() > rv.frameTimes.front()) {
                spec.secondsPerRow = static_cast<double>(rv.frameTimes.back() - rv.frameTimes.front()) / 1000.0 / static_cast<double>(rv.frameTimes.size() - 1);
            }
            std::vector<foxsdr::slintexport::Pixel> pic(rv.wells.picture.size());
            static_assert(sizeof(foxsdr::slintexport::Pixel) == sizeof(Rgba));
            std::memcpy(pic.data(), rv.wells.picture.data(), sizeof(Rgba) * rv.wells.picture.size());
            exportTypedPath = path;
            exportNote = cascade::i18n::tr("Saving...");
            exportNoteBad = false;
            const std::string base = exportBase();
            (void)exportJob.request([path, base, pic = std::move(pic), spec]() mutable { return foxsdr::slintexport::savePicture(path, base, std::move(pic), spec); });
        });
        em.on_data_clicked([&](slint::SharedString typed) {
            const std::string path(typed);
            if (!precheck(path)) { return; }
            const RadioView& rv = selected();
            static const int kMinutes[4] = {1, 5, 15, 60};
            foxsdr::slintexport::Snapshot snap = spectrumStores[static_cast<std::size_t>(rv.slot)].snapshot(kMinutes[exportLengthIdx], utcNowMs());
            if (snap.empty()) { exportNote = cascade::i18n::tr("This radio has shown no spectrum, so there is nothing to save"); return; }
            foxsdr::slintexport::FileFacts facts;
            facts.radio = rv.slot + 1;
            facts.note = std::string("FoxSDR ") + cascade::versionString();
            exportTypedPath = path;
            exportNote = cascade::i18n::tr("Saving...");
            exportNoteBad = false;
            const std::string base = exportBase();
            const int format = exportFormatIdx;
            (void)exportJob.request([path, base, snap = std::move(snap), format, facts]() mutable { return foxsdr::slintexport::saveData(path, base, std::move(snap), format, facts); });
        });
    }
    // once a tick: collect a finished file, and say what the selected radio's store holds
    const auto publishExport = [&] {
        auto& em = ui->global<ExportModel>();
        foxsdr::slintexport::Outcome r;
        if (exportJob.poll(r)) {
            exportNoteBad = !r.ok;
            if (r.ok) { exportNote = cascade::core::formatText(cascade::i18n::tr("Saved %s"), r.path.c_str()); exportLastPath = r.path; }
            else if (r.why == 1) { exportNote = cascade::i18n::tr("Type where to save first"); }
            else if (r.why == 2) { exportNote = cascade::i18n::tr("This radio has shown no spectrum, so there is nothing to save"); }
            else { exportNote = cascade::core::formatText(cascade::i18n::tr("The file could not be written to %s"), exportTypedPath.c_str()); }
        }
        const RadioView& rv = selected();
        const foxsdr::slintexport::SpectrumStore& store = spectrumStores[static_cast<std::size_t>(rv.slot)];
        const ViewWindow cur = rv.currentView();
        const std::string context = cascade::core::formatText(cascade::i18n::tr("Radio %d at %s, span %s: %d min stored, %.1f MB"), rv.slot + 1, fmtMHz(cur.centreHz).c_str(), spanValueText(cur.spanHz).c_str(),
                                                              static_cast<int>(store.rows() * foxsdr::slintexport::kRowGapMs / 60000), static_cast<double>(store.bytes()) / 1e6);
        const std::string sig = context + "|" + exportNote + (exportNoteBad ? "1" : "0") + (exportJob.pending() ? "w" : "i") + std::to_string(exportLengthIdx) + std::to_string(exportFormatIdx);
        if (sig == exportContextSig) { return; }
        exportContextSig = sig;
        em.set_context(ss(context));
        em.set_note(ss(exportNote));
        em.set_note_bad(exportNoteBad);
        em.set_working(exportJob.pending());
        em.set_length_index(exportLengthIdx);
        em.set_format_index(exportFormatIdx);
    };

    // THE SUBMENU OF A RIGHT-CLICK MENU (drive fixes 1, L229): the waterfall menu's "Clear all markers" row asks for its panel on a click or a hover (ui/menus.slint submenu-requested); the one row in it is the
    // second press ("Yes, remove all N"), as the Markers sheet asks it. The row used to ask and nobody answered, so the submenu never opened.
    ui->on_menu_submenu_requested([&](int id, float x, float y) {
        if (menuKind == MenuKind::Channels) { if (channelsp) { channelsp->submenuRequested(id, x, y); } return; }
        if (id != 405 || lists.markers.empty()) { return; }
        std::vector<MenuEntry> e;
        e.push_back(entry(MenuItemKind::Item, 406, cascade::core::formatText(cascade::i18n::tr("Yes, remove all %zu"), lists.markers.size()).c_str()));
        ui->set_sub_entries(std::make_shared<slint::VectorModel<MenuEntry>>(std::move(e)));
        ui->set_menu_open_sub(id);
        ui->invoke_open_submenu(x, y);
    });
    ui->on_menu_item_hovered([&](int) { ui->set_menu_open_sub(-1); });
    ui->on_menu_activated([&](int id) {
        if (foxsdr::simplearound::menuNeedsStandard(id)) { visitStandard(); }   // drawn behind the Simple view: shown in the Standard view, with the way back
        if (menuKind == MenuKind::Channels && foxsdr::slintchannels::ChannelsPublisher::ownsMenuId(id)) { if (channelsp) { channelsp->menuActivated(id); } return; }
        switch (id) {
            case 101: case 102: case 104: {   // the same three settings the Display body saves (counterScale, readingsScale); this window does not draw the figures larger yet (the record, item 6)
                cascade::core::AppConfig half = duties.interfaceHalf();
                if (id == 101) { half.counterScale = 2; } else if (id == 102) { half.counterScale = 1; } else { half.readingsScale = half.readingsScale > 1.0f ? 1.0f : foxsdr::slintsystem::kEnlargedReadings; }
                (void)duties.saveInterfaceHalf(half);
                break;
            }
            case 105: clipSet(foxsdr::slintgaps::dottedFrequencyText(state.tunedHz, wsMemory.saved().dotStyle)); break;
            case 106: {   // a frequency from the clipboard, either style; a locked radio refuses it like any tuning
                double hz = 0;
                if (foxsdr::slintgaps::parseTypedFrequencyHz(clipGet(), hz)) { setFrequency(hz, FOXAPP_TUNE_FROM_TYPED); }
                break;
            }
            case 103: showNudges = !showNudges; ui->set_show_nudges(showNudges); break;
            case 107: laneC.toggleStepLock(); break;                                   // T3
            case 108: laneC.toggleDelta(workspace.selectedRadio()); break;             // T8
            case 612: {   // 0.99.121 SW1: "Run the first-time setup again": the same window, inside the running program (no event loop of its own); closing it loses nothing
                if (rerunSetup && rerunSetup->active()) { break; }
                foxsdr::setupwin::RunInputs ri = setupInputs();
                ri.mode = cascade::core::setup::SetupHost::Mode::Setup;
                ri.origin = cascade::core::setup::Origin::Rerun;
                ri.guard = cascade::core::setup::checkRunIdentity(cascade::core::setup::systemIdentityPort());
                rerunSetup = std::make_unique<foxsdr::setupwin::SetupSession>(std::move(ri));
                if (!rerunSetup->start()) { rerunSetup.reset(); break; }
                rerunSetup->onDone([&] { if (rerunSetup && rerunSetup->outcome().finish.classic && rerunSetup->outcome().finish.done) { handoverHost.choose(); } });   // Classic was chosen: the existing hand-over opens the Legacy window
                break;
            }
            case 606: laneC.openShortcuts(foxsdr::slintsystem::keyTableFromConfig(duties.interfaceHalf().keyBindings)); break;   // U10
            case 607: laneC.openRecordings(); break;                                   // P11
            case 610: if (laneXp) { laneXp->openHelp(); } break;                       // lane X, G5-14
            case 611: if (tourp) { tourp->startByHand(); } break;                      // the first-launch tour
            case 650: publisher.openSkyPage(); break;                                  // screen lane J, M8
            case 651: publisher.openAntennaPage(); break;                              // screen lane J, Q7a
            case 111: face = Face::Nixie; applyFace(); break;
            case 112: face = Face::Drum; applyFace(); break;
            case 113: face = Face::Plain; applyFace(); break;
            case 201: case 202: case 203: traceMode = id - 201; ui->set_trace_mode(traceMode); resetTrace(selected().traceState); keepScreenChoices(); break;
            case 204: resetTrace(selected().traceState); break;
            case 206: traceMode = 3; ui->set_trace_mode(3); resetTrace(selected().traceState); keepScreenChoices(); break;   // persistence (lane S1)
            case 221: case 222: case 223: persistenceDecayIdx = id - 221; break;
            case 207: traceMode = 4; ui->set_trace_mode(4); resetTrace(selected().traceState); keepScreenChoices(); break;   // min hold (lane B, S5)
            case 411: selected().ab.setA(menuHz); break;   // lane B (S21)
            case 412: selected().ab.setB(menuHz); break;
            case 413: selected().ab.clear(); break;
            case 1993: handoverHost.choose(); break;   // engine fixes 7
            case 1990: case 1991: layoutNote.clear(); layoutNoteBad = false; layoutRenaming = -1; ui->global<LayoutsModel>().set_open(true); publishLayouts(); break;
            case 211: case 212: case 213: case 214: case 215: case 216: case 217: {
                const double presets[7] = {0.1, 0.2, 0.5, 1.0, 2.0, 5.0, 10.0};
                averageLengthS = presets[id - 211];
                break;
            }
            case 301: chooseRange(false); break;
            case 302: chooseRange(true); break;
            case 305: traceMode = 0; ui->set_trace_mode(0); resetTrace(selected().traceState); chooseRange(false); break;   // (chooseRange keeps the trace mode with the switch)
            case 401: dropMarkerAt(menuHz); break;
            case 402: if (menuMarkerNear >= 0) { FoxCommand c = op(FOXAPP_OP_MARKER_REMOVE); c.ival[0] = static_cast<int64_t>(lists.markers[static_cast<std::size_t>(menuMarkerNear)].id); submit(c); } break;
            case 403: toolsBank.openMarkers(); break;
            case 404: ui->global<ToolsEvents>().invoke_markers_copy(); break;
            case 406: submit(op(FOXAPP_OP_MARKER_CLEAR)); break;
            case 601: ui->set_about_open(true); break;
            case 660: vehicle.request(false); break;   // vehicle mode (CV1c): the notice first, where today's text has not been ticked
            case 602: {   // Key bindings: the section is far down the SYSTEM bank, so it is scrolled to and marked, as a search row does (0.99.122)
                bankIndex = 4; ui->set_bank_index(4); openSections[4].insert(5); ui->set_rail_folded(false);
                foxsdr::slintfind::Reveal::Want want;
                want.region = foxsdr::slintfind::Reveal::Region::Panel;
                want.section = cascade::i18n::tr("Key bindings");
                findReveal.start(std::move(want));
                break;
            }
            case 603: ui->invoke_shortcut(ss("screenshot")); break;
            case 604: slint::quit_event_loop(); break;
            case 605: if (helpSeam) { ++helpOpened; helpUrlOverride = foxsdr::slintgaps::manualUrl(); } else { helpOpened += foxsdr::slintgaps::openUrl(foxsdr::slintgaps::manualUrl()) ? 1 : 0; } break;   // item 10: the manual, in the default browser
            case 701: case 702: case 703: case 704: case 705: case 706: case 707: case 708: setMode(demodOfIndex(id - 701)); break;
            default:
                if (id >= 1000 && id < 1000 + 64) {   // a layout of the Layouts menu
                    const std::vector<foxsdr::slintlayouts::Layout> all = layoutBook.all();
                    if (static_cast<std::size_t>(id - 1000) < all.size()) { applyLayoutNamed(all[static_cast<std::size_t>(id - 1000)].name); }
                    break;
                }
                if (id >= 9000 && id < 9000 + 64) {   // a name of a "+N" tab: tune to that mark (the radio the tab is on is selected first)
                    const std::size_t k = static_cast<std::size_t>(id - 9000);
                    if (k < markTabItems.size()) {
                        if (markTabRadio > 0) { selectRadio(markTabRadio); }
                        setFrequency(markTabItems[k].second);
                    }
                    break;
                }
                if (id >= 501 && id <= 509) {
                    tuneStepHz = kTuneSteps[static_cast<std::size_t>(id - 501)].second;
                    ui->set_tune_step_text(ss(tuneStepLabel(tuneStepHz)));
                    keepScreenChoices();
                }
                break;
        }
    });
    ui->on_menu_slider_changed([&](int id, float v) {
        if (id == 218) { averageLengthS = 0.05 * std::pow(200.0, std::clamp(static_cast<double>(v), 0.0, 1.0)); }
        if (id == 303 && rangeManual) { FoxCommand c = op(FOXAPP_OP_SET_DISPLAY_MIN); c.num[0] = -160.0 + 140.0 * v; submit(c); }
        if (id == 304 && rangeManual) { FoxCommand c = op(FOXAPP_OP_SET_DISPLAY_MAX); c.num[0] = -100.0 + 120.0 * v; submit(c); }
        if ((id == 303 || id == 304) && rangeManual) {   // the menu's Floor and Ceiling are the user's own pair, as the Display body's are: kept with it (the other end gives way as the engine's does)
            cascade::core::AppConfig half = duties.interfaceHalf();
            const cascade::core::DbPair p = cascade::core::clampManualRange(static_cast<float>(id == 303 ? -160.0 + 140.0 * v : state.dbMin),
                                                                           static_cast<float>(id == 304 ? -100.0 + 120.0 * v : state.dbMax), id == 303);
            half.dbMin = p.floorDb;
            half.dbMax = p.ceilingDb;
            (void)duties.saveInterfaceHalf(half);
        }
    });

    // ======== LANE B (docs/multi-radio-records/screen-b.md): the Display body's waterfall and trace rows, the strength key's colours, a bookmark's name as a key, the compact window ========
    const auto eachRadio = [&](const auto& fn) { for (int k = 0; k < kMaxRadios; ++k) { if (radios.exists(k)) { fn(radios.at(k)); } } };
    const auto selectItems = [](const std::vector<std::string>& labels) {
        std::vector<SelectItem> v;
        for (std::size_t i = 0; i < labels.size(); ++i) { v.push_back(SelectItem{ss(labels[i]), ss(std::to_string(i)), true, ss("")}); }
        return std::make_shared<slint::VectorModel<SelectItem>>(std::move(v));
    };
    struct ZoomChoice { std::string label; double centreHz, spanHz; std::string key; };   // key: how the pick is kept across a restart (screenlook_logic.hpp; "" the full span)
    const auto zoomChoices = [&]() {   // S25: the full span, the bands over the baseband, the tuned frequency's surroundings
        std::vector<ZoomChoice> z;
        RadioView& rv = selected();
        const double full = rv.fullSpan(), lo = rv.fullCentre() - full / 2.0, hi = rv.fullCentre() + full / 2.0;
        z.push_back({cascade::i18n::tr("Full span"), 0.0, 0.0, std::string()});
        for (const auto& b : lists.bands) {
            if (b.stopHz < lo || b.startHz > hi || z.size() > 12) { continue; }
            const double a = std::max(b.startHz, lo), c = std::min(b.stopHz, hi);
            if (c - a < 1.0) { continue; }
            z.push_back({b.name, 0.5 * (a + c), c - a, foxsdr::slintscreen::zoomKeyOfBand(b.name)});
        }
        for (const double w : {50e3, 200e3, 2e6}) {
            if (w >= full * 0.999) { continue; }
            const double tuned = std::clamp(rv.state.tunedHz, lo + w / 2.0, hi - w / 2.0);
            z.push_back({cascade::core::formatText(cascade::i18n::tr("Tuned frequency, %s wide"), w >= 1e6 ? fmt("%.0f MHz", w / 1e6).c_str() : fmt("%.0f kHz", w / 1e3).c_str()), tuned, w, foxsdr::slintscreen::zoomKeyAroundTuned(w)});
        }
        return z;
    };
    const auto publishLook = [&] {
        auto& g = ui->global<SpectrumLook>();
        std::vector<std::string> pal, spd, stp, trc, shp, pks, zms;
        for (int i = 0; i < foxsdr::slintextras::kPaletteCount; ++i) {
            static const char* const names[foxsdr::slintextras::kPaletteCount] = {FOX_TR_NOOP("Classic"), FOX_TR_NOOP("Deep sea"), FOX_TR_NOOP("Ember"), FOX_TR_NOOP("Slate"), FOX_TR_NOOP("Spectrum"), FOX_TR_NOOP("Blue-yellow safe"), FOX_TR_NOOP("Viridis"), FOX_TR_NOOP("Magma"), FOX_TR_NOOP("Plasma"), FOX_TR_NOOP("Inferno"), FOX_TR_NOOP("Cividis"), FOX_TR_NOOP("Turbo")};
            pal.push_back(cascade::i18n::tr(names[i]));
        }
        for (int i = 0; i < foxsdr::slintextras::kSpeedCount; ++i) {
            const double lps = foxsdr::slintextras::speedLinesPerSecond(i);
            spd.push_back(lps <= 0.0 ? std::string(cascade::i18n::tr("Every frame")) : lps == 1.0 ? std::string(cascade::i18n::tr("1 line/s")) : lps > 1.0 ? cascade::core::formatText(cascade::i18n::tr("%.0f lines/s"), lps) : lps > 1.0 / 59.0 ? cascade::core::formatText(cascade::i18n::tr("1 line every %.0f s"), 1.0 / lps) : std::string(cascade::i18n::tr("1 line every minute")));
        }
        stp = {cascade::i18n::tr("Age (seconds ago)"), cascade::i18n::tr("Clock time, UTC"), cascade::i18n::tr("Clock time, local")};
        trc = {cascade::i18n::tr("Normal"), cascade::i18n::tr("Peak hold"), cascade::i18n::tr("Average"), cascade::i18n::tr("Persistence"), cascade::i18n::tr("Min hold")};
        shp = {cascade::i18n::tr("Line"), cascade::i18n::tr("Filled"), cascade::i18n::tr("Bars")};
        pks = {cascade::i18n::tr("Off"), cascade::core::formatText(cascade::i18n::tr("%d strongest"), 3), cascade::core::formatText(cascade::i18n::tr("%d strongest"), 5), cascade::core::formatText(cascade::i18n::tr("%d strongest"), 8)};
        for (const auto& c : zoomChoices()) { zms.push_back(c.label); }
        g.set_palettes(selectItems(pal)); g.set_palette_index(paletteIdx);
        g.set_speeds(selectItems(spd)); g.set_speed_index(speedIdx);
        g.set_stamps(selectItems(stp)); g.set_stamp_index(stampMode);
        g.set_traces(selectItems(trc)); g.set_trace_index(traceMode);
        g.set_shapes(selectItems(shp)); g.set_shape_index(traceShape);
        g.set_peak_counts(selectItems(pks)); g.set_peak_index(peakIdx);
        g.set_zooms(selectItems(zms)); g.set_zoom_index(zoomIdx);
        g.set_snr(lookSnr); g.set_channel_power(lookPower); g.set_tracker(lookTrack); g.set_history(lookHistory);
        g.set_reference_shown(lookRefShown); g.set_reference_set(selected().reference.set); g.set_compact(lookCompact);
        g.set_status(ss(lookStatus));
    };
    const auto applyPalette = [&] {   // the strength key under the waterfall shows the map the host paints with
        auto& w = ui->global<WaterfallLook>();
        w.set_custom(paletteIdx != 0);
        slint::SharedPixelBuffer<slint::Rgba8Pixel> ramp(256, 1);
        const auto& t = foxsdr::slintextras::paletteTable(paletteIdx);
        for (std::size_t i = 0; i < 256; ++i) { ramp.begin()[i] = slint::Rgba8Pixel{t[i].r, t[i].g, t[i].b, 255}; }
        w.set_ramp(slint::Image(ramp));
    };
    // A pick of the Band zoom box put on the selected radio's picture (the box's own pick, and the saved pick put back at the start).
    const auto showZoomChoice = [&](RadioView& rv, const ZoomChoice& z, int i) {
        if (z.spanHz <= 0.0 || z.spanHz >= rv.fullSpan() * 0.999) { rv.resetView(); }
        else { rv.view = {z.centreHz, std::max(z.spanHz, std::max(1.0, rv.state.sampleRateHz / 1000.0))}; }
        zoomIdx = i;
    };
    // The user put the picture back to the full span (the Zoom reset key, a double click, the shortcut): the Band zoom box says so, and a restart does not zoom again.
    const auto zoomWentFull = [&] {
        zoomRestore.cancel();
        if (zoomIdx == 0 && zoomPick.empty()) { return; }
        zoomIdx = 0;
        zoomPick.clear();
        keepScreenChoices();
        publishLook();
    };
    {
        auto& g = ui->global<SpectrumLook>();
        g.on_palette_picked([&](int i) { paletteIdx = std::clamp(i, 0, foxsdr::slintextras::kPaletteCount - 1); applyPalette(); eachRadio([&](RadioView& rv) { rv.wells.picture.assign(rv.wells.picture.size(), Rgba{0x06, 0x07, 0x0a, 255}); rv.wfHistory.clear(); rv.sinceSeq = 0; }); keepScreenChoices(); publishLook(); });
        g.on_speed_picked([&](int i) { speedIdx = std::clamp(i, 0, foxsdr::slintextras::kSpeedCount - 1); eachRadio([&](RadioView& rv) { rv.pacer.reset(); }); keepScreenChoices(); publishLook(); });
        g.on_stamps_picked([&](int i) { stampMode = std::clamp(i, 0, 2); keepScreenChoices(); publishLook(); });
        g.on_trace_picked([&](int i) { traceMode = std::clamp(i, 0, 4); ui->set_trace_mode(traceMode); resetTrace(selected().traceState); keepScreenChoices(); publishLook(); });
        g.on_shape_picked([&](int i) { traceShape = std::clamp(i, 0, 2); keepScreenChoices(); publishLook(); });
        g.on_peaks_picked([&](int i) { peakIdx = std::clamp(i, 0, 3); keepScreenChoices(); publishLook(); });
        g.on_zoom_picked([&](int i) {
            const auto z = zoomChoices();
            if (i < 0 || static_cast<std::size_t>(i) >= z.size()) { return; }
            RadioView& rv = selected();
            rv.lastBandDragTick = tickNo;   // the hand has the picture for a moment (no follow-the-retune)
            showZoomChoice(rv, z[static_cast<std::size_t>(i)], i);
            zoomPick = z[static_cast<std::size_t>(i)].key;
            zoomRestore.cancel();
            keepScreenChoices();
            publishLook();
        });
        g.on_snr_toggled([&](bool v) { lookSnr = v; publishLook(); });
        g.on_channel_power_toggled([&](bool v) { lookPower = v; publishLook(); });
        g.on_tracker_toggled([&](bool v) { lookTrack = v; eachRadio([&](RadioView& rv) { rv.tracker.reset(); }); publishLook(); });
        g.on_history_toggled([&](bool v) { lookHistory = v; publishLook(); });
        g.on_reference_save([&] {
            RadioView& rv = selected();
            if (rv.frame.empty() || !(rv.lastInfo.spanHz > 0)) { lookStatus = cascade::i18n::tr("There is no spectrum to save."); }
            else { rv.reference.save(rv.frame.data(), rv.frame.size(), rv.lastInfo.centreHz, rv.lastInfo.spanHz); lookRefShown = true; lookStatus = cascade::i18n::tr("The trace is saved as the reference."); }
            publishLook();
        });
        g.on_reference_toggled([&](bool v) { lookRefShown = v; publishLook(); });
        g.on_reference_clear([&] { selected().reference.clear(); lookStatus.clear(); publishLook(); });
        g.on_history_save([&] {
            RadioView& rv = selected();
            if (rv.history.samples().empty()) { lookStatus = cascade::i18n::tr("There is no signal history: switch on a readout or the graph first."); publishLook(); return; }
            const foxsdr::slintexport::Outcome o = foxsdr::slintexport::saveText((std::filesystem::path(exportBase()) / "foxsdr-signal-history").string(), exportBase(), rv.history.csv(cascade::core::formatText("radio %d", rv.slot + 1)), "csv");
            lookStatus = o.ok ? cascade::core::formatText(cascade::i18n::tr("Saved %s"), o.path.c_str()) : cascade::core::formatText(cascade::i18n::tr("The file could not be written: %s"), o.error.c_str());
            lookHistoryPath = o.ok ? o.path : std::string();
            publishLook();
        });
        g.on_compact_toggled([&](bool v) {
            if (v == lookCompact) { return; }
            lookCompact = v;
            ui->set_compact_forced(v);   // the compact strip and the radios' bar whatever the width (the panel is left as it is: it holds this very tick)
            publishLook();
        });
    }
    ui->global<SpectrumEvents>().on_band_clicked([&](int r, int i) {   // lane CH1: a press on the name of a band with a channel plan enters the plan there
        RadioView& rv = r > 0 ? radios.at(r - 1) : selected();
        if (!channelsp || i < 0 || i >= static_cast<int>(rv.fig.ribbon.size())) { return; }
        const auto& b = rv.fig.ribbon[static_cast<std::size_t>(i)];
        if (!b.action.empty()) { channelsp->bandClicked(r, b.label, b.loHz, b.hiHz); }
    });
    ui->global<SpectrumEvents>().on_bookmark_clicked([&](int r, int i) {   // S23: a click on a bookmark's name on the spectrum tunes to it
        RadioView& rv = r > 0 ? radios.at(r - 1) : selected();
        if (i < 0 || static_cast<std::size_t>(i) >= rv.fig.bookmarkHz.size()) { return; }
        if (r > 0) { selectRadio(r); }
        setFrequency(rv.fig.bookmarkHz[static_cast<std::size_t>(i)], FOXAPP_TUNE_FROM_BOOKMARK);
    });
    ui->global<SpectrumEvents>().on_pinch([&](int r, float factor, float aboutFrac) {   // S27: a pinch zooms the radio's picture about the point between the fingers
        RadioView& rv = r > 0 ? radios.at(r - 1) : selected();
        if (!(factor > 0.2f && factor < 5.0f)) { return; }
        rv.lastBandDragTick = tickNo;
        rv.zoom(static_cast<double>(factor), static_cast<double>(std::clamp(aboutFrac, 0.0f, 1.0f)));
    });
    ui->global<SpectrumEvents>().on_panned([&](int r, float dx) {   // S2, G2-27: one finger dragged over the plot pans the radio's picture, as a drag over the waterfall does
        RadioView& rv = r > 0 ? radios.at(r - 1) : selected();
        rv.lastBandDragTick = tickNo;
        rv.pan(static_cast<double>(dx));
    });
    ui->global<SpectrumEvents>().set_touch_test(bounded.bounded() && std::getenv("FOXSDR_S2_TOUCH_TEST") != nullptr);   // TEST ONLY: a mouse drag is taken for a finger (a script cannot make a touch id)
    applyPalette();
    publishLook();

    // ---- the strip ----
    ui->on_stop_clicked([&] { FoxCommand c = op(FOXAPI_OP_RUN); c.ival[0] = (state.flags & FOXAPI_RX_RUNNING) ? 0 : 1; submit(c); });
    ui->on_nudge([&](int digit, int dir) { stepTune(dir, laneC.stepLocked() ? tuneStepHz : stepOfDigit(digit)); });   // T3: with the step locked every digit steps by the Tune step
    ui->on_edit_requested([&] { ui->set_editor_text(ss(wsMemory.saved().dotStyle == 1 ? foxsdr::slintgaps::dottedFrequencyText(state.tunedHz, 1) : fmt("%.6f", state.tunedHz / 1e6))); ui->set_editing(true); });
    ui->on_typed([&](slint::SharedString text) {
        double hz = 0;
        bool ambiguousComma = false;
        if (foxsdr::slintgaps::parseTypedFrequencyHz(std::string(text), hz, &ambiguousComma)) { setFrequency(hz, FOXAPP_TUNE_FROM_TYPED); }
        else if (channelsp && channelsp->typedInFrequencyBox(std::string(text))) {}   // lane CH1: "cb19", "pmr 8", "ch 16" (a channel that is not there says so under the counter)
        else if (ambiguousComma) { noteText = foxsdr::slinthost::typedCommaSentence(); noteTick = tickNo; }   // "14,200" on a dot locale: refused, with the plain sentence under the counter (owner decision 73)
        else { std::fprintf(stderr, "foxsdr-slint: could not read frequency \"%s\"\n", text.data()); }
        ui->set_editing(false);
    });
    ui->on_edit_cancelled([&] { ui->set_editing(false); });
    // THE PADLOCK BY THE COUNTER (slint-gaps.md item 3): the selected radio's lock, saved with the workspace; the table every publisher holds refuses the radio's tuning while it is on
    ui->on_lock_toggled([&] {
        auto& lk = foxsdr::slintgaps::FrequencyLock::instance();
        const int r = std::clamp(workspace.selectedRadio(), 1, 8);
        const std::uint32_t m = lk.mask() ^ (1u << (r - 1));
        lk.setMask(m);
        if (wsMemory.setLocked(m)) { wsSaveSince = static_cast<long>(tickNo); }
    });
    // THE COUNTER'S DIGIT GROUPING (item 2): the Display body's pick, saved with the workspace (`dg=`)
    ui->global<SystemEvents>().on_display_digit_grouping([&](int i) { if (wsMemory.setDotStyle(i == 1 ? 1 : 0)) { wsSaveSince = static_cast<long>(tickNo); } });
    systemBank.setDigitGroupingSource([&] { return wsMemory.saved().dotStyle; });
    ui->global<SystemEvents>().on_display_high_contrast([&](bool on) { if (wsMemory.setHighContrast(on)) { wsSaveSince = static_cast<long>(tickNo); } });
    systemBank.setHighContrastSource([&] { return wsMemory.saved().highContrast; });
    // A FILE DROPPED ON THE WINDOW (item 8; the classic's submitPendingDrop): a WAV is a recording to play, an XML or CSV a frequency list to import, anything else is refused with a note under the counter.
    // The OS drop reaches this through gaps_win's drop target; a bounded run calls it directly (FOXSDR_SLINT_DROP=<tick>:<path>[;...]) because a real drag cannot be scripted.
    handleDrop = [&](const std::string& path) {
        // a bounded run's seam for a meter's right-click menu (a popup's rows are not reachable by label): FOXSDR_SLINT_DROP=<tick>:meter:<which>:<style>
        if (path.rfind("meter:", 0) == 0) { int which = 0, style = 0; if (std::sscanf(path.c_str(), "meter:%d:%d", &which, &style) == 2) { ui->global<MeterPanel>().invoke_style_picked(which, style); } return; }
        switch (foxsdr::slintgaps::classifyDrop(path)) {
            case foxsdr::slintgaps::DropKind::IqRecording: signalBank.openDroppedRecording(path); ++dropsTaken; dropNote = "recording"; break;
            case foxsdr::slintgaps::DropKind::FrequencyList: signalBank.importDroppedList(path); ++dropsTaken; dropNote = "list"; break;
            default: ++dropsRefused; dropNote = cascade::i18n::tr("That file is neither a recording nor a frequency list."); noteText = dropNote; noteTick = tickNo; break;
        }
    };
    // THE TOOLKIT'S OWN DROP TARGET (main.slint's DropArea): the route off Windows, where gaps_win installs none. A drag is accepted only when it carries file paths, and the first path is handled
    // exactly as the Windows drop target's is. A drag that carries no file (a piece of text, a picture) is refused, so the pointer shows it will not drop.
    ui->on_file_drop_can([&](const slint::language::DropEvent& e) {
        if (e.data.has_file_paths()) { return slint::language::DragAction::Copy; }
        ++dropEventsRefused;
        return slint::language::DragAction::None;
    });
    ui->on_file_dropped([&](const slint::language::DropEvent& e) {
        const auto paths = e.data.file_paths();
        if (!paths || paths->empty() || !handleDrop) { return; }
        const std::u8string u = paths->front().u8string();
        handleDrop(std::string(u.begin(), u.end()));
    });
#if !defined(_WIN32)
    dropInstalled = true;   // the toolkit's target is what takes a drop here
#endif
    ui->on_counter_menu_requested([&](float x, float y) { openMenu(MenuKind::Counter, x, y); });
    ui->on_mode_selected([&](int i) { setMode(demodOfIndex(i)); });
    ui->on_mode_picker_requested([&](float x, float y) { openMenu(MenuKind::Modes, x, y); });
    ui->on_squelch_changed([&](float v) {
        if (toolsBank.models().airband.listening && toolsBank.models().airband.here) { ui->global<ToolsEvents>().invoke_airband_squelch(v); return; }   // while the Airband monitor listens ON THE SELECTED RADIO the dial is the monitor's squelch (the classic deck's rule; AB1, 0.99.121: a monitor on another radio leaves this radio's dial its own)
        setSquelch(squelchDbFromNorm(v));
    });
    ui->on_squelch_auto_clicked([&] { setSquelch(squelchAuto(state.squelchDb) ? -85.0 : -200.0); });
    ui->on_volume_changed([&](float v) { setVolume(v); });
    ui->on_gain_changed([&](float v) {
        if (!lists.haveGain) { return; }
        FoxCommand c = op(FOXAPI_OP_SET_GAIN); std::snprintf(c.text, sizeof(c.text), "%s", lists.gainStage.c_str());
        c.num[0] = cascade::core::snapGainDb(lists.gainMin + (lists.gainMax - lists.gainMin) * v, lists.gainMin, lists.gainMax, lists.gainStep); submit(c, static_cast<std::uint32_t>(radios.selected) + 1u);   // aimed at the radio whose stage name this is
    });
    ui->on_gain_auto_clicked([&] { FoxCommand c = op(FOXAPI_OP_SET_DEVICE_AGC); c.ival[0] = (state.flags & FOXAPI_RX_DEVICE_AGC) ? 0 : 1; submit(c); });
    // (the bias tee's two callbacks - on -> off at once, and the question's "Turn it on" with the radio the question named - are the signal publisher's: signal_publish.cpp wire())
    // ONE "Stop plugin" PRESS (lane MU1): the status bar's single key stops the plugins holding the sound AND the decoders denied part of the stream, each once - the owner's
    // DAB radio was both at the same moment, and two keys with one name is not "one obvious press".
    const auto stopPlugins = [&](bool holders) {
        std::vector<std::string> keys;
        if (holders) { keys = lists.muteCauses; }
        std::string text;
        if (world.fact("fact.plugin.starved", text)) { for (const auto& d : cascade::gui::parseStarvedFact(text)) { keys.push_back(d.key); } }
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        for (const auto& name : keys) { FoxCommand c = op(FOXAPI_OP_DECODER_STOP); std::snprintf(c.text, sizeof(c.text), "%s", name.c_str()); submit(c); }
    };
    ui->on_stop_muting_plugin([&] { stopPlugins(true); });
    ui->on_stop_starved_plugin([&] { stopPlugins(false); });   // the "missed part of the signal" note's key (shown when nothing else is offering one): the decoders it names
    ui->on_open_updates_store([&] { publisher.openStorePage(); });   // the status bar's "N plugin updates available" - Open (lane G)
    ui->on_retune_go_back([&] { submit(op(FOXAPP_OP_RETUNE_UNDO)); });   // "Retuned for X" - Go back (lane E18)

    // ---- SCREEN LANE K (docs/multi-radio-records/screen-k.md): the Settings and backup, Performance, Accessibility, Community and Spectrum tools sections, the first-run setup, the Matrix ----
    {
        foxsdr::slintlanek::LaneKPublisher::Env e;
        e.ui = &*ui;
        e.api = api;
        e.session = session;
        const std::filesystem::path settingsFolder = configPath.empty() ? std::filesystem::path() : std::filesystem::path(configPath).parent_path();
        e.settingsDir = settingsFolder.string();
        {
            const char* local = std::getenv("LOCALAPPDATA");
            e.dataDir = (local != nullptr && *local != '\0') ? (std::filesystem::path(local) / "FoxSDR").string() : std::string();
        }
        e.exportsDir = settingsFolder.empty() ? std::string() : (settingsFolder / "exports").string();
        e.version = cascade::versionString();
        e.bounded = bounded.bounded();
        e.firstRun = false;   // 0.99.122: a new person gets the first-time setup, never the old welcome box
        e.restoredFrom = restored.restoredFrom;   // the settings came back from a dated copy: the window says so once (review core-1 finding 2)
        e.submit = [&](const FoxCommand& c, std::uint32_t radio) { submit(c, radio); };
        e.nowMs = [] { return static_cast<double>(nowMs()); };
        e.unixNow = [] { return static_cast<std::int64_t>(std::time(nullptr)); };
        e.selectedRadio = [&] { return workspace.selectedRadio(); };
        e.soloRadio = [&] { return soloRadio; };
        e.matrix = [&] {
            std::vector<foxsdr::slintlanek::MatrixInput> v;
            for (int k = 0; k < kMaxRadios; ++k) {
                if (!workspace.occupied(k) || !deckHave[static_cast<std::size_t>(k)]) { continue; }   // every open radio's last state, as the strip and the mix read them (a hidden radio's picture is not read)
                const FoxReceiverState& st = deckStates[static_cast<std::size_t>(k)];
                foxsdr::slintlanek::MatrixInput m;
                m.slot = k;
                m.running = (st.flags & FOXAPI_RX_RUNNING) != 0;
                m.tunedHz = st.tunedHz;
                m.demod = st.demodMode;
                m.signalDb = st.signalDb;
                m.sMeter = st.sMeter;
                m.muted = (st.flags & FOXAPI_RX_MUTED) != 0;
                v.push_back(m);
            }
            return v;
        };
        e.baseSkin = [&] {
            Skin sk = skinValueOf(skinNow);
            sk.digit_face = face == Face::Nixie ? DigitFace::Nixie : face == Face::Drum ? DigitFace::Drum : DigitFace::Plain;
            return sk;
        };
        e.quit = [] { slint::quit_event_loop(); };
        // TEST SEAM (bounded run only): FOXSDR_SLINT_PERF_HOLD_MS=<ms> makes the GPU counter read take that long, ONCE (a counter service that hangs): the window thread must not notice
        if (const char* hold = std::getenv("FOXSDR_SLINT_PERF_HOLD_MS"); hold != nullptr && bounded.bounded() && std::atoi(hold) > 0) {
            const int holdMs = std::atoi(hold);
            e.resourceSources = [holdMs] {
                auto src = cascade::core::sys::realResourceSources();
                src.gpuInstances = [holdMs, real = src.gpuInstances, held = std::make_shared<bool>(false)](std::vector<cascade::core::sys::GpuInstance>& out) {
                    if (!*held) { *held = true; std::this_thread::sleep_for(std::chrono::milliseconds(holdMs)); }
                    return real ? real(out) : false;
                };
                return src;
            };
        }
        laneKp = std::make_unique<foxsdr::slintlanek::LaneKPublisher>(std::move(e));
        laneKp->wire();
    }
    // ---- SCREEN LANE L (docs/multi-radio-records/screen-l.md): eleven sections after lane K's, the controls of what the wiring lanes built ----
    {
        foxsdr::slintlanel::LaneLPublisher::Env e;
        e.ui = &*ui;
        e.api = api;
        e.session = session;
        e.bounded = bounded.bounded();
        e.submit = [&](const FoxCommand& cin, std::uint32_t radio, const std::string* longText) {
            foxsdr::slintlanel::SubmitOutcome out;
            FoxCommand c = cin;
            c.structSize = sizeof(c);
            aimAt(c, radio);
            FoxSubmitResult r{}; r.structSize = sizeof(r);
            const bool useLong = longText != nullptr && FOXAPI_HAS(api, submit_text);
            const int32_t rc = useLong ? api->submit_text(session, &c, longText->data(), static_cast<uint32_t>(longText->size()), &r) : api->submit(session, &c, 1, &r);
            if (rc < 0) { out.status = rc; out.message = cascade::i18n::tr("The engine would not take that command."); return out; }
            out.status = r.status;
            out.ticket = r.ticket;
            if (r.status == FOXAPI_BUSY) { out.message = cascade::i18n::tr("The engine is busy: try again in a moment."); }
            return out;
        };
        e.selectedRadio = [&] { return workspace.selectedRadio(); };
        e.radioCount = [&] { int n = 0; for (int k = 0; k < kMaxRadios; ++k) { if (workspace.occupied(k)) { ++n; } } return n; };
        e.setupModules = [&] { return setupGuide->modules(); };
        e.openSetup = [&](const std::string& file) { (void)setupGuide->open(file); };
        e.sourceKind = [&] { return netKindPick; };   // lane UB1: the type under "Network radios" is remembered
        e.keepSourceKind = [&](const std::string& id) { netKindPick = id; keepScreenChoices(); };
        e.openNetworkRadio = [&](const std::string& id) { if (netRadioSetup) { (void)netRadioSetup->open(id, foxsdr::slintnetradio::Mode::Source, 0); } };   // lane HF1
        laneLp = std::make_unique<foxsdr::slintlanel::LaneLPublisher>(std::move(e));
        laneLp->wire();
    }
    // ---- lane CH1: the "Channels" control beside the tuned frequency (channels_publish.hpp). Its commands go the strip's own way, so the padlock refuses them. ----
    {
        foxsdr::slintchannels::ChannelsPublisher::Env e;
        e.ui = &*ui;
        e.api = api;
        e.session = session;
        e.submit = [&](const FoxCommand& c, std::uint32_t radio) { submit(c, radio); };
        e.selectedRadio = [&] { return workspace.selectedRadio(); };
        e.tunedHz = [&](int radio) {
            if (radio == workspace.selectedRadio()) { return state.tunedHz; }
            const int k = std::clamp(radio - 1, 0, kMaxRadios - 1);
            return deckHave[static_cast<std::size_t>(k)] ? deckStates[static_cast<std::size_t>(k)].tunedHz : 0.0;
        };
        e.note = [&](const std::string& s) { noteText = s; noteTick = tickNo; };
        e.openMenu = [&](std::vector<MenuEntry> m, float x, float y) {
            menuKind = MenuKind::Channels;
            ui->set_menu_open_sub(-1);
            ui->set_menu_entries(std::make_shared<slint::VectorModel<MenuEntry>>(std::move(m)));
            ui->invoke_open_menu(x, y);
        };
        e.openSubmenu = [&](std::vector<MenuEntry> m, int parent, float x, float y) {
            ui->set_sub_entries(std::make_shared<slint::VectorModel<MenuEntry>>(std::move(m)));
            ui->set_menu_open_sub(parent);
            ui->invoke_open_submenu(x, y);
        };
        e.openHelp = [&] { if (laneXp) { laneXp->openHelpTopic("channels"); } };
        channelsp = std::make_unique<foxsdr::slintchannels::ChannelsPublisher>(std::move(e));
        channelsp->wire();
    }
    // ---- SCREEN LANE M (docs/multi-radio-records/screen-m.md): the controls of the wiring second passes, each in the section the person looks in ----
    {
        foxsdr::slintlanem::LaneMPublisher::Env e;
        e.ui = &*ui;
        e.api = api;
        e.session = session;
        e.bounded = bounded.bounded();
        e.submit = [&](const FoxCommand& cin, std::uint32_t radio, const std::string* longText) {
            foxsdr::slintlanem::SubmitOutcome out;
            FoxCommand c = cin;
            c.structSize = sizeof(c);
            aimAt(c, radio);
            FoxSubmitResult r{}; r.structSize = sizeof(r);
            const bool useLong = longText != nullptr && FOXAPI_HAS(api, submit_text);
            const int32_t rc = useLong ? api->submit_text(session, &c, longText->data(), static_cast<uint32_t>(longText->size()), &r) : api->submit(session, &c, 1, &r);
            if (rc < 0) { out.status = rc; out.message = cascade::i18n::tr("The engine would not take that command."); return out; }
            out.status = r.status;
            out.ticket = r.ticket;
            if (r.status == FOXAPI_BUSY) { out.message = cascade::i18n::tr("The engine is busy: try again in a moment."); }
            return out;
        };
        e.selectedRadio = [&] { return workspace.selectedRadio(); };
        e.filePositionSec = [&] { return lastFilePositionSec; };
        laneMp = std::make_unique<foxsdr::slintlanem::LaneMPublisher>(std::move(e));
        laneMp->wire();
    }
    // ---- SCREEN LANE S1 (wave 8, docs/multi-radio-records/screen-s1-signal.md): the receive controls the engine had commands for, in the SIGNAL sections the person looks in ----
    {
        foxsdr::slints1::S1Publisher::Env e;
        e.ui = &*ui;
        e.api = api;
        e.session = session;
        e.bounded = bounded.bounded();
        e.submit = [&](const FoxCommand& cin, std::uint32_t radio, const std::string* longText) {
            foxsdr::slints1::SubmitOutcome out;
            FoxCommand c = cin;
            c.structSize = sizeof(c);
            aimAt(c, radio);
            FoxSubmitResult r{}; r.structSize = sizeof(r);
            const bool useLong = longText != nullptr && FOXAPI_HAS(api, submit_text);
            const int32_t rc = useLong ? api->submit_text(session, &c, longText->data(), static_cast<uint32_t>(longText->size()), &r) : api->submit(session, &c, 1, &r);
            if (rc < 0) { out.status = rc; out.message = cascade::i18n::tr("The engine would not take that command."); return out; }
            out.status = r.status;
            out.ticket = r.ticket;
            if (r.status == FOXAPI_BUSY) { out.message = cascade::i18n::tr("The engine is busy: try again in a moment."); }
            return out;
        };
        e.selectedRadio = [&] { return workspace.selectedRadio(); };
        laneS1p = std::make_unique<foxsdr::slints1::S1Publisher>(std::move(e));
        laneS1p->wire();
    }
    // ---- SCREEN LANE S2 (docs/multi-radio-records/screen-s2.md): the spectrum and tuning controls a person could not reach ----
    {
        foxsdr::slints2::LaneS2Publisher::Env e;
        e.ui = &*ui;
        e.api = api;
        e.session = session;
        e.bounded = bounded.bounded();
        e.configDir = configPath.empty() ? std::string() : std::filesystem::path(configPath).parent_path().string();
        e.submit = [&](const FoxCommand& cin, std::uint32_t radio, const std::string* longText) {
            foxsdr::slints2::SubmitOutcome out;
            FoxCommand c = cin;
            c.structSize = sizeof(c);
            aimAt(c, radio);
            FoxSubmitResult r{}; r.structSize = sizeof(r);
            const bool useLong = longText != nullptr && FOXAPI_HAS(api, submit_text);
            const int32_t rc = useLong ? api->submit_text(session, &c, longText->data(), static_cast<uint32_t>(longText->size()), &r) : api->submit(session, &c, 1, &r);
            if (rc < 0) { out.status = rc; out.message = cascade::i18n::tr("The engine would not take that command."); return out; }
            out.status = r.status;
            out.ticket = r.ticket;
            if (r.status == FOXAPI_BUSY) { out.message = cascade::i18n::tr("The engine is busy: try again in a moment."); }
            return out;
        };
        e.selectedRadio = [&] { return workspace.selectedRadio(); };
        e.zoomFrame = [&](std::uint32_t radio, std::vector<float>& bins, double& binHz, double& spanHz, double& usable) {
            const cascade::core::Pipeline::ZoomFrameInfo zi = service.engine().zoomFrame(radio, bins.data(), bins.size());
            if (zi.frame == 0 || zi.bins == 0) { return false; }
            bins.resize(zi.bins); binHz = zi.binHz; spanHz = zi.spanHz; usable = zi.usableSpanHz;
            return true;
        };
        e.startPicture = [&](const std::string& path) {
            if (autosaveJob.pending()) { return foxsdr::slints2::PictureStart::Busy; }
            const RadioView& rv0 = selected();
            if (rv0.frame.empty() || !(rv0.lastInfo.spanHz > 0)) { return foxsdr::slints2::PictureStart::NoSpectrum; }
            RadioView& rv = selected();
            foxsdr::slintexport::PictureSpec spec;
            spec.w = rv.wells.size.wfW;
            spec.h = rv.wells.size.wfH;
            const ViewWindow cur = rv.currentView();
            spec.centreHz = cur.centreHz;
            spec.spanHz = cur.spanHz;
            spec.newestUtcMs = utcNowMs();
            spec.radio = rv.slot + 1;
            spec.dbMin = rv.state.dbMin;
            spec.dbMax = rv.state.dbMax;
            if (rv.frameTimes.size() >= 2 && rv.frameTimes.back() > rv.frameTimes.front()) { spec.secondsPerRow = static_cast<double>(rv.frameTimes.back() - rv.frameTimes.front()) / 1000.0 / static_cast<double>(rv.frameTimes.size() - 1); }
            std::vector<foxsdr::slintexport::Pixel> pic(rv.wells.picture.size());
            std::memcpy(pic.data(), rv.wells.picture.data(), sizeof(Rgba) * rv.wells.picture.size());
            const std::string base = std::filesystem::path(path).parent_path().string();
            (void)autosaveJob.request([path, base, pic = std::move(pic), spec]() mutable { return foxsdr::slintexport::savePicture(path, base, std::move(pic), spec); });
            return foxsdr::slints2::PictureStart::Started;
        };
        e.pollPicture = [&](foxsdr::slints2::PictureDone& d) {
            foxsdr::slintexport::Outcome o;
            if (!autosaveJob.poll(o)) { return false; }
            d.ok = o.ok; d.path = o.path;
            if (!o.ok) { cascade::core::health::noteRecordFailed(); d.error = o.error.empty() ? std::string(cascade::i18n::tr("The file could not be written")) : o.error; }   // a picture that could not be written is counted and told (the panel says it beside the key)
            return true;
        };
        e.chooseFolder = [&]() -> std::string {
            if (bounded.bounded()) {   // a test never raises the system's dialog: the stand-in answers with the folder FOXSDR_S2_FOLDER_STANDIN names (a relative one is under the run's profile folder)
                const char* s = std::getenv("FOXSDR_S2_FOLDER_STANDIN");
                if (s == nullptr || *s == '\0') { return std::string(); }
                const std::filesystem::path p(s);
                return p.is_absolute() ? std::string(s) : (std::filesystem::path(configPath).parent_path() / p).string();
            }
            std::string folder;
            foxsdr::slintwait::dialog([&folder] {
                folder = foxsdr::slints2::chooseFolderDialog();
                return true;
            });
            return folder;
        };
        e.steadyMs = [] { return static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); };
        e.utcMs = utcNowMs;
        laneS2p = std::make_unique<foxsdr::slints2::LaneS2Publisher>(std::move(e));
        laneS2p->wire();
    }
    // ---- SCREEN LANE S4 (docs/multi-radio-records/screen-s4-wave8.md): the scanner's saved hits, the outputs and the alerts ----
    {
        foxsdr::slints4::S4Publisher::Env e;
        e.ui = &*ui;
        e.api = api;
        e.session = session;
        e.bounded = bounded.bounded();
        e.submit = [&](const FoxCommand& cin, std::uint32_t radio, const std::string* longText) {
            foxsdr::slints4::SubmitOutcome out;
            FoxCommand c = cin;
            c.structSize = sizeof(c);
            aimAt(c, radio);
            FoxSubmitResult r{}; r.structSize = sizeof(r);
            const bool useLong = longText != nullptr && FOXAPI_HAS(api, submit_text);
            const int32_t rc = useLong ? api->submit_text(session, &c, longText->data(), static_cast<uint32_t>(longText->size()), &r) : api->submit(session, &c, 1, &r);
            if (rc < 0) { out.status = rc; out.message = cascade::i18n::tr("The engine would not take that command."); return out; }
            out.status = r.status;
            out.ticket = r.ticket;
            if (r.status == FOXAPI_BUSY) { out.message = cascade::i18n::tr("The engine is busy: try again in a moment."); }
            return out;
        };
        e.scanner = [&] { return lastScannerState; };
        s4p = std::make_unique<foxsdr::slints4::S4Publisher>(std::move(e));
        s4p->wire();
    }
    // ---- SCREEN LANE S5 (docs/multi-radio-records/screen-s5-sources.md): radios and sources a user could not reach or set ----
    {
        foxsdr::slints5::S5Publisher::Env e;
        e.ui = &*ui;
        e.api = api;
        e.session = session;
        e.bounded = bounded.bounded();
        e.submit = [&](const FoxCommand& cin, std::uint32_t radio, const std::string* longText) {
            foxsdr::slints5::SubmitOutcome out;
            FoxCommand c = cin;
            c.structSize = sizeof(c);
            aimAt(c, radio);
            FoxSubmitResult r{}; r.structSize = sizeof(r);
            const bool useLong = longText != nullptr && FOXAPI_HAS(api, submit_text);
            const int32_t rc = useLong ? api->submit_text(session, &c, longText->data(), static_cast<uint32_t>(longText->size()), &r) : api->submit(session, &c, 1, &r);
            if (rc < 0) { out.status = rc; out.message = cascade::i18n::tr("The engine would not take that command."); return out; }
            out.status = r.status;
            out.ticket = r.ticket;
            if (r.status == FOXAPI_BUSY) { out.message = cascade::i18n::tr("The engine is busy: try again in a moment."); }
            return out;
        };
        e.selectedRadio = [&] { return workspace.selectedRadio(); };
        s5p = std::make_unique<foxsdr::slints5::S5Publisher>(std::move(e));
        s5p->wire();
    }
    // ---- SCREEN LANE S3 (docs/multi-radio-records/screen-s3-recplay.md): recording and playback controls ----
    {
        foxsdr::slintlanes3::LaneS3Publisher::Env e;
        e.ui = &*ui;
        e.api = api;
        e.session = session;
        e.bounded = bounded.bounded();
        e.submit = [&](const FoxCommand& cin, std::uint32_t radio, const std::string* longText) {
            foxsdr::slintlanes3::SubmitOutcome out;
            FoxCommand c = cin;
            c.structSize = sizeof(c);
            aimAt(c, radio);
            FoxSubmitResult r{}; r.structSize = sizeof(r);
            const bool useLong = longText != nullptr && FOXAPI_HAS(api, submit_text);
            const int32_t rc = useLong ? api->submit_text(session, &c, longText->data(), static_cast<uint32_t>(longText->size()), &r) : api->submit(session, &c, 1, &r);
            if (rc < 0) { out.status = rc; out.message = cascade::i18n::tr("The engine would not take that command."); return out; }
            out.status = r.status;
            out.ticket = r.ticket;
            if (r.status == FOXAPI_BUSY) { out.message = cascade::i18n::tr("The engine is busy: try again in a moment."); }
            return out;
        };
        e.selectedRadio = [&] { return workspace.selectedRadio(); };
        e.playState = [&] { return lastPlayState; };
        e.nowUnix = [] { return static_cast<std::int64_t>(std::time(nullptr)); };
        e.offsetAt = [](std::int64_t ms) { return cascade::core::statusclock::systemUtcOffsetMinutes(ms); };
        laneS3p = std::make_unique<foxsdr::slintlanes3::LaneS3Publisher>(std::move(e));
        laneS3p->wire();
        // SESSIONS (RB1): the map pages' session bar reads the session facts and sends the player's operations through this publisher
        publisher.setSessionHooks([&laneS3p](const std::string& name) { return laneS3p ? laneS3p->sessionFact(name) : std::string(); },
                                  [&laneS3p](const std::string& text) { if (laneS3p) { laneS3p->sessionPlay(text); } });
    }
    // ---- LANE X (docs/multi-radio-records/lane-x.md): the in-window help (G5-14) and the DSP speed test (G5-19) ----
    {
        foxsdr::slintlanex::LaneXPublisher::Env e;
        e.ui = &*ui;
        e.numbers = [](double v, int decimals) { return foxsdr::slinthost::fmtNumber(v, decimals); };
        e.where = [&]() -> std::pair<int, int> {
            // the section the person is in: the one last clicked in this bank if it is open and has a topic, else the first open section that has one
            const auto hasTopic = [&](int row) { return foxsdr::slintlanex::topicForSection(bankIndex, row) >= 0 && openSections[bankIndex].count(row) > 0; };
            const int last = helpLastRow[static_cast<std::size_t>(bankIndex)];
            if (last >= 0 && hasTopic(last)) { return {bankIndex, last}; }
            for (const int row : openSections[bankIndex]) { if (hasTopic(row)) { return {bankIndex, row}; } }
            return {bankIndex, -1};
        };
        // LANE X, G5-16: the controllers. A bounded run (a test or a drive) never touches a real device: it gets two made-up ones, which open at once and are fed by `state lx.knobs.feed.<control>.<detents>`.
        const bool knobStandIn = bounded.bounded() && !(std::getenv("FOXSDR_SLINT_KNOBS") != nullptr && std::string(std::getenv("FOXSDR_SLINT_KNOBS")) == "real");
        foxsdr::slintknobs::KnobHost::Env ke = knobStandIn ? foxsdr::slintknobs::KnobHost::Env{} : foxsdr::slintknobs::realEnv();
        if (knobStandIn) {
            ke.list = [] {
                std::vector<foxsdr::slintknobs::FoundDevice> v;
                v.push_back({"hid:0b33:0020", "ShuttleXpress", 0, 0});
                v.push_back({"hid:077d:0410", "PowerMate", 1, 1});
                return v;
            };
            ke.open = [](const foxsdr::slintknobs::FoundDevice&, cascade::input::EventQueue&, std::string&) { return std::shared_ptr<void>(std::make_shared<int>(0)); };
        }
        ke.act.tune = [&](int n) { const int dir = n > 0 ? 1 : -1; for (int i = 0; i < std::min(std::abs(n), 20); ++i) { stepTune(dir, tuneStepHz); } };
        ke.act.tuneFine = [&](int n, int divisor) { const int dir = n > 0 ? 1 : -1; for (int i = 0; i < std::min(std::abs(n), 20); ++i) { stepTune(dir, tuneStepHz / std::max(1, divisor)); } };
        ke.act.volume = [&](double amount) { setVolume(state.volume + amount * 0.02); };
        ke.act.squelch = [&](double amount) { setSquelch(std::clamp((squelchAuto(state.squelchDb) ? -120.0 : state.squelchDb) + amount * 2.0, -120.0, 0.0)); };
        ke.act.zoom = [&](double factor) { zoomView(factor, 0.5); };
        ke.act.stepSize = [&](int dir) {
            std::size_t at = 0;
            double best = 1e300;
            for (std::size_t i = 0; i < kTuneSteps.size(); ++i) { const double d = std::fabs(kTuneSteps[i].second - tuneStepHz); if (d < best) { best = d; at = i; } }
            const long next = static_cast<long>(at) + dir;
            if (next >= 0 && next < static_cast<long>(kTuneSteps.size())) { tuneStepHz = kTuneSteps[static_cast<std::size_t>(next)].second; keepScreenChoices(); }
        };
        ke.act.mode = [&](int dir) { setMode(demodOfIndex((modeIndex(state.demodMode) + dir + 8) % 8)); };
        ke.act.radioSelect = [&](int radio) { selectRadio(radio); };
        ke.act.command = [&](const std::string& id) { ui->invoke_shortcut(ss(id)); };
        knobHost = std::make_unique<foxsdr::slintknobs::KnobHost>(std::move(ke));
        e.knobs = knobHost.get();
        e.settingsDir = duties.about().configPath.empty() ? std::string() : std::filesystem::path(duties.about().configPath).parent_path().string();
        e.standIn = knobStandIn;
        laneXp = std::make_unique<foxsdr::slintlanex::LaneXPublisher>(std::move(e));
        laneXp->wire();
        laneXp->loadKnobs();
    }
    // ---- RADIO SETUP BY ITSELF (setup_auto.hpp): this launch is counted here; the tick below decides ----
    const std::string setupDir = duties.about().configPath.empty() ? std::string() : std::filesystem::path(duties.about().configPath).parent_path().string();
    foxsdr::slintsetup::Memory setupMemory;
    bool setupAutoDone = setupOffered, setupTourSeen = false;
    bool setupTourPending = false;
    const auto setupWindowUp = std::chrono::steady_clock::now();
    if (boot.frames >= 0) {   // a bounded run neither reads nor writes the person's memory: FOXSDR_SLINT_SETUP_LAUNCH=<n> says which launch it stands for, and without it the page never opens by itself
        const char* n = std::getenv("FOXSDR_SLINT_SETUP_LAUNCH");
        if (n != nullptr) { setupMemory.launches = static_cast<unsigned>(std::atoi(n)); }
    } else {
        setupMemory = foxsdr::slintsetup::countLaunch(foxsdr::slintsetup::read(setupDir));
        (void)foxsdr::slintsetup::write(setupDir, setupMemory);
        if (setupMemory.dontShow) { signalBank.setSetupDontShow(true); }
        setupTourPending = foxsdr::slinttour::stateForNewProfile(foxsdr::slinttour::readStateFile(setupDir), laneKFirstRun, setupOffered) == foxsdr::slinttour::State::Pending;
    }
    // ---- THE FIRST-LAUNCH TOUR (LANE UI; docs: prep/TOUR-DESIGN-2026-11-24.md): a layer over the window; it changes nothing but, on one key, the source ----
    {
        foxsdr::slinttour::TourPublisher::Env e;
        e.ui = &*ui;
        e.settingsDir = duties.about().configPath.empty() ? std::string() : std::filesystem::path(duties.about().configPath).parent_path().string();
        e.bounded = boot.frames >= 0;
        e.brandNewProfile = laneKFirstRun;
        e.setupOffered = setupOffered;
        e.siteOn = [&] { return duties.featureAllowed("tour"); };   // OFF unless foxsdr.com's answer to this session's update check allows it (host_duties.hpp)
        e.capture = [&]() {
            foxsdr::slinttour::Saved s;
            s.bank = bankIndex;
            s.view = ui->get_view_index();
            s.railFolded = ui->get_rail_folded();
            for (const int row : openSections[0]) { if (row >= 0 && row < 10) { s.openSections |= 1u << row; } }
            s.panelScroll = ui->get_panel_scroll_y();
            return s;
        };
        e.restore = [&](const foxsdr::slinttour::RestoreStep& st) {
            using K = foxsdr::slinttour::RestoreStep::Kind;
            switch (st.kind) {
                case K::View: ui->set_view_index(st.value); patchBank.setViewShown(st.value == 1); break;
                case K::Bank: bankIndex = std::clamp(st.value, 0, 4); ui->set_bank_index(bankIndex); break;
                case K::Rail: ui->set_rail_folded(st.value != 0); break;
                case K::Sections: { std::set<int> rows; for (int i = 0; i < 10; ++i) { if (((static_cast<unsigned>(st.value) >> i) & 1u) != 0u) { rows.insert(i); } } openSections[0] = rows; break; }
                case K::Scroll: ui->set_panel_scroll_y(static_cast<float>(st.value)); break;
            }
        };
        // G2: the control of a stop is made visible by the routes the keys use. The PATCH view is never opened by the tour (leaving it stops a patch), and a person who is in it keeps it: stop 3 is left out then.
        e.prepare = [&](int stop) -> bool {
            const int view = ui->get_view_index();
            switch (stop) {
                case 1: bankIndex = 0; ui->set_bank_index(0); ui->set_rail_folded(false); openSections[0].insert(1); ui->set_panel_scroll_y(0.f); return true;
                case 3: if (view == 1) { return false; } if (view != 0) { ui->set_view_index(0); patchBank.setViewShown(false); } return true;
                case 5: bankIndex = 1; ui->set_bank_index(1); ui->set_rail_folded(false); return true;
                default: return true;
            }
        };
        e.radioFacts = [&]() {
            const auto f = signalBank.tourFacts();
            return foxsdr::slinttour::TourPublisher::RadioFacts{f.scanSent, f.busy, f.setupDone, f.deviceRows, f.rtlWrongDriver};
        };
        e.openRadioSetup = [&] { ui->global<SignalEvents>().invoke_source_setup(); };
        e.selectGenerator = [&] { ui->global<SignalEvents>().invoke_source_device_selected(0); };   // the Source list's row 0, "Signal generator": the one thing the tour ever changes
        tourp = std::make_unique<foxsdr::slinttour::TourPublisher>(std::move(e));
        tourp->wire();
    }
    // ---- SCREEN LANE S4b (docs/multi-radio-records/screen-s4b.md): the locked-out frequencies and the servers other programs connect to ----
    {
        foxsdr::slints4b::S4bPublisher::Env e;
        e.ui = &*ui;
        e.clipboard = clipSet;
        e.api = api;
        e.session = session;
        e.bounded = bounded.bounded();
        e.submit = [&](const FoxCommand& cin, std::uint32_t radio, const std::string* longText) {
            foxsdr::slints4b::SubmitOutcome out;
            FoxCommand c = cin;
            c.structSize = sizeof(c);
            aimAt(c, radio);
            FoxSubmitResult r{}; r.structSize = sizeof(r);
            const bool useLong = longText != nullptr && FOXAPI_HAS(api, submit_text);
            const int32_t rc = useLong ? api->submit_text(session, &c, longText->data(), static_cast<uint32_t>(longText->size()), &r) : api->submit(session, &c, 1, &r);
            if (rc < 0) { out.status = rc; out.message = cascade::i18n::tr("The engine would not take that command."); return out; }
            out.status = r.status;
            out.ticket = r.ticket;
            if (r.status == FOXAPI_BUSY) { out.message = cascade::i18n::tr("The engine is busy: try again in a moment."); }
            return out;
        };
        s4bp = std::make_unique<foxsdr::slints4b::S4bPublisher>(std::move(e));
        s4bp->wire();
    }
    // ---- WINDOW GAPS LANE 1 (docs/multi-radio-records/window-gaps-1.md): what the classic window asks or says at start-up ----
    {
        foxsdr::slintgaps1::Publisher::Env e;
        e.ui = &*ui;
        if (!duties.about().configPath.empty()) { e.configDir = std::filesystem::path(duties.about().configPath).parent_path().string(); }
        e.fact = [&](const char* key, std::string& value) {
            value.clear();
            // A bounded run's stand-in for the engine's start notices (the previous run's plugin marker is a binary file no test can seed): FOXSDR_FAKE_FAULT_NOTICES is the fact's text,
            // one notice per '|', fields by ';' - "aprs-decoder;1.0.2;1;0;process|adsb;2.0;2;1;process".
            if (bounded.bounded() && std::string(key) == "fact.plugins.fault.notices") {
                if (const char* fake = std::getenv("FOXSDR_FAKE_FAULT_NOTICES"); fake != nullptr && *fake != '\0') {
                    for (const char* c = fake; *c != '\0'; ++c) { value += *c == '|' ? '\n' : (*c == ';' ? '\t' : *c); }
                    return true;
                }
            }
            if (!FOXAPI_HAS(api, get_setting)) { return false; }
            char buf[4096];
            const int32_t n = api->get_setting(session, key, buf, sizeof(buf));
            if (n < 0) { return false; }
            value.assign(buf, static_cast<std::size_t>(std::min<int32_t>(n, static_cast<int32_t>(sizeof(buf)) - 1)));
            return true;
        };
        e.reenable = [&](const std::string& id) { kit.reenable(id); };
        e.copyDiagnostics = [&] { ui->global<SystemEvents>().invoke_diag_copy(); };
        e.openReports = [&] { ui->global<SystemEvents>().invoke_diag_open_reports(); };
        e.diagStatus = [&] { return systemBank.bundleStatus(); };
        e.iface = [&] { return duties.interfaceHalf(); };
        e.saveIface = [&](const cascade::core::AppConfig& half) { (void)duties.saveInterfaceHalf(half); };
        e.say = [](const std::string& line) { std::fprintf(stderr, "foxsdr-slint: %s\n", line.c_str()); };
        // A bounded run asks no site: FOXSDR_FAKE_LINK_NAME is the answer ("name", "!invalid" or "!network"), and without it nobody is asked.
        if (!bounded.bounded()) { e.net = foxsdr::slintgaps1::makeLiveLinkNet(); }
        else if (const char* fake = std::getenv("FOXSDR_FAKE_LINK_NAME"); fake != nullptr && *fake != '\0') { e.net = foxsdr::slintgaps1::makeCannedLinkNet(fake); }
        gaps1 = std::make_unique<foxsdr::slintgaps1::Publisher>(std::move(e));
        gaps1->wire();
        gaps1->offerDiagnostics(foxsdr::slintgaps1::diagOfferDue(restored.lastRunUnclean, duties.interfaceHalf().diagnosticsEnabled));
    }
    // lane K, DEPTH-GAPS A2 Display: a dragged selection of the plot zooms to it (core/zoom_select.hpp), frequency only
    ui->global<SpectrumEvents>().on_zoom_selected([&](int r, float x0, float x1) {
        RadioView& rv = r > 0 ? radios.at(r - 1) : selected();
        const ViewWindow cur = rv.currentView();
        if (!(cur.spanHz > 0.0) || !(x1 > x0)) { return; }
        cascade::core::SpectrumView v;
        v.centreHz = cur.centreHz; v.spanHz = cur.spanHz; v.topDb = rv.state.dbMax; v.bottomDb = rv.state.dbMin;
        cascade::core::ZoomLimits lim;
        lim.fullLoHz = rv.fullCentre() - rv.fullSpan() / 2.0;
        lim.fullHiHz = rv.fullCentre() + rv.fullSpan() / 2.0;
        lim.minSpanHz = std::max(1.0, rv.state.sampleRateHz / 1000.0);
        const double plotW = 1000.0;
        const cascade::core::ZoomResult z = cascade::core::zoomToSelection(v, cascade::core::DragRect{static_cast<double>(x0) * plotW, 0.0, static_cast<double>(x1) * plotW, 100.0}, plotW, 100.0, lim, cascade::core::ZoomAxes::FrequencyOnly);
        if (!z.changed) { return; }
        rv.view = ViewWindow{z.view.centreHz, z.view.spanHz};
        if (rv.view.spanHz >= rv.fullSpan() * 0.999) { rv.view = {0, 0}; }
        rv.lastBandDragTick = tickNo;
        lastZoomSelected = z.view.spanHz;
    });

    // ---- rail + panel ----
    ui->on_bank_selected([&](int i) { bankIndex = std::clamp(i, 0, 4); ui->set_bank_index(bankIndex); });
    ui->on_section_clicked([&](int i) {
        // SYSTEM's rail position -> its logical row: the Beta tester row (8) is absent while the tester feature is off, which moves About up one place.
        int row = i;
        if (bankIndex == 4 && i >= 8 && !systemBank.testerShown()) { row = i + 1; }
        if (bankIndex == 4 && row == 9) { ui->set_about_open(true); return; }   // About opens its sheet and never folds
        if (bankIndex == 0 && row == 5) { transmitBank.togglePage(); return; }   // the SIGNAL bank's Transmit row is a switch: it opens (or closes) the Transmit page, it does not fold
        // TOOLS' Demod scope row is a switch that opens a window, not a fold: its click is the scope-clicked gesture (deferred: logged) and nothing opens under it.
        if (bankIndex == 2 && row == 0) { ui->global<ToolsEvents>().invoke_scope_clicked(); return; }
        auto& open = openSections[bankIndex];
        if (open.count(row)) { open.erase(row); } else {
            open.insert(row);
            helpLastRow[static_cast<std::size_t>(std::clamp(bankIndex, 0, 4))] = row;   // lane X: the help opens at the section last opened
            if (bankIndex == 4) { systemBank.sectionOpened(row); }
            if (bankIndex == 2 && row == 1) { systemBank.sectionOpened(4); }   // the Radar fold's GPS row reads the Serial ports scan
        }
    });
    ui->on_passband_changed([&](float v) {
        const double lo = 3000.0, hi = std::max(lo, 0.9 * state.channelRateHz);
        FoxCommand c = op(FOXAPI_OP_SET_BANDWIDTH); c.num[0] = lo + (hi - lo) * v; submit(c);
    });
    ui->on_tune_step_clicked([&](float x, float y) { openMenu(MenuKind::TuneStep, x, y); });
    // FOLLOW THE BAND PLAN'S MODE WHEN RETUNING: the engine's switch (Engine::followBandModeOnTune, the rule shared with the ImGui window and the web
    // remote); the fact follows on the next publish, so the box is set here as well for the tick in between.
    ui->on_follow_band_plan_toggled([&](bool v) { followBandPlan = v; FoxCommand c = op(FOXAPI_OP_SET_BAND_FOLLOW); c.ival[0] = v ? 1 : 0; submit(c); });
    ui->on_team_message_seen([&] { duties.teamMessageSeen(); applyTeamCard(); });
    ui->on_radio_message_seen([&] { duties.radioMessageSeen(); applyRadioMessage(); });
    ui->on_update_primary_clicked([&] { duties.updatePrimaryClicked(); applyUpdateCard(); });
    ui->on_update_dismissed([&] { duties.updateDismissed(); applyUpdateCard(); });

    // ---- centre ----
    // "Drop marker here" in the Markers sheet (lane FS2): at the selected radio's tuned frequency
    ui->global<ToolsEvents>().on_markers_drop([&] { if (state.tunedHz > 0.0) { dropMarkerAt(state.tunedHz); } });
    // the centre-tuning key beside the SPAN chip (lane FS2): the command of SYSTEM's "Centre tuning" row, for the selected radio
    ui->on_centre_tuning_clicked([&] { FoxCommand c = op(FOXAPI_OP_SET_CTUN); c.ival[0] = state.ctun != 0 ? 0 : 1; submit(c); });
    ui->on_view_selected([&](int i) { ui->set_view_index(i); patchBank.setViewShown(i == 1); });
    // (the page tabs, the "+ Window" tab, the torn windows and every page body are the plugin kit's: kit_publish.cpp wires them)
    ui->on_trace_mode_selected([&](int i) { traceMode = i; ui->set_trace_mode(i); resetTrace(selected().traceState); keepScreenChoices(); });
    ui->on_range_manual_selected([&](bool manual) { chooseRange(manual); });
    ui->on_markers_clicked([&] { toolsBank.openMarkers(); });   // the toolbar's Markers key opens the Markers sheet (the marker menu is the waterfall's right-click)
    ui->on_band_plan_toggled([&] { bandPlanOn = !bandPlanOn; ui->set_band_plan_on(bandPlanOn); });
    ui->on_zoom([&](int dir) { if (dir == 0) { selected().resetView(); zoomWentFull(); } else { zoomView(dir > 0 ? kZoomPerNotch : 1.0 / kZoomPerNotch, 0.5); } });
    const auto hover = [&](float x, float y) {
        hoverX = x; hoverY = y;
        const bool visible = x >= 0 && y >= 0;
        ui->set_cursor_visible(visible);
        ui->set_cursor_pos(x);
        if (visible) { ui->set_cursor_text(ss(cursorText(hzAtFrac(x), dbAtFrac(x)))); }
    };
    ui->on_spectrum_hover(hover);
    ui->on_waterfall_hover(hover);
    const auto clickTune = [&](float x, bool shift) {
        if (laneKp && laneKp->placeCursorAt(hzAtFrac(x))) { return; }   // lane K: the eight-cursor tool places a cursor instead of tuning
        FoxCommand c = op(FOXAPP_OP_VFO_TO_ABSOLUTE); c.num[0] = hzAtFrac(x); c.ival[0] = shift ? 0 : 1; submit(c);
    };
    ui->on_spectrum_clicked(clickTune);
    ui->on_waterfall_clicked(clickTune);
    ui->on_spectrum_double_clicked([&](float) { selected().resetView(); zoomWentFull(); });
    ui->on_waterfall_double_clicked([&] { selected().resetView(); zoomWentFull(); });
    ui->on_spectrum_menu_requested([&](float x, float px, float py) { menuHz = hzAtFrac(x); openMenu(MenuKind::Trace, px + 360.f, py + 172.f); });
    ui->on_waterfall_menu_requested([&](float x, float px, float py) { menuHz = hzAtFrac(x); openMenu(MenuKind::Marker, px + 360.f, py + 172.f); });
    // A DRAG OF THE BAND moves the VFO inside the baseband (SET_VFO_OFFSET, clamped by the engine as the ImGui window's drag is) and not the SOURCE: it sent
    // SET_FREQUENCY before 2026-11-09, which retuned the radio on every pointer move and - once the engine applied the band plan's mode to SET_FREQUENCY -
    // would have flipped the mode under the hand at a band edge; a drag stays the hand's (core/band_mode.hpp). The tick's picture follow keeps off for
    // ten ticks after the last move.
    ui->on_band_dragged([&](float dx) {
        FoxCommand c = op(FOXAPI_OP_SET_VFO_OFFSET);
        c.num[0] = bandDragTargetHz(selected(), dx, tickNo) - state.centreHz;   // drive fixes 8: the whole drag so far, not "the state plus this move" (the state is a tick old)
        submit(c);
        selected().lastBandDragTick = tickNo;
    });
    ui->on_edge_dragged([&](float half) { FoxCommand c = op(FOXAPP_OP_SET_BANDWIDTH_DRAG); c.num[0] = 2.0 * half * currentView().spanHz; submit(c); });
    // WINDOW GAPS LANE 4 (rows 264 to 267): while the Airband monitor listens the tuned band is not what is heard, so there is no band to slide (the classic's vfoHidden): Shift+wheel stays the zoom.
    const auto airListeningNow = [&]() { return toolsBank.models().airband.listening && toolsBank.models().airband.here; };   // (on the selected radio: AB1, 0.99.121)
    const auto wheel = [&](float x, int notches, bool shift) {
        if (shift && !airListeningNow()) { stepTune(notches > 0 ? 1 : -1, modeStepHz(state.demodMode)); return; }
        zoomView(notches > 0 ? kZoomPerNotch : 1.0 / kZoomPerNotch, x);
    };
    ui->on_spectrum_wheel(wheel);
    ui->on_waterfall_wheel(wheel);
    ui->on_waterfall_panned([&](float dx) { selected().pan(dx); });
    ui->on_mark_tab_clicked([&](int i, bool wf, float x, float y) {   // lane S1: layout One's tab
        const auto& tabs = wf ? selected().fig.wfMarkTabs : selected().fig.markTabs;
        if (i < 0 || static_cast<std::size_t>(i) >= tabs.size()) { return; }
        markTabItems = tabs[static_cast<std::size_t>(i)].items;
        markTabRadio = 0;
        openMenu(MenuKind::MarkTab, x, y);
    });
    ui->on_marker_hovered([&](int i) {
        if (i >= 0 && i < static_cast<int>(lists.markers.size())) {
            const auto& m = lists.markers[static_cast<std::size_t>(i)];
            ui->set_marker_tooltip(ss("M" + std::to_string(m.id) + " " + fmtMHz(m.hz) + (m.note.empty() ? "" : " \xC2\xB7 " + m.note) + " \xC2\xB7 " + cascade::i18n::tr("right-click to remove")));
        }
    });
    // THE PANES' GESTURES (ui/workspace.slint WorkspaceModel): each is aimed at its pane's radio (FoxCommand.target = the radio's number, radio_view.hpp aimAt) and does NOT move the selection;
    // the header, the tag and the readout row select, and so does a right-click (its menu is the selected radio's, as every menu of this window is). Click-to-tune, the drag of the band, the edge
    // drag, the wheel and the waterfall's pan are the receiver view's gestures over THAT radio's picture (its own zoom, its own state).
    const auto viewOf = [&](int radio) -> RadioView& { return radios.at(radio - 1); };   // outside the block: the handlers below outlive it (see precheck above)
    {
        auto& wm = ui->global<WorkspaceModel>();
        paneGestures =std::make_unique<PaneGestures>(radios, [&](const FoxCommand& c, std::uint32_t radio) { submit(c, radio); });
        wm.on_layout_selected([&](int l) { workspace.setLayout(l); });
        wm.on_page_selected([&](int p) { workspace.setPage(p); if (wsMemory.userPage(workspace.page())) { wsSaveSince = static_cast<long>(tickNo); } });
        wm.on_select_requested([&](int r) { selectRadio(r); });
        wm.on_stop_clicked([&](int r) { paneGestures->stop(r); });
        const auto paneHoverAt = [&](int r, float x, float y) { paneHover[static_cast<std::size_t>(std::clamp(r - 1, 0, kMaxRadios - 1))] = (x >= 0 && y >= 0) ? std::make_pair(x, y) : std::make_pair(-1.f, -1.f); };
        wm.on_spectrum_hover(paneHoverAt);
        wm.on_waterfall_hover(paneHoverAt);
        wm.on_spectrum_clicked([&](int r, float x, bool shift) { paneGestures->click(r, x, shift); });
        wm.on_waterfall_clicked([&](int r, float x, bool shift) { paneGestures->click(r, x, shift); });
        wm.on_spectrum_double_clicked([&](int r, float) { paneGestures->resetView(r); if (r == radios.selected + 1) { zoomWentFull(); } });
        wm.on_waterfall_double_clicked([&](int r) { paneGestures->resetView(r); if (r == radios.selected + 1) { zoomWentFull(); } });
        wm.on_band_dragged([&](int r, float dx) { paneGestures->bandDrag(r, dx, tickNo); });
        wm.on_edge_dragged([&](int r, float half) { paneGestures->edgeDrag(r, half); });
        wm.on_spectrum_wheel([&](int r, float x, int n, bool shift) { paneGestures->wheel(r, x, n, shift); });
        wm.on_waterfall_wheel([&](int r, float x, int n, bool shift) { paneGestures->wheel(r, x, n, shift); });
        wm.on_waterfall_panned([&](int r, float dx) { paneGestures->pan(r, dx); });
        wm.on_spectrum_menu_requested([&](int r, float x, float px, float py) { selectRadio(r); menuHz = viewOf(r).hzAtFrac(x); openMenu(MenuKind::Trace, px, py); });
        wm.on_waterfall_menu_requested([&](int r, float x, float px, float py) { selectRadio(r); menuHz = viewOf(r).hzAtFrac(x); openMenu(MenuKind::Marker, px, py); });
        wm.on_marker_hovered([&](int, int) {});   // a pane's marker tips: stage S6
        wm.on_mark_tab_clicked([&](int r, int i, bool wf, float x, float y) {   // lane S1: a pane's "+N" tab (its radio is selected when a name is picked)
            if (r < 1 || r > kMaxRadios) { return; }
            const auto& tabs = wf ? radios.at(r - 1).fig.wfMarkTabs : radios.at(r - 1).fig.markTabs;
            if (i < 0 || static_cast<std::size_t>(i) >= tabs.size()) { return; }
            markTabItems = tabs[static_cast<std::size_t>(i)].items;
            markTabRadio = r;
            openMenu(MenuKind::MarkTab, x, y);
        });
    }
    // ---- STAGE S4: the strip, the audio mix, the card and the status chips ----
    // The four helpers below are declared OUTSIDE the block that registers the handlers: the handlers call them long after the block's scope has ended, and a local lambda object that is gone by then is
    // read through a dangling reference - undefined behaviour that MSVC's fixed stack slots hid and GCC's reused ones turned into a crash on Linux (free(): invalid pointer, found by the drive suite).
    const auto stateOf = [&](int radio) -> const FoxReceiverState& { return deckStates[static_cast<std::size_t>(std::clamp(radio - 1, 0, kMaxRadios - 1))]; };
    const auto anyRunning = [&] {
        for (int s = 0; s < kMaxRadios; ++s) { if (workspace.occupied(s) && (deckStates[static_cast<std::size_t>(s)].flags & FOXAPI_RX_RUNNING) != 0u) { return true; } }
        return false;
    };
    // (lane RF2: named objects, because the tick follows the same list while the card is open; the fact reader gives a cut id its whole text)
    const DeviceListRead deviceListRead = [&](std::uint32_t i, FoxListItem* out) { return api->read_list(session, FOXAPI_LIST_DEVICES, i, out); };
    const DeviceFactRead deviceFactRead = [&](const std::string& key, std::string& out) { foxsdr::slintkit::LiveTable table(api, session); return table.fact(key, out); };
    const auto readDeviceRows = [&] { deviceRows = readDeviceRowList(deviceListRead, deviceFactRead); };
    const auto addFromCard = [&](int slot, int choice, const std::string& typed) {
        // The devices on offer are those not already held (radio_mix_logic addChoices); the engine's ledger has the last word and its refusal is shown as it worded it.
        std::vector<std::string> held;
        for (int s = 0; s < kMaxRadios; ++s) { if (workspace.occupied(s) && !radioFacts[static_cast<std::size_t>(s)].device.empty()) { held.push_back(radioFacts[static_cast<std::size_t>(s)].device); } }
        const std::vector<DeviceChoice> choices = addAllChoices(deviceRows, held);
        if (choice < 0 || choice >= static_cast<int>(choices.size())) { return; }
        const std::string id = addIdFor(choices[static_cast<std::size_t>(choice)], typed);   // "" = a source that needs text and none was typed
        if (id.empty()) { return; }
        // A radio the local-network search found opens its SETUP SCREEN first (what it said about itself, the rate); the screen's Open sends the same RADIO_ADD, below
        if (netRadioSetup && foxsdr::slintnetradio::isNetworkRowId(id)) { (void)netRadioSetup->open(id, foxsdr::slintnetradio::Mode::Add, slot); return; }
        // An I/Q file path can be longer than the command's own text: it then travels beside the command (submit_text), whole. Cut to fit it would name another file.
        const cascade::core::cmd::QueuedCommand add = addRadioCommand(slot, id);
        addTicket = 0;
        if (add.longText.empty()) {
            submit(add.c);
        } else {
            FoxCommand c = add.c;
            c.structSize = sizeof(c);
            aimAt(c, 0);
            FoxSubmitResult r{}; r.structSize = sizeof(r);
            const std::int32_t rc = FOXAPI_HAS(api, submit_text) ? api->submit_text(session, &c, add.longText.data(), static_cast<std::uint32_t>(add.longText.size()), &r) : -1;
            lastTicket = rc < 0 ? 0 : r.ticket;
            if (rc < 0) { std::fprintf(stderr, "foxsdr-slint: submit op 0x%04x refused by the call: %d\n", c.op, rc); }
        }
        addTicket = lastTicket;
        // 0.99.113 (review M1): a refused ADD raises NO popup. The Add-a-radio sheet stays open for a refusal and is declared after the Handover sheet in main.slint, so a popup raised on that sheet would be
        // drawn under it and show up later. The card shows the engine's refusal sentence itself (addNote); only the Source list's click (signal_publish.cpp) raises the popup.
        addSwitchLayout = workspace.radioCount() == 1 && workspace.layout() == kLayoutOne;   // the first radio added shows beside the first (Side by side)
    };
    // THE SETUP SCREEN OF A RADIO FOUND ON THE LOCAL NETWORK (lane F2 of 0.99.118): opened from the Add-a-radio card (above) and from the Source list (signal_publish.cpp).
    // Its Open sends the SAME command the card or the Source list would have: RADIO_ADD into the cell, or SELECT_SOURCE for the selected radio.
    {
        foxsdr::slintnetradio::NetRadioSetupPublisher::Env ne;
        ne.ui = &*ui;
        ne.radiosFact = [&]() -> std::string {
            char buf[8192];
            const int32_t n = api->get_setting(session, "fact.net.radios", buf, sizeof(buf));
            return n >= 0 ? std::string(buf) : std::string();
        };
        ne.send = [&](foxsdr::slintnetradio::Mode mode, int slot, const std::string& id) -> std::uint64_t {
            if (mode == foxsdr::slintnetradio::Mode::Add) {
                FoxCommand c = op(FOXAPI_OP_RADIO_ADD);
                c.ival[0] = slot;
                c.ival[1] = 1;   // a radio added from the card starts running, as the first radio does
                std::snprintf(c.text, sizeof(c.text), "%s", id.c_str());
                addTicket = 0;
                submit(c);
                addTicket = lastTicket;
                addSwitchLayout = workspace.radioCount() == 1 && workspace.layout() == kLayoutOne;
            } else {
                FoxCommand c = op(FOXAPI_OP_SELECT_SOURCE);
                std::snprintf(c.text, sizeof(c.text), "%s", id.c_str());
                submit(c);
            }
            return lastTicket;
        };
        netRadioSetup = std::make_unique<foxsdr::slintnetradio::NetRadioSetupPublisher>(std::move(ne));
        netRadioSetup->wire();
        signalBank.setNetworkSetupSink([&](const std::string& id) { return netRadioSetup && netRadioSetup->open(id, foxsdr::slintnetradio::Mode::Source, 0); });
    }
    {
        auto& wm = ui->global<WorkspaceModel>();
        readDeviceRows();
        wm.on_master_clicked([&](int r) { selectRadio(r); });
        wm.on_selector_clicked([&](int r) { selectRadio(r); });
        wm.on_stop_selected_clicked([&] { FoxCommand c = op(FOXAPI_OP_RUN); c.ival[0] = 0; submit(c, static_cast<std::uint32_t>(radios.selected) + 1u); });
        wm.on_stop_all_clicked([&] { FoxCommand c = op(FOXAPI_OP_RUN); c.ival[0] = anyRunning() ? 0 : 1; submit(c, FOXAPI_TARGET_ALL_RADIOS); });
        wm.on_route_clicked([&](int r) {
            FoxCommand c = op(FOXAPI_OP_RADIO_AUDIO);
            c.ival[0] = r;
            c.ival[1] = nextRoute(routeOfWord(radioFacts[static_cast<std::size_t>(std::clamp(r - 1, 0, kMaxRadios - 1))].audio));
            submit(c);
        });
        wm.on_mute_clicked([&](int r) {
            if (cascade::gui::pluginMuteDown(stateOf(r))) { holdAttentionUntil = std::chrono::steady_clock::now() + kHoldAttention; }
            FoxCommand c = op(FOXAPI_OP_SET_MUTED); c.ival[0] = (stateOf(r).flags & FOXAPI_RX_MUTED) ? 0 : 1; submit(c, static_cast<std::uint32_t>(r));
        });
        wm.on_solo_clicked([&](int r) {
            FoxCommand c = op(FOXAPI_OP_RADIO_SOLO);
            c.ival[0] = soloRadio == r ? 0 : r;
            soloRadio = static_cast<int>(c.ival[0]);
            soloAskedTick = static_cast<long>(tickNo);
            soloPending = !seam;   // an engine answers (deckOnAnswer) and the fact is read back; the made-up radios of the test seam have none
            submit(c);
        });
        wm.on_volume_changed([&](int r, float v) { FoxCommand c = op(FOXAPI_OP_SET_VOLUME); c.num[0] = std::clamp(static_cast<double>(v), 0.0, 1.0); submit(c, static_cast<std::uint32_t>(r)); });
        wm.on_add_open_requested([&] { addOpen = true; addNote.clear(); readDeviceRows(); });
        if (std::getenv("FOXSDR_SLINT_ADD_SHEET") != nullptr && bounded.bounded()) {
            addSheetCapture = [&](int at) {
                if (at == 20) { addOpen = true; addNote.clear(); readDeviceRows(); }
                if (at == 45) { FoxCommand c = op(FOXAPI_OP_RADIO_ADD); c.ival[0] = 0; c.ival[1] = 1; std::snprintf(c.text, sizeof(c.text), "soundcard:"); addTicket = 0; submit(c); addTicket = lastTicket; }
            };
        }
        wm.on_add_dismissed([&] { addOpen = false; addNote.clear(); });
        wm.on_add_rescan_clicked([&] { submit(op(FOXAPI_OP_SCAN_DEVICES)); addNote.clear(); readDeviceRows(); });
        wm.on_add_chosen([&](int slot, int choice) { addFromCard(slot, choice, std::string()); });
        wm.on_add_entered([&](int slot, int choice, slint::SharedString text) { addFromCard(slot, choice, std::string(text)); });
        wm.on_remove_requested([&](int r) {
            if (r < 2) { return; }
            if (removeNeedsConfirm(stateOf(r))) { removeConfirm = r; return; }
            linkGroup.forget(r - 1);
            FoxCommand c = op(FOXAPI_OP_RADIO_REMOVE); c.ival[0] = r; submit(c);
        });
        wm.on_remove_confirmed([&] {
            if (removeConfirm >= 2) { linkGroup.forget(removeConfirm - 1); FoxCommand c = op(FOXAPI_OP_RADIO_REMOVE); c.ival[0] = removeConfirm; submit(c); }
            removeConfirm = 0;
        });
        wm.on_remove_cancelled([&] { removeConfirm = 0; });
        ui->on_status_clicked([&](int i) {
            if (i < 0 || i >= static_cast<int>(chipRadios.size())) { return; }
            if (chipRadios[static_cast<std::size_t>(i)] < 0) { ui->set_view_index(1); patchBank.setViewShown(true); return; }   // the PATCH RUNNING chip: the patch page, by the PATCH tab's own route
            selectRadio(chipRadios[static_cast<std::size_t>(i)]);
        });
        ui->on_patch_stop_clicked([&] { patchBank.stopPatch(); });
    }
    // ---- STAGE S5: Link tuning, Start together and the saved layout (docs/multi-radio-records/screen-s5.md) ----
    {
        auto& wm = ui->global<WorkspaceModel>();
        // WHAT WAS SAVED comes back at the start: the chosen layout, each radio's splitter, Link and the radios left out of the group. The selected radio and the page wait for their radios (restoreDue, in the
        // tick). Nothing here writes: the record is changed only by what the user does from now on (a restart that comes back with one radio leaves the saved eight-radio layout as it was).
        wsMemory.load(duties.interfaceHalf().view3d);
        const SavedWorkspace& sv = wsMemory.saved();
        foxsdr::slintgaps::FrequencyLock::instance().setMask(sv.locked);   // the radios whose frequency was locked when the window last closed (slint-gaps.md item 3)
        if (sv.present) {
            workspace.setLayout(sv.layout);
            std::vector<float> sp(sv.splits.begin(), sv.splits.end());
            wm.set_splits(std::make_shared<slint::VectorModel<float>>(std::move(sp)));
            linkGroup.restore(sv.linkOn, sv.excluded);
        }
        wm.on_link_toggled([&] { linkGroup.setOn(!linkGroup.on(), workspace.mask()); });
        wm.on_pane_link_clicked([&](int r) { (void)linkGroup.setLinked(r - 1, !linkGroup.linked(r - 1, workspace.mask()), workspace.mask()); });
        // START TOGETHER is ONE command, RUN 1 aimed at every radio (FOXAPI_TARGET_ALL_RADIOS), which the engine applies in one pass. In a bounded run the host also MEASURES what "together" came to: the engine
        // stamps each frame with its own clock (FoxSpectrumInfo.unixMs), so the first frame each started radio publishes afterwards is read as soon as it is there and the spread between the first and the
        // last radio's is the answer (state workspace.together). The product does not measure: it sends the command.
        wm.on_together_clicked([&] {
            const bool probe = bounded.bounded() && FOXAPI_HAS(api, read_radio_spectrum);
            std::array<std::uint64_t, kMaxRadios> before{};
            std::array<bool, kMaxRadios> want{};
            float one[1] = {0.f};
            int expected = 0;
            if (probe) {
                for (int s = 0; s < kMaxRadios; ++s) {
                    if (!workspace.occupied(s) || (deckStates[static_cast<std::size_t>(s)].flags & FOXAPI_RX_RUNNING) != 0u) { continue; }
                    FoxSpectrumInfo info{}; info.structSize = sizeof(info);
                    (void)api->read_radio_spectrum(session, static_cast<std::uint32_t>(s) + 1u, 0, &info, one, 1);
                    before[static_cast<std::size_t>(s)] = info.seq;
                    want[static_cast<std::size_t>(s)] = true;
                    ++expected;
                }
            }
            const auto t0 = std::chrono::steady_clock::now();
            FoxCommand c = op(FOXAPI_OP_RUN); c.ival[0] = 1;
            submit(c, FOXAPI_TARGET_ALL_RADIOS);
            if (!probe) { return; }
            std::array<long long, kMaxRadios> engineMs{};
            std::array<double, kMaxRadios> hostMs{};
            std::array<bool, kMaxRadios> got{};
            int have = 0;
            while (have < expected && std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(3000)) {
                for (int s = 0; s < kMaxRadios; ++s) {
                    if (!want[static_cast<std::size_t>(s)] || got[static_cast<std::size_t>(s)]) { continue; }
                    FoxSpectrumInfo info{}; info.structSize = sizeof(info);
                    const int32_t rc = api->read_radio_spectrum(session, static_cast<std::uint32_t>(s) + 1u, before[static_cast<std::size_t>(s)], &info, one, 1);
                    if (rc >= 0 && rc != FOXAPI_NO_CHANGE && info.seq > before[static_cast<std::size_t>(s)]) {
                        got[static_cast<std::size_t>(s)] = true;
                        engineMs[static_cast<std::size_t>(s)] = info.unixMs;
                        hostMs[static_cast<std::size_t>(s)] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                        ++have;
                    }
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            long long eMin = 0, eMax = 0; double hMin = 0, hMax = 0; bool first = true;
            for (int s = 0; s < kMaxRadios; ++s) {
                if (!got[static_cast<std::size_t>(s)]) { continue; }
                if (first) { eMin = eMax = engineMs[static_cast<std::size_t>(s)]; hMin = hMax = hostMs[static_cast<std::size_t>(s)]; first = false; }
                eMin = std::min(eMin, engineMs[static_cast<std::size_t>(s)]); eMax = std::max(eMax, engineMs[static_cast<std::size_t>(s)]);
                hMin = std::min(hMin, hostMs[static_cast<std::size_t>(s)]); hMax = std::max(hMax, hostMs[static_cast<std::size_t>(s)]);
            }
            char b[200];
            std::snprintf(b, sizeof(b), "radios=%d first=%d engineSpreadMs=%lld hostFirstMs=%.1f hostLastMs=%.1f hostSpreadMs=%.1f", expected, have, eMax - eMin, hMin, hMax, hMax - hMin);
            togetherNote = b;
            std::fprintf(stderr, "foxsdr-slint: start together: %s\n", b);
        });
    }
    // The status bar's two keys open the SYSTEM bank's report sheet through the report-open effect (system_publish.cpp: applyReportOpen -> the page of that kind).
    ui->on_feature_request_clicked([&] { ui->global<SystemEvents>().invoke_report_open(0); });
    ui->on_bug_report_clicked([&] { ui->global<SystemEvents>().invoke_report_open(1); });

    // ---- the command palette ----
    // ---- where a search row leads (find_table.hpp): the section is opened as a click on the rail would, a closed group inside it is opened, and the control is brought into view and marked ----
    const auto openSectionAt = [&](int bank, int row) {
        bankIndex = bank; ui->set_bank_index(bank);
        if (bank == 4 && row == 9) { ui->set_about_open(true); return; }
        if (bank == 2 && row == 0) { ui->global<ToolsEvents>().invoke_scope_clicked(); return; }
        if (bank == 0 && row == 5) { if (!transmitBank.pageOpen()) { transmitBank.togglePage(); } return; }   // Transmit: its page, and nothing on it is pressed
        openSections[bank].insert(row);
        helpLastRow[static_cast<std::size_t>(bank)] = row;
        if (bank == 4) { systemBank.sectionOpened(row); }
        if (bank == 2 && row == 1) { systemBank.sectionOpened(4); }
        if (bank == 1 && !publisher.simpleMenus()) { publisher.openDecodeRow(row); }
    };
    const auto sectionName = [&](int bank, int row) -> std::string {
        if (publisher.simpleMenus() && bank == 1 && row == 1) { return cascade::i18n::tr("Your plugins"); }
        if (publisher.simpleMenus() && bank == 1 && row == 5) { return cascade::i18n::tr("All output"); }
        if (bank == 1 && row >= 0 && row < 6) {   // the DECODE panel's rows are read from what it draws ("Plugins (1 refused)", a map plugin's own title)
            static const int kKind[6] = {0, 3, 4, 5, 6, 4};
            if (const auto rows = ui->get_decode_rows()) {
                for (std::size_t i = 0; i < rows->row_count(); ++i) {
                    const auto r = rows->row_data(i);
                    if (r && r->kind == kKind[row]) { return std::string(r->name); }
                }
            }
        }
        const char* name = foxsdr::slintfind::railName(bank, row);
        return *name != '\0' ? std::string(cascade::i18n::tr(name)) : std::string();
    };
    // A section's own row in the box: opened as above, then brought into view and marked like any other find. Scope and About are a window and a sheet, so there is nothing on the rail to mark.
    const auto goToSection = [&](int bank, int row) {
        openSectionAt(bank, row);
        if (publisher.simpleMenus() && bank == 1 && row == 0) { publisher.openStorePage(); }
        if ((bank == 4 && row == 9) || (bank == 2 && row == 0)) { return; }
        ui->set_rail_folded(false);
        foxsdr::slintfind::Reveal::Want want;
        want.region = foxsdr::slintfind::Reveal::Region::Panel;
        want.section = sectionName(bank, row);
        if (publisher.simpleMenus() && bank == 1) {   // Simple draws a list of plugins and no section rows
            want.section.clear();
            want.labels = {cascade::i18n::tr("Your plugins"), cascade::i18n::tr("Plugin menus")};
        }
        findReveal.start(std::move(want));
    };
    const auto goToFeature = [&](int index) {
        namespace sf = foxsdr::slintfind;
        const sf::Feature& f = sf::features()[static_cast<std::size_t>(index)];
        sf::Reveal::Want want;
        const std::string anchors = f.anchor;   // "|" parts a control's two faces
        for (std::size_t from = 0; !anchors.empty() && from <= anchors.size();) {
            const std::size_t bar = std::min(anchors.find('|', from), anchors.size());
            const std::string english = anchors.substr(from, bar - from);
            const std::string shown = cascade::i18n::tr(english.c_str());
            want.labels.push_back(shown);
            if (shown != english) { want.labels.push_back(english); }
            from = bar + 1;
        }
        if (anchors == "@channels") {   // the Channels control wears one of two faces: its key, or the number box while a channel is in use
            const auto& channels = ui->global<ChannelModel>();
            want.labels = {channels.get_mode() == 2 ? std::string(cascade::i18n::tr("Channel number")) : std::string(channels.get_text())};
        }
        if (anchors == "@mode") {   // the key that shows the mode in use: there in both shapes of the strip
            want.labels.clear();
            if (const auto modes = ui->get_modes()) {
                if (const auto m = modes->row_data(static_cast<std::size_t>(ui->get_mode_index()))) { want.labels.push_back(std::string(*m)); }
            }
        }
        findReveal.cancel();
        switch (f.where) {
            case sf::Where::Section: {
                ui->set_rail_folded(false);
                if (f.bank == 4 && f.row == 8 && !systemBank.testerShown()) {   // there is no tester row to open: say where it would be
                    if (laneXp) { laneXp->openHelpFeature(f.id); }
                    return;
                }
                openSectionAt(f.bank, f.row);
                const std::string group = f.fold;
                if (group.rfind("s1:", 0) == 0 && laneS1p) { laneS1p->openGroup(group.substr(3)); }
                if (group.rfind("s5:", 0) == 0 && s5p) { s5p->openMore(); }
                if (group.rfind("m:", 0) == 0 && laneMp) { laneMp->openClarifier(); }
                if (group.rfind("s3:", 0) == 0 && laneS3p) { laneS3p->openRawFiles(); }
                if (publisher.simpleMenus() && f.bank == 1 && f.row == 0) { publisher.openStorePage(); }
                if (publisher.simpleMenus() && f.bank == 1 && f.row == 5) { ui->global<MenuEvents>().invoke_all_output(); }
                if ((f.bank == 4 && f.row == 9) || (f.bank == 2 && f.row == 0)) { return; }   // a sheet and a window of their own
                want.region = sf::Reveal::Region::Panel;
                want.section = sectionName(f.bank, f.row);
                if (f.bank == 1 && f.row == 5 && !publisher.simpleMenus()) {   // Expert's text output is a key inside the drawer
                    const std::string key(ui->get_output_key_label());
                    if (!key.empty()) { want.labels = {key}; }
                }
                if (f.bank == 1 && f.row >= 2 && f.row <= 4 && publisher.simpleMenus()) {   // Simple draws one list for these
                    want.section.clear();
                    want.labels = {cascade::i18n::tr("Your plugins"), cascade::i18n::tr("Plugin menus")};   // with nothing fitted the list has no heading: the panel's first line
                }
                findReveal.start(std::move(want));
                return;
            }
            case sf::Where::Strip: want.region = sf::Reveal::Region::Strip; findReveal.start(std::move(want)); return;
            case sf::Where::Spectrum: want.region = sf::Reveal::Region::Spectrum; findReveal.start(std::move(want)); return;
            case sf::Where::TitleBar: want.region = sf::Reveal::Region::TitleBar; findReveal.start(std::move(want)); return;
            case sf::Where::StatusBar: want.region = sf::Reveal::Region::StatusBar; findReveal.start(std::move(want)); return;
            case sf::Where::AppMenu:
                if (f.menu == 611 && !(tourp && tourp->entryAllowed())) { return; }
                ui->invoke_menu_activated(f.menu);
                return;
            case sf::Where::How:
                if (f.bank >= 0) { openSectionAt(f.bank, f.row); }
                if (laneXp) { laneXp->openHelpFeature(f.id); }
                return;
        }
    };
    const auto rebuildPalette = [&](const std::string& query) {
        paletteActions.clear();
        const std::string q = lower(query);
        const auto matches = [&](const std::string& s) { return q.empty() || lower(s).find(q) != std::string::npos; };
        const auto add = [&](const char* kind, const std::string& title, const std::string& detail, std::function<void()> fn, const std::string& english = std::string()) {
            if (matches(title) || matches(detail) || (!english.empty() && matches(english))) { paletteActions.push_back({kind, title, detail, std::move(fn)}); }   // `english`: the row's own words, typed in English
        };
        double hz = 0;
        if (!q.empty() && parseFrequencyHz(query, hz)) { paletteActions.push_back({"FREQUENCY", cascade::core::formatText(cascade::i18n::tr("Tune to %s"), fmtMHz(hz).c_str()), cascade::i18n::tr("the receiver"), [=] { setFrequency(hz, FOXAPP_TUNE_FROM_TYPED); }}); }
        // CHANNELS (lane CH1): "cb 19", "pmr 8", "marine 16", "channel 16", "cb" - found by the plan's rules, not by a substring of a title
        std::size_t channelFrom = 0, channelTo = 0;   // these rows, and whether they name one channel (they then lead the box)
        bool channelNumbered = false;
        if (!q.empty() && channelsp) {
            channelFrom = paletteActions.size();
            for (foxsdr::slintchannels::SearchRow& r : channelsp->searchRows(query)) {
                channelNumbered = channelNumbered || r.numbered;
                paletteActions.push_back({"CHANNEL", r.title, r.detail, std::move(r.run)});
            }
            channelTo = paletteActions.size();
        }
        const char* bankNames[5] = {FOX_TR_NOOP("Signal path"), FOX_TR_NOOP("Decode"), FOX_TR_NOOP("Tools"), FOX_TR_NOOP("Extend"), FOX_TR_NOOP("System")};
        for (int b = 0; b < 5; ++b) { add("BANK", cascade::i18n::tr(bankNames[b]), cascade::i18n::tr("show the bank"), [=, &bankIndex] { bankIndex = b; ui->set_bank_index(b); }, std::string(bankNames[b]) + " show the bank"); }
        for (int m = 0; m < 8; ++m) { add("MODE", cascade::core::formatText(cascade::i18n::tr("Mode %s"), std::string(modeName(demodOfIndex(m))).c_str()), cascade::i18n::tr("demodulation"), [=] { setMode(demodOfIndex(m)); }, std::string("Mode ") + modeName(demodOfIndex(m)) + " demodulation"); }
        for (const auto& bm : lists.bookmarks) { const auto id = bm.id; add("BOOKMARK", bm.name, fmtMHz(bm.hz), [=] { FoxCommand c = op(FOXAPI_OP_BOOKMARK_TUNE); c.ival[0] = static_cast<int64_t>(id); submit(c); }); }
        // THE PLUGIN MENUS' SWITCH, found by its two labels (the switch itself is at the top of the DECODE panel)
        for (const bool simple : {true, false}) {
            add("SETTING", simple ? cascade::i18n::tr("Plugin menus: Simple") : cascade::i18n::tr("Plugin menus: Expert"), cascade::i18n::tr("Decode bank"), [=, &bankIndex] {
                bankIndex = 1;
                ui->set_bank_index(1);
                ui->global<MenuEvents>().invoke_mode_chosen(simple);
            }, FOX_TR_NOOP("Decode bank"));
        }
        if (!q.empty()) { add("SETTING", cascade::i18n::tr("Simple view"), cascade::i18n::tr("Show only what a beginner needs"), [&simpleBank] { simpleBank->setSimple(true); }); }   // the way in from the Standard view (typed text only: the box's first list is unchanged); the way back is "Show all controls"
        for (const auto& pl : lists.pluginNames) { add("PLUGIN", pl, publisher.simpleMenus() ? cascade::i18n::tr("plugin") : cascade::i18n::tr("fitted module"), [=, &bankIndex, &publisher] { bankIndex = 1; ui->set_bank_index(1); publisher.pickModule(pl); }, publisher.simpleMenus() ? FOX_TR_NOOP("plugin") : FOX_TR_NOOP("fitted module")); }   // the DECODE bank beside it, and the module shown (lane E29)
        // PLUGINS' NOTICES (0.99.118): each one is found by the word "notice" and by its title, and opens its plugin's page, where the Notices heading is. Only
        // for typed text: the box's first list is not the place for them.
        if (!q.empty()) {
            for (const foxsdr::slintnotices::SearchRow& r : notices.searchRows()) {
                add("NOTICE", r.title, r.detail, [&publisher, &bankIndex, &ui, file = r.file] {
                    bankIndex = 1;
                    ui->set_bank_index(1);
                    (void)publisher.openModulePage(file);
                });
            }
        }
        const char* settings[] = {FOX_TR_NOOP("Display"), FOX_TR_NOOP("Key bindings"), FOX_TR_NOOP("Updates"), FOX_TR_NOOP("Language"), FOX_TR_NOOP("Diagnostics"), FOX_TR_NOOP("Usage reporting"), FOX_TR_NOOP("Serial ports")};
        // the contract's logical rows of bank 4, in the order of `settings`: Display 0, Key bindings 5, Updates 3, Language 1, Diagnostics 6, Usage reporting 7, Serial ports 4
        static const int kRowOf[7] = {0, 5, 3, 1, 6, 7, 4};
        for (int i = 0; i < 7; ++i) { const int row = kRowOf[i]; add("SETTING", cascade::i18n::tr(settings[i]), cascade::i18n::tr("System bank"), [row, &goToSection] { goToSection(4, row); }, std::string(settings[i]) + " System bank"); }
        std::size_t helpFrom = 0, helpTo = 0;   // the rows that came from a help topic's words: after everything that matched by its own name
        // EVERY SECTION OF EVERY BANK, and the controls the help describes (drive fixes 2, item 6): typed text found only the five banks, seven SYSTEM sections, modes, bookmarks and plugins - no TOOLS section
        // ("Export" found nothing) and no control. A section is found by its name in the language in force or in English, a control by the help topic that names it (title, sentences, key words), and either opens
        // its bank and unfolds its section as a click on the rail would.
        {
            static const char* const kBankWords[5] = {FOX_TR_NOOP("SIGNAL"), FOX_TR_NOOP("DECODE"), FOX_TR_NOOP("TOOLS"), FOX_TR_NOOP("EXTEND"), FOX_TR_NOOP("SYSTEM")};   // not-translated: the rail's own bank names
            std::set<std::pair<int, int>> listed;
            for (foxsdr::slintfind::Section s : foxsdr::slintfind::sections()) {
                if (s.bank == 4 && (s.row < 8 && s.row != 2)) { continue; }   // offered above as settings
                if (publisher.simpleMenus() && s.bank == 1) {   // Simple's DECODE panel has "Your plugins", "All output" and Get plugins: the sections it does not draw are not offered
                    if (s.row == 2 || s.row == 3 || s.row == 4) { continue; }
                    if (s.row == 1) { s.name = FOX_TR_NOOP("Your plugins"); }
                    if (s.row == 5) { s.name = FOX_TR_NOOP("All output"); }
                }
                if (s.bank == 4 && s.row == 8 && !systemBank.testerShown()) { continue; }
                const std::string shown = cascade::i18n::tr(s.name);
                if (!matches(shown) && !matches(s.name)) { continue; }
                listed.insert({s.bank, s.row});
                const int b = s.bank, r = s.row;
                if (publisher.simpleMenus() && b == 1 && r == 5) { paletteActions.push_back({"SECTION", shown, cascade::core::formatText(cascade::i18n::tr("%s bank"), cascade::i18n::tr(kBankWords[b])), [=, &openSectionAt] { openSectionAt(b, r); ui->global<MenuEvents>().invoke_all_output(); }}); continue; }
                paletteActions.push_back({"SECTION", shown, cascade::core::formatText(cascade::i18n::tr("%s bank"), cascade::i18n::tr(kBankWords[b])), [=, &goToSection] { goToSection(b, r); }});
            }
            helpFrom = paletteActions.size();
            if (!q.empty()) {
                const auto& topics = foxsdr::slintlanex::helpTopics();
                for (const int ti : foxsdr::slintlanex::searchTopics(query)) {
                    const foxsdr::slintlanex::HelpTopic& t = topics[static_cast<std::size_t>(ti)];
                    if (t.bank < 0 || t.row < 0 || listed.count({t.bank, t.row}) > 0) { continue; }
                    listed.insert({t.bank, t.row});
                    const int b = t.bank, r = t.row;
                    paletteActions.push_back({"CONTROL", foxsdr::slintlanex::titleOf(t), cascade::core::formatText(cascade::i18n::tr("%s bank"), cascade::i18n::tr(kBankWords[b])), [=, &goToSection] { goToSection(b, r); }});
                }
            }
            helpTo = paletteActions.size();
        }
        if (tourp && tourp->entryAllowed()) { add("PAGE", cascade::i18n::tr("Take the tour"), cascade::i18n::tr("what FoxSDR can do"), [&] { tourp->startByHand(); }, FOX_TR_NOOP("what FoxSDR can do")); }   // the first-launch tour
        add("PAGE", cascade::i18n::tr("Request a feature"), cascade::i18n::tr("send a request to the FoxSDR team"), [&] { systemBank.openReport(0); }, "Request a feature: send a request to the FoxSDR team");
        add("PAGE", cascade::i18n::tr("Report a bug / dislike"), cascade::i18n::tr("send a report to the FoxSDR team"), [&] { systemBank.openReport(1); }, "Report a bug / dislike: send a report to the FoxSDR team");
        add("ABOUT", cascade::i18n::tr("About FoxSDR"), cascade::i18n::tr("version, licences"), [&] { ui->set_about_open(true); }, "About FoxSDR: version, licences");
        // EVERYTHING ELSE, BY THE WORDS PEOPLE USE (find_table.hpp), AND THE DECODERS OF THE CATALOGUE THE WINDOW HOLDS. Typed text only. The order: the better match first; at the same match
        // what the box always listed, then a decoder, then something done to the receiver, then a setting; rows found only through a help topic's words last. A channel typed with its number
        // ("cb 19") comes first of all; a plan's name alone ("cb", "PMR446") shows the Channels control first and the plans straight after it.
        if (!q.empty()) {
            namespace sf = foxsdr::slintfind;
            struct Rank { int tier; int group; };
            std::vector<Rank> rank;
            for (std::size_t i = 0; i < paletteActions.size(); ++i) {
                const PaletteAction& a = paletteActions[i];
                int tier = sf::matchTier(query, a.title);
                if (tier < 0) { tier = 3; }
                if (i >= helpFrom && i < helpTo) { tier = 4; }
                if (std::string(a.kind) == "FREQUENCY") { tier = -1; }
                rank.push_back({tier, 0});
                if (i >= channelFrom && i < channelTo) { rank.back() = channelNumbered ? Rank{-1, 0} : Rank{0, 25}; }
            }
            const auto listedAlready = [&](const std::string& title) {
                return std::any_of(paletteActions.begin(), paletteActions.end(), [&](const PaletteAction& a) { return a.title == title && (std::string(a.kind) == "SECTION" || std::string(a.kind) == "SETTING" || std::string(a.kind) == "PLUGIN"); });
            };
            for (const sf::Hit& h : sf::searchFeatures(query)) {
                const sf::Feature& f = sf::features()[static_cast<std::size_t>(h.feature)];
                const std::string name = sf::nameOf(f);
                if (f.where == sf::Where::Section && *f.anchor == '\0' && *f.fold == '\0' && listedAlready(name)) { continue; }   // the section's own row says it
                const char* kind = f.where == sf::Where::How ? "HOW TO" : f.operating ? "CONTROL" : "SETTING";   // not-translated: the palette's kinds
                const int at = h.feature;
                paletteActions.push_back({kind, name, f.where == sf::Where::How ? std::string(cascade::i18n::tr(f.how)) : sf::whereOf(f), [at, &goToFeature] { goToFeature(at); }});
                rank.push_back({h.tier, f.operating ? 20 : 30});
            }
            std::vector<sf::CatalogueRow> catalogue;   // what the engine already holds: nothing is fetched for a search
            readList(FOXAPI_LIST_CATALOGUE, [&](const FoxListItem& it) { catalogue.push_back({it.detail, it.name, (it.flags & FOXAPI_ITEM_INSTALLED) != 0u}); });
            for (const sf::PluginHit& h : sf::searchPlugins(query, catalogue)) {
                std::string module;   // the fitted module of that name, when there is one
                for (const auto& pl : lists.pluginNames) { if (sf::fold(pl) == sf::fold(h.name)) { module = pl; } }
                if (h.fitted || !module.empty()) {
                    std::string file;
                    if (!world.fact(("fact.store." + h.id + ".installedFile").c_str(), file)) { file.clear(); }
                    const std::string title = module.empty() ? h.name : module;
                    if (listedAlready(title)) { continue; }
                    paletteActions.push_back({"PLUGIN", title, publisher.simpleMenus() ? cascade::i18n::tr("plugin") : cascade::i18n::tr("fitted module"), [=, &bankIndex, &publisher, &ui] {
                        bankIndex = 1;
                        ui->set_bank_index(1);
                        if (!module.empty()) { publisher.pickModule(module); } else if (file.empty() || !publisher.openModulePage(file)) { publisher.openStorePage(); }
                    }});
                } else {
                    std::string title;
                    cascade::core::formatUtf8(title, cascade::i18n::tr("Get: %s"), h.name.c_str());
                    const std::string id = catalogue.empty() ? std::string() : h.id;
                    paletteActions.push_back({"PLUGIN", title, cascade::i18n::tr("Plugin store"), [id, &bankIndex, &publisher, &extendBank, &ui] {
                        bankIndex = 1;
                        ui->set_bank_index(1);
                        publisher.openStorePage();
                        if (!id.empty()) { extendBank.openPluginPage(id); }
                    }});
                }
                rank.push_back({h.tier, 10});   // the decoder itself before the controls that mention it
            }
            std::vector<std::size_t> order(paletteActions.size());
            for (std::size_t i = 0; i < order.size(); ++i) { order[i] = i; }
            std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return rank[a].tier != rank[b].tier ? rank[a].tier < rank[b].tier : rank[a].group < rank[b].group; });
            std::vector<PaletteAction> sorted;
            sorted.reserve(order.size());
            for (const std::size_t i : order) { sorted.push_back(std::move(paletteActions[i])); }
            paletteActions = std::move(sorted);
        }
        const std::size_t most = q.empty() ? 12u : 40u;   // the box shows eight and scrolls
        if (paletteActions.size() > most) { paletteActions.resize(most); }
        std::vector<PaletteResult> results;
        for (std::size_t i = 0; i < paletteActions.size(); ++i) { results.push_back({ss(paletteActions[i].kind), ss(paletteActions[i].title), ss(paletteActions[i].detail), static_cast<int>(i)}); }
        ui->set_palette_results(std::make_shared<slint::VectorModel<PaletteResult>>(std::move(results)));
    };
    rebuildPalette("");
    ui->on_palette_query_changed([&](slint::SharedString q) { rebuildPalette(std::string(q)); });
    ui->on_palette_activated([&](int id) { if (id >= 0 && id < static_cast<int>(paletteActions.size())) { findReveal.cancel(); if (simpleBank->simple() && !foxsdr::simplearound::findRowStays(paletteActions[static_cast<std::size_t>(id)].kind, ui->global<::SimpleView>().get_face() == 0)) { visitStandard(); } paletteActions[static_cast<std::size_t>(id)].run(); } });   // a new choice takes the last mark away

    // ---- the shortcuts, by config id (the key table of the ImGui window, as the user has SAVED it: docs 6.56) ----
    // The root FocusScope names a key press and asks here; the answer is the config id of the action that holds the chord in the saved table (the interface half the
    // host keeps, so a rebinding the Key bindings body has just saved answers on the very next press), "" when nothing does.
    // CTRL+= AND CTRL+- STEP THE INTERFACE SIZE (window-gaps-2, row 145), as the classic's handleInterfaceScaleKeys does: from the size in force to the next of 100 to 250 %, ALONGSIDE whatever the key table binds the chord
    // to (stock: the spectrum zoom, which the classic also does on the same press). Answered here, where a key reaches the window and not a text field.
    const auto stepUiSize = [&](int dir) {
        const int next = foxsdr::slintlook::stepUiSizePercent(static_cast<int>(std::lround(static_cast<double>(ui->window().scale_factor()) * 100.0)), dir);
        for (int i = 0; next > 0 && i < cascade::gui::uiscale::kStepCount; ++i) { if (cascade::gui::uiscale::kSteps[i] == next) { systemBank.setInterfaceSize(i + 1); } }
    };
    ui->on_key_answer([&](slint::SharedString key, bool ctrl, bool shift, bool alt, bool glyphShifted) {
        foxsdr::slintsystem::KeyPress press;
        press.key = std::string(key);
        press.ctrl = ctrl; press.shift = shift; press.alt = alt; press.glyphShifted = glyphShifted;
        if (ctrl && !alt && (press.key == "Plus" || press.key == "Equal" || press.key == "NumPlus")) { stepUiSize(1); }
        else if (ctrl && !shift && !alt && (press.key == "Minus" || press.key == "NumMinus")) { stepUiSize(-1); }
        return ss(foxsdr::slintsystem::shortcutForPress(press, foxsdr::slintsystem::keyTableFromConfig(duties.interfaceHalf().keyBindings)));
    });
    // A PNG of the window to `path` ("" = the refusal); the screenshot key stamps a name under the settings file's screenshots folder,
    // the scripted input's `shot` names its own file (relative to that folder, or absolute).
    const auto screenshotTo = [&](const std::string& pathIn) -> std::string {
        auto shot = ui->window().take_snapshot();
        if (!shot) { return cascade::i18n::tr("the snapshot was refused"); }
        std::filesystem::path dir = std::filesystem::path(configPath).parent_path() / "screenshots";
        std::filesystem::path path(pathIn);
        if (path.is_relative()) { path = dir / path; }
        std::error_code ec; std::filesystem::create_directories(path.parent_path(), ec);
        std::vector<unsigned char> out;
        const auto sink = [](void* ctx, void* data, int size) { auto* v = static_cast<std::vector<unsigned char>*>(ctx); const auto* b = static_cast<const unsigned char*>(data); v->insert(v->end(), b, b + size); };
        stbi_write_png_to_func(sink, &out, static_cast<int>(shot->width()), static_cast<int>(shot->height()), 4, shot->begin(), static_cast<int>(shot->width()) * 4);
        std::FILE* f = std::fopen(path.string().c_str(), "wb");
        if (f == nullptr) { return cascade::core::formatText(cascade::i18n::tr("cannot write %s"), path.string().c_str()); }
        std::fwrite(out.data(), 1, out.size(), f); std::fclose(f);
        std::fprintf(stderr, "foxsdr-slint: screenshot %s\n", path.string().c_str());
        return std::string();
    };
    std::chrono::steady_clock::time_point savedNoteUntil{};
    const auto screenshot = [&] {
        const std::time_t t = std::time(nullptr); char stamp[32]; std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", std::localtime(&t));
        const std::string name = std::string("foxsdr-") + stamp + ".png";
        const std::string why = screenshotTo(name);
        if (!why.empty()) { std::fprintf(stderr, "foxsdr-slint: %s\n", why.c_str()); }
        const std::string path = (std::filesystem::path(configPath).parent_path() / "screenshots" / name).string();
        ui->set_saved_note(ss(why.empty() ? cascade::core::formatText(cascade::i18n::tr("Saved %s"), path.c_str()) : cascade::core::formatText(cascade::i18n::tr("The file could not be written: %s"), why.c_str())));
        savedNoteUntil = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    };
    ui->on_shortcut([&](slint::SharedString idS) {
        const std::string id(idS);
        if (vehicle.shortcut(id)) { return; }   // vehicle mode: its own STOP / START, the sound keys; nothing else works what its screen covers
        if (simpleBank->simple() && !foxsdr::simplearound::shortcutShows(id, ui->global<::SimpleView>().get_face() == 0)) { return; }   // the Simple view: a key does something that is seen there, or nothing
        if (id == "startStop") { FoxCommand c = op(FOXAPI_OP_RUN); c.ival[0] = (state.flags & FOXAPI_RX_RUNNING) ? 0 : 1; submit(c); }
        else if (id == "mute") {
            if (cascade::gui::pluginMuteDown(state)) { holdAttentionUntil = std::chrono::steady_clock::now() + kHoldAttention; }
            FoxCommand c = op(FOXAPI_OP_SET_MUTED); c.ival[0] = (state.flags & FOXAPI_RX_MUTED) ? 0 : 1; submit(c);
        }
        else if (id == "volumeUp") { setVolume(state.volume + 0.05); }
        else if (id == "volumeDown") { setVolume(state.volume - 0.05); }
        else if (id == "squelchUp") { setSquelch(std::min(0.0, (squelchAuto(state.squelchDb) ? -120.0 : state.squelchDb) + 2.0)); }
        else if (id == "squelchDown") { setSquelch(std::max(-120.0, (squelchAuto(state.squelchDb) ? -120.0 : state.squelchDb) - 2.0)); }
        else if (id == "modeNFM") { setMode(FOXAPI_DEMOD_NFM); } else if (id == "modeWFM") { setMode(FOXAPI_DEMOD_WFM); }
        else if (id == "modeAM") { setMode(FOXAPI_DEMOD_AM); } else if (id == "modeDSB") { setMode(FOXAPI_DEMOD_DSB); }
        else if (id == "modeUSB") { setMode(FOXAPI_DEMOD_USB); } else if (id == "modeCW") { setMode(FOXAPI_DEMOD_CW); }
        else if (id == "modeLSB") { setMode(FOXAPI_DEMOD_LSB); } else if (id == "modeRAW") { setMode(FOXAPI_DEMOD_RAW); }
        else if (id == "tuneStepUp") { stepTune(1, tuneStepHz); } else if (id == "tuneStepDown") { stepTune(-1, tuneStepHz); }
        else if (id == "tuneSpanUp") { stepTune(1, currentView().spanHz); } else if (id == "tuneSpanDown") { stepTune(-1, currentView().spanHz); }
        else if (id == "quickTune") { ui->invoke_edit_requested(); }
        else if (id == foxsdr::slintsystem::kShortcutHelp) { if (laneXp) { laneXp->openHelp(); } }   // lane X, G5-14: Ctrl+F1
        else if (id == foxsdr::slintsystem::kShortcutOverlay) { laneC.openShortcuts(foxsdr::slintsystem::keyTableFromConfig(duties.interfaceHalf().keyBindings)); }   // U10
        else if (id == "zoomIn") { zoomView(kZoomPerNotch, 0.5); } else if (id == "zoomOut") { zoomView(1.0 / kZoomPerNotch, 0.5); } else if (id == "zoomReset") { selected().resetView(); zoomWentFull(); }
        else if (id == "record") { FoxCommand c = op(FOXAPI_OP_RECORD_AUDIO); c.ival[0] = (state.flags & FOXAPI_RX_RECORDING_AUDIO) ? 0 : 1; submit(c); }
        else if (id == "screenshot") { screenshot(); }
        else if (id == "fullscreen") { windowUserTouched = true; ui->window().set_maximized(!ui->window().is_maximized()); }
        else if (id == "bankSignal") { bankIndex = 0; ui->set_bank_index(0); } else if (id == "bankDecode") { bankIndex = 1; ui->set_bank_index(1); }
        else if (id == "bankView") { bankIndex = 2; ui->set_bank_index(2); } else if (id == "bankExtend") { bankIndex = 3; ui->set_bank_index(3); }
        else if (id == "bankSystem") { bankIndex = 4; ui->set_bank_index(4); }
        else if (id == "openSettings") { bankIndex = 4; ui->set_bank_index(4); openSections[4].insert(5); }
        // STAGE S5: Ctrl+1 to Ctrl+8 select a radio (one that is not open is left alone), Alt+PageUp / Alt+PageDown turn the page of radios (where One is shown, they select the neighbouring radio)
        else if (id.size() == 12 && id.rfind("selectRadio", 0) == 0 && id[11] >= '1' && id[11] <= '8') { const int r = id[11] - '0'; if (workspace.occupied(r - 1)) { selectRadio(r); } }
        else if (id == "radioPagePrev" || id == "radioPageNext") {
            const int dW = static_cast<int>(ui->get_win_w()), dH = static_cast<int>(ui->get_win_h());
            const bool oneShown = workspace.shownLayout(dW, dH) == kLayoutOne;
            if (workspace.stepPage(id == "radioPagePrev" ? -1 : 1, dW, dH, engineReads)) {
                const bool saved = oneShown ? wsMemory.userSelected(workspace.selectedRadio(), workspace.page()) : wsMemory.userPage(workspace.page());
                if (saved) { wsSaveSince = static_cast<long>(tickNo); }
            }
        }
        else if (id == "escape" && tourp && tourp->active()) { tourp->escape(); }   // the tour is on top of everything: Esc closes it first, and only it
        else if (id == "escape" && scopeBank.radarOn() && !ui->get_editing() && !ui->get_about_open()) { scopeBank.leaveRadar(); }   // the radar scope's second way out (aw.cpp 13589): not while a field is being edited
        else if (id == "escape") {
            // ONE LAYER A PRESS (docs 6.61, key_dispatch.hpp escapeStep): the import dialog, then the Plugin store's plugin page (back to the grid), else the overlays
            foxsdr::slintsystem::EscapeState open;
            open.importDialog = ui->get_import_dialog().shown;
            open.storePluginPage = extendBank.models().store.plugin.shown;
            switch (foxsdr::slintsystem::escapeStep(open)) {
                case foxsdr::slintsystem::EscapeStep::ImportDialog: ui->global<SignalEvents>().invoke_import_closed(); break;
                case foxsdr::slintsystem::EscapeStep::StorePluginPage: ui->global<ExtendEvents>().invoke_store_plugin_back(); break;
                case foxsdr::slintsystem::EscapeStep::Overlays: ui->set_editing(false); ui->set_about_open(false); ui->set_bias_question_open(false); laneC.closeOverlays(); if (laneKp) { laneKp->closeOverlays(); } if (laneXp) { laneXp->closeHelp(); } break;
            }
        }
        else if (id == "uiSizeAuto") { systemBank.setInterfaceSize(0); }   // Ctrl+0: back to Auto (saved; the look takes it on the next tick)
        else { std::fprintf(stderr, "foxsdr-slint: shortcut %s is not bound here\n", id.c_str()); }
    });

    // ---- the frameless window's chrome ----
    const auto scale = [&] { return ui->window().scale_factor(); };
    ui->on_title_drag([&](float dx, float dy) {
        windowUserTouched = true;
        const auto pos = ui->window().position();
        ui->window().set_position(slint::PhysicalPosition({pos.x + static_cast<int>(std::lround(dx * scale())), pos.y + static_cast<int>(std::lround(dy * scale()))}));
    });
    ui->on_title_double_clicked([&] { windowUserTouched = true; ui->window().set_maximized(!ui->window().is_maximized()); });
    // THE TITLE RAIL'S SYSTEM MENU (ledger row 14; sysmenu_win.hpp): the window's own, at the pointer. A bounded run raises no menu: it counts the asks (`state sysmenu.asks`) and reads the
    // entries the window's system menu holds (`state sysmenu.items`), which proves the handle is reachable without showing anything.
    auto sysMenu = std::shared_ptr<foxsdr::slintsysmenu::SystemMenu>(foxsdr::slintsysmenu::makeWindowsSystemMenu());
    auto sysMenuAsks = std::make_shared<int>(0);
    ui->on_system_menu_requested([&, sysMenu, sysMenuAsks](float, float) {
        ++*sysMenuAsks;
        if (bounded.bounded()) { return; }
        std::string note;
        if (!foxsdr::slintsysmenu::requestSystemMenu(*sysMenu, note)) { std::fprintf(stderr, "foxsdr-slint: %s\n", note.c_str()); }
    });
    sysMenuState = [sysMenu, sysMenuAsks](const std::string& what, std::string& out) {
        if (what == "asks") { out = std::to_string(*sysMenuAsks); return std::string(); }
        if (what == "items") { out = std::to_string(sysMenu->itemCount(sysMenu->window())); return std::string(); }
        return std::string("sysmenu.asks|items, not ") + what;
    };
    ui->on_brand_clicked([&] { openMenu(MenuKind::App, 12.f, 36.f); });
    ui->on_minimise_clicked([&] { windowUserTouched = true; ui->window().set_minimized(true); });
    ui->on_maximise_clicked([&] { windowUserTouched = true; ui->window().set_maximized(!ui->window().is_maximized()); });
    ui->on_close_clicked([&] { slint::quit_event_loop(); });
    // DRIVE FIXES 7. An edge that is dragged quickly is soon BEHIND the pointer, the pointer is then outside the window, and the edge's own press is taken away there (it hears no more
    // moves): the drag stopped short. So where the system can be asked (Windows) the drag follows the system's pointer and button from the press on: on every move the edge still hears
    // and on every tick, until the button is let go. A bounded run (the tests: their pointer is not the system's) and a system that cannot be asked keep to the edge's own moves.
    const auto askEdgeSize = [&](float px, float py) {   // (px, py): the pointer, in logical pixels of whichever frame this drag began in
        windowUserTouched = true;
        const auto sz = ui->window().size();
        const std::uint32_t limit = static_cast<std::uint32_t>(foxsdr::slintguard::kMaxWindowExtent);
        const foxsdr::slintlook::WindowFit fit = edgeDrag.at(px, py, scale(), winMinW, winMinH, limit, limit);
        if (fit.w == sz.width && fit.h == sz.height) { return; }
        ui->window().set_size(slint::PhysicalSize({fit.w, fit.h}));
        sizeMirror.asked(fit.w, fit.h);   // the mirror (the tick) puts the new size into win-w / win-h once the window has it
    };
    const auto edgeDragFollow = [&] {
        if (!edgeDrag.active() || !edgeDragBySystem) { return; }
        int cx = 0, cy = 0;
        bool down = false;
        if (!foxsdr::slintgaps::systemPointer(cx, cy, down) || !down) { edgeDrag.end(); edgeDragBySystem = false; return; }   // let go: the last size asked for stands
        const float sf = std::max(0.5f, scale());
        askEdgeSize(static_cast<float>(cx) / sf, static_cast<float>(cy) / sf);
    };
    ui->on_resize_drag_began([&](int edge) {
        int cx = 0, cy = 0;
        bool down = false;
        if (bounded.bounded() || !foxsdr::slintgaps::systemPointer(cx, cy, down)) { return; }
        const float sf = std::max(0.5f, scale());
        const auto sz = ui->window().size();
        edgeDrag.begin(edge, static_cast<float>(cx) / sf, static_cast<float>(cy) / sf, sz.width, sz.height);
        edgeDragBySystem = true;
    });
    ui->on_resize_drag([&](int edge, float px, float py) {   // (px, py) is where the pointer is in the window; the size never depends on the size the window has now
        if (edgeDragBySystem) { edgeDragFollow(); return; }
        const auto sz = ui->window().size();
        if (!edgeDrag.active() || edgeDrag.edge() != edge) { edgeDrag.begin(edge, px, py, sz.width, sz.height); }
        askEdgeSize(px, py);
    });
    ui->on_resize_drag_ended([&] { if (!edgeDragBySystem) { edgeDrag.end(); } });   // with the system's pointer the button ends the drag (edgeDragFollow), not the pointer leaving the window

    // ---- the pictures: one pane's work per visible pane, then its figures into the window ----
    // The plot of layout One: the pixels the spectrum and waterfall boxes of ui/main.slint lay their axes over. A pane's plot is its own size, passed the same way.
    // THE ONE-LAYOUT PLOT: the pixels the spectrum really has (the window reports them, main.slint one-plot-h / one-plot-w), 980 x 330 until it has
    PlotSize layoutOnePlot{980, 330};
    std::size_t airMarksMax = 0;   // window gaps lane 4: the most Airband marks any published picture had (a drive read-back)
    // The radio's spectrum frame. Today's engine API has one spectrum, the focused radio's; the per-radio read (read_radio_spectrum, engine stage 3) answers here by rv.slot.
    const auto readSpectrum = [&](RadioView& rv, FoxSpectrumInfo& info) -> int32_t {
        if (seam && seam->fake(rv.slot)) { return seam->spectrum(rv.slot, rv.sinceSeq, info, rv.bins.data(), static_cast<uint32_t>(rv.bins.size()), realState); }
        if (FOXAPI_HAS(api, read_radio_spectrum)) { return api->read_radio_spectrum(session, static_cast<uint32_t>(rv.slot) + 1u, rv.sinceSeq, &info, rv.bins.data(), static_cast<uint32_t>(rv.bins.size())); }
        return api->read_spectrum(session, rv.sinceSeq, &info, rv.bins.data(), static_cast<uint32_t>(rv.bins.size()));
    };
    // PER VISIBLE PANE: follow a retune that leaves the picture, read the radio's spectrum, paint its trace and waterfall on a new frame, and derive the figures around them
    // (axes laid out over `plot`, ribbon, marks, peak) into rv.fig. Touches no window property; `selectedRadio` adds the one thing only the selected radio feeds, the 3D history.
    const auto paneTick = [&](RadioView& rv, const PlotSize& plot, bool selectedRadio) {
        rv.plot = plot;
        PaneFigures& fig = rv.fig;
        fig = PaneFigures{};
        const FoxReceiverState& st = rv.state;
        // THE PANE THE AIRBAND MONITOR IS ON (AB1, 0.99.121): its marks, caption and hidden tuned band belong to the radio the monitor is on, which is the selected radio only when
        // that is the one it was put on; a monitor with no radio number yet (the section not read) stays with the selected pane, as it always was.
        const foxsdr::slinttools::AirbandModel& airM = toolsBank.models().airband;
        const bool airPane = airM.radio != 0 ? static_cast<int>(rv.slot) + 1 == airM.radio : selectedRadio;
        // THE PICTURE FOLLOWS A RETUNE THAT LEAVES IT (a beta tester, 2026-11-09: the waterfall left on 7 MHz after a switch to 3.5 MHz): a zoomed picture
        // (view.spanHz > 0) is a window in absolute Hz that no retune touched; when the tuned frequency moved since the last tick and landed outside it, the
        // picture is recentred on it at the same width, inside the baseband the source now delivers (core/view_follow.hpp, the rule shared with the ImGui
        // window). Not within ten ticks of a drag of the band: the hand has it.
        if (rv.view.spanHz > 0 && tickNo - rv.lastBandDragTick > 10 && !(airPane && airM.listening)) {   // not while the Airband monitor listens on this radio (the classic's rule)
            const double full = rv.fullSpan();
            const cascade::core::ViewFollow f = cascade::core::recentreOnRetune(rv.view.centreHz - rv.view.spanHz / 2.0, rv.view.centreHz + rv.view.spanHz / 2.0,
                                                                                st.centreHz - full / 2.0, st.centreHz + full / 2.0, rv.lastTunedHz, st.tunedHz);
            if (f.moved) { rv.view = {0.5 * (f.lowHz + f.highHz), f.highHz - f.lowHz}; }
        }
        rv.lastTunedHz = st.tunedHz;
        // the spectrum: only when the engine published a newer frame
        FoxSpectrumInfo info{}; info.structSize = sizeof(info);
        // A STOPPED radio that is zoomed or panned: no new frame comes, so the last one is read again and painted for the new view (no new waterfall line, nothing added to any history)
        const ViewWindow wanted = rv.currentView();
        const bool repaintOnly = (st.flags & FOXAPI_RX_RUNNING) == 0u && rv.picView.spanHz > 0 && (std::fabs(wanted.centreHz - rv.picView.centreHz) > 1.0 || std::fabs(wanted.spanHz - rv.picView.spanHz) > 1.0);
        if (repaintOnly) { rv.sinceSeq = 0; }
        const int32_t rc = readSpectrum(rv, info);
        const ViewWindow v = rv.currentView();
        fig.view = v;
        if (rc == FOXAPI_OK && info.copied > 0 && isNewFrame(info.seq, rv.sinceSeq)) {
            fig.newFrame = true;
            rv.sinceSeq = info.seq;
            rv.lastInfo = info;
            rv.frame.assign(rv.bins.begin(), rv.bins.begin() + info.copied);
            const std::vector<float>& frame = rv.frame;
            const std::int64_t t = nowMs();
            rv.lastFrameMs = t;
            // the waterfall export's store: one row of levels a quarter second of this radio's frames (export_logic.hpp)
            if (!repaintOnly) spectrumStores[static_cast<std::size_t>(rv.slot)].push(static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()),
                                                                   info.centreHz, info.spanHz, frame.data(), frame.size());
            if (!repaintOnly) { rv.frameTimes.push_back(t); }
            while (rv.frameTimes.size() > 2 && t - rv.frameTimes.front() > 5000) { rv.frameTimes.pop_front(); }
            const double fps = rv.frameTimes.size() >= 2 ? 1000.0 * static_cast<double>(rv.frameTimes.size() - 1) / static_cast<double>(std::max<std::int64_t>(1, rv.frameTimes.back() - rv.frameTimes.front())) : 0.0;
            // the zoomed window: the bins inside it
            const ViewWindow cur = rv.currentView();
            const std::size_t b0 = static_cast<std::size_t>(std::clamp(fracOf(cur.centreHz - cur.spanHz / 2.0, info.centreHz, info.spanHz), 0.0, 1.0) * frame.size());
            const std::size_t b1 = std::max(b0 + 1, static_cast<std::size_t>(std::clamp(fracOf(cur.centreHz + cur.spanHz / 2.0, info.centreHz, info.spanHz), 0.0, 1.0) * frame.size()));
            const float* sub = frame.data() + b0;
            const std::size_t subN = std::min(b1, frame.size()) - b0;
            const foxsdr::slinthost::TraceMode mode = traceMode == 1 ? foxsdr::slinthost::TraceMode::PeakHold : traceMode == 2 ? foxsdr::slinthost::TraceMode::Average : traceMode == 3 ? foxsdr::slinthost::TraceMode::Persistence : traceMode == 4 ? foxsdr::slinthost::TraceMode::MinHold : foxsdr::slinthost::TraceMode::Normal;
            { static const double kTau[3] = {0.3, 1.0, 3.0}; rv.traceState.decay = fps > 0 ? static_cast<float>(std::exp(-1.0 / (kTau[persistenceDecayIdx] * fps))) : 0.9f; }   // the persistence trace's fraction kept a frame
            rv.traceState.averageAlpha = static_cast<float>(fps > 0 ? 1.0 - std::exp(-1.0 / (averageLengthS * fps)) : 0.1);
            const PictureSize& px = rv.wells.size;
            // LANE B: the trace's shape and reference (S6, S22), the measurements (S14, Q2, Q3, S15, S20), then the trace, the box and the graph over it
            rv.traceState.shape = traceShape;
            rv.traceState.showReference = lookRefShown && rv.reference.set;
            if (rv.traceState.showReference) { rv.reference.columns(cur.centreHz, cur.spanHz, px.traceW, rv.traceState.reference); } else { rv.traceState.reference.clear(); }
            std::vector<std::string> boxLines;
            {
                const double steadyS = static_cast<double>(t) / 1000.0, utcS = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()) / 1000.0;
                const double binHz = info.spanHz / static_cast<double>(std::max<std::size_t>(1, frame.size())), fullLo = info.centreHz - info.spanHz / 2.0;
                const auto binOf = [&](double hz) { return static_cast<std::size_t>(std::clamp((hz - fullLo) / binHz, 0.0, static_cast<double>(frame.size()))); };
                const std::size_t pb0 = binOf(st.tunedHz - st.bandwidthHz / 2.0), pb1 = std::max(pb0 + 1, binOf(st.tunedHz + st.bandwidthHz / 2.0));
                const bool wantMeasure = lookSnr || lookPower || lookHistory;
                if (wantMeasure) {
                    rv.snr = foxsdr::slintextras::measureSnr(frame.data(), frame.size(), pb0, pb1);
                    std::size_t c0 = pb0, c1 = pb1;
                    if (rv.ab.aSet && rv.ab.bSet) { c0 = binOf(std::min(rv.ab.aHz, rv.ab.bHz)); c1 = std::max(c0 + 1, binOf(std::max(rv.ab.aHz, rv.ab.bHz))); }   // between the A and B markers when both are set
                    rv.channelPowerDb = foxsdr::slintextras::channelPowerDb(frame.data(), frame.size(), c0, c1);
                    if (rv.snr.valid && !repaintOnly) { rv.history.push(foxsdr::slintextras::HistorySample{utcS, static_cast<float>(rv.snr.peakDb), static_cast<float>(rv.snr.floorDb), static_cast<float>(rv.snr.snrDb), static_cast<float>(rv.channelPowerDb)}); }
                }
                if (lookTrack) { rv.track = rv.tracker.update(steadyS, frame.data(), frame.size(), info.centreHz, info.spanHz, st.tunedHz - st.bandwidthHz / 2.0, st.tunedHz + st.bandwidthHz / 2.0, st.tunedHz); } else { rv.tracker.reset(); rv.track = {}; }
                if (peakIdx > 0 && steadyS - rv.lastMeasureS >= 0.25) {
                    rv.lastMeasureS = steadyS;
                    static const int kCounts[4] = {0, 3, 5, 8};
                    const double subBinHz = binHz, subLo = fullLo + static_cast<double>(b0) * binHz;
                    rv.peaks = foxsdr::slintextras::findPeaks(sub, subN, subLo + static_cast<double>(subN) * subBinHz / 2.0, static_cast<double>(subN) * subBinHz, kCounts[std::clamp(peakIdx, 0, 3)], 10.0, std::max<std::size_t>(3, subN / 200));
                } else if (peakIdx == 0) { rv.peaks.clear(); }
                rv.abRead = foxsdr::slintextras::abReading(rv.ab, frame.data(), frame.size(), info.centreHz, info.spanHz);
                const auto up = [](std::string x) { for (char& c : x) { c = static_cast<char>(std::toupper(static_cast<unsigned char>(c))); } return x; };
                if (lookSnr && rv.snr.valid) { boxLines.push_back("SNR " + fmtNum(rv.snr.snrDb, 1) + " DB"); boxLines.push_back("PEAK " + fmtNum(rv.snr.peakDb, 1) + "  FLOOR " + fmtNum(rv.snr.floorDb, 1) + " DBFS"); }
                if (lookPower) { boxLines.push_back(std::string(rv.ab.aSet && rv.ab.bSet ? "CH PWR A-B " : "CH PWR ") + fmtNum(rv.channelPowerDb, 1) + " DBFS"); }
                if (lookTrack) {
                    if (rv.track.valid) { boxLines.push_back(up("TRK " + fmtNum(rv.track.hz / 1e6, 6) + " MHZ")); boxLines.push_back(up("" + fmtNum(rv.track.offsetHz, 1, true) + " HZ  DRIFT " + fmtNum(rv.track.driftHzPerS, 2, true) + " HZ/S")); }
                    else { boxLines.push_back("TRK NO SIGNAL"); }
                }
            }
            // LANE K: the frame the mask, the cursors and the RBW readout look at; the trace's own bins: averaged (Display) and reduced by the chosen detector (Spectrum tools)
            foxsdr::slintlanek::LaneKPublisher::TraceSource tsrc{sub, subN};
            if (laneS2p && !laneKOff && !laneS2Off) { laneS2p->frameSeen(rv.slot, frame.data(), frame.size(), info.centreHz, info.spanHz, st.tunedHz, st.bandwidthHz); }   // screen lane S2: the power and SNR log (nothing while it is off)
            if (laneKp && !laneKOff) {
                laneKp->frameSeen(rv.slot, rv.slot == radios.selected, frame.data(), frame.size(), info.centreHz, info.spanHz, st.sampleRateHz);
                tsrc = laneKp->traceSource(rv.slot, frame.data(), frame.size(), b0, subN, static_cast<double>(t) / 1000.0, static_cast<std::uint64_t>(info.centreHz) ^ (static_cast<std::uint64_t>(info.spanHz) << 1), px.traceW);
            }
            // the frequencies these bins cover: what is held belongs to them (and is another radio's no longer once the source changes)
            const double dataLoHz = info.centreHz - info.spanHz / 2.0 + static_cast<double>(b0) * info.spanHz / static_cast<double>(std::max<std::size_t>(1, frame.size()));
            const double dataHiHz = dataLoHz + static_cast<double>(subN) * info.spanHz / static_cast<double>(std::max<std::size_t>(1, frame.size()));
            if (rv.heldDevice != st.deviceName) { resetTrace(rv.traceState); rv.heldDevice = st.deviceName; }
            paintTrace(rv.wells.traceMemory(), px.traceW, px.traceH, tsrc.data, tsrc.n, st.dbMin, st.dbMax, rv.traceState, mode,
                       Rgba{0x7a, 0xd7, 0xff, 255}, Rgba{0xff, 0x9f, 0x43, 255}, Rgba{0xf1, 0xea, 0xd6, 255}, dataLoHz, dataHiHz);
            // the waterfall's history moves under the new view before anything is added to it
            if (showRows(rv.wfHistory, rv.wells.picture.data(), px.wfW, px.wfH, dataLoHz, dataHiHz, Rgba{0x06, 0x07, 0x0a, 255})) { rv.pacer.dropPending(); }
            rv.picView = rv.currentView();
            if (laneKp && !laneKOff) { laneKp->paintOver(rv.wells.traceMemory(), px.traceW, px.traceH, cur.centreHz - cur.spanHz / 2.0, cur.centreHz + cur.spanHz / 2.0, st.dbMin, st.dbMax); }
            if (!boxLines.empty()) { foxsdr::slintextras::paintMeasureBox(rv.wells.traceMemory(), px.traceW, px.traceH, boxLines); }
            if (lookHistory) { foxsdr::slintextras::paintHistoryGraph(rv.wells.traceMemory(), px.traceW, px.traceH, rv.history, 0, 120.0); }
            // S10: a line is made at the chosen rate (the strongest of the frames since the last line); S7: painted through the chosen colour map
            {
                double wantLps = foxsdr::slintextras::speedLinesPerSecond(speedIdx);
                if (laneKp && laneKp->waterfallRowsPerSecondCap() > 0 && (wantLps == 0.0 || wantLps > laneKp->waterfallRowsPerSecondCap())) { wantLps = laneKp->waterfallRowsPerSecondCap(); }   // lane K: reduced effects
                if (rv.pacer.linesPerSecond() != wantLps) { rv.pacer.setLinesPerSecond(wantLps); }
                const double steadyS = static_cast<double>(t) / 1000.0;
                if (!repaintOnly && rv.pacer.feed(sub, subN, steadyS)) {
                    const auto& row = rv.pacer.row();
                    scrollWaterfallRow(rv.wells.picture.data(), px.wfW, px.wfH, row.data(), row.size(), st.dbMin, st.dbMax, (laneKp && laneKp->gradientTable() != nullptr) ? laneKp->gradientTable() : (paletteIdx == 0 ? nullptr : foxsdr::slintextras::paletteTable(paletteIdx).data()));
                    keepRow(rv.wfHistory, rv.wells.picture.data(), px.wfW, px.wfH, dataLoHz, dataHiHz);
                    rv.lastRowUtcS = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()) / 1000.0;
                    rv.wfRows.push(steadyS, st.dbMin, st.dbMax);   // rows 182, 186, 187: when this row arrived and the range it was mapped through
                }
                rv.secondsPerRow = wantLps > 0.0 ? 1.0 / wantLps : (fps > 0 ? 1.0 / fps : 0.0);
            }
            {   // the 3D surface's history: one row of levels a frame, of THIS frequency window (a zoom, a pan or a retune starts it again)
                const auto q = [](double x) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(std::llround(x))); };
                const std::uint64_t windowKey = q(cur.centreHz) * 1000003ull ^ q(cur.spanHz) * 998244353ull ^ q(info.centreHz) * 31ull ^ q(info.spanHz) ^ (static_cast<std::uint64_t>(info.binCount) << 40);
                if (selectedRadio && !repaintOnly) { view3dBank.pushWaterfallFrame(t, sub, subN, windowKey); }   // the single view's: the selected radio's
                if (!repaintOnly) view3dBank.pushPaneFrame(rv.slot, t, sub, subN, windowKey);                      // this radio's own pane surface (nothing happens unless its pane is on screen)
            }
            std::memcpy(rv.wells.waterfallMemory(), rv.wells.picture.data(), sizeof(Rgba) * px.wfW * px.wfH);
            // the figures around the wells
            fig.spectrumCaption = std::string(cascade::i18n::tr("Spectrum")) + " \xC2\xB7 " + std::to_string(info.binCount) + " bin" + (cur.spanHz < info.spanHz * 0.999 ? " \xC2\xB7 zoom" : "");
            fig.spanText = spanText(cur.spanHz);
            const double history = rv.secondsPerRow > 0 ? px.wfH * rv.secondsPerRow : 0.0;
            {
                const double lps = rv.secondsPerRow > 0 ? 1.0 / rv.secondsPerRow : 0.0;
                const std::string rate = lps >= 1.5 ? fmt(cascade::i18n::tr("%.0f lines/s"), lps) : lps >= 0.99 ? std::string(cascade::i18n::tr("1 line/s")) : fmt(cascade::i18n::tr("1 line / %.0f s"), rv.secondsPerRow);
                fig.footLeft = lps > 0 ? rate + " \xC2\xB7 " + (history >= 600.0 ? fmt(cascade::i18n::tr("%.0f min of history"), history / 60.0) : fmt(cascade::i18n::tr("%.0f s of history"), history)) : std::string();
            }
            // S8: the ticks down the waterfall are ages, or clock times (UTC or local) that scroll with the picture
            {
                double offsetS = 0.0;
#ifdef _WIN32
                if (stampMode == 2) { long tz = 0; int dst = 0; long bias = 0; _get_timezone(&tz); _get_dstbias(&bias); std::time_t tt = std::time(nullptr); std::tm lt{}; localtime_s(&lt, &tt); dst = lt.tm_isdst > 0 ? 1 : 0; offsetS = static_cast<double>(-tz - (dst ? bias : 0)); }
#else
                // POSIX: localtime_r fills tm_gmtoff, the seconds EAST of UTC with the daylight-saving shift already in it (the Windows branch builds the same number from _get_timezone and _get_dstbias)
                if (stampMode == 2) { std::time_t tt = std::time(nullptr); std::tm lt{}; localtime_r(&tt, &lt); offsetS = static_cast<double>(lt.tm_gmtoff); }
#endif
                fig.ageTicks = stampMode == 0 || rv.lastRowUtcS <= 0.0 ? ageTicks(history, px.wfH) : foxsdr::slintextras::clockTicks(rv.lastRowUtcS, rv.secondsPerRow, px.wfH, 48.0, stampMode, offsetS);
                rv.shownAgeTicks = fig.ageTicks;
            }
            // the peak inside the passband
            const double lo = fracOf(st.tunedHz - st.bandwidthHz / 2.0, info.centreHz, info.spanHz), hi = fracOf(st.tunedHz + st.bandwidthHz / 2.0, info.centreHz, info.spanHz);
            const std::size_t p0 = static_cast<std::size_t>(std::clamp(lo, 0.0, 1.0) * frame.size()), p1 = std::max(p0 + 1, static_cast<std::size_t>(std::clamp(hi, 0.0, 1.0) * frame.size()));
            float peak = -300.f;
            for (std::size_t i = p0; i < p1 && i < frame.size(); ++i) { peak = std::max(peak, frame[i]); }
            fig.showPeak = peak > -299.f;
            fig.peakText = fmtNum(peak, 1) + " dBFS";
            fig.peakAge = cascade::i18n::tr("now");
            fig.peakAgeSet = true;
        } else if (rv.lastFrameMs > 0) {
            const double age = static_cast<double>(nowMs() - rv.lastFrameMs) / 1000.0;
            fig.peakAge = age < 0.25 ? std::string(cascade::i18n::tr("now")) : cascade::core::formatText(cascade::i18n::tr("%s s ago"), std::string(fmtNum(age, 1)).c_str());
            fig.peakAgeSet = true;
        }
        // the axes and overlays follow the view every tick (a zoom or pan changes them without a new frame)
        fig.freqTicks = frequencyTicks(v.centreHz, v.spanHz, plot.w);
        fig.dbTicks = dbTicks(st.dbMin, st.dbMax, plot.h);
        {   // WINDOW GAPS LANE 4: the gap break, the key's coverage note and the range rail (read every tick: the ages grow while no line arrives), and the Airband monitor's marks
            fig.wfChrome = foxsdr::slinthost::wfChrome(rv.wfRows, static_cast<double>(nowMs()) / 1000.0, std::clamp(static_cast<int>(rv.wells.size.wfH) / 36, 2, 8));
            if (airPane) {
                const foxsdr::slinttools::AirbandModel& am = airM;
                if (am.listening && !am.block.empty()) {
                    fig.airListening = true;
                    fig.airBlock = am.block;
                    fig.airHearing = am.talking ? am.hearing_line : std::string();
                    std::vector<foxsdr::slinthost::AirChannelMark> chans;
                    for (const auto& mk : am.marks) { chans.push_back({mk.hz, mk.bw_hz, mk.open}); }
                    fig.airMarks = foxsdr::slinthost::airbandMarks(chans, v.centreHz, v.spanHz, static_cast<double>(plot.w));
                } else if (am.listening) {
                    fig.airListening = true;   // listening, the block's sentence not read yet: the band is still hidden
                }
            }
        }
        fig.vfoPos = rv.frac(st.tunedHz);
        fig.vfoHalf = static_cast<float>(v.spanHz > 0 ? st.bandwidthHz / 2.0 / v.spanHz : 0.0);
        const std::uint32_t accentRgb = [&] { const slint::Color c = ui->global<Theme>().get_accent(); return (static_cast<std::uint32_t>(c.red()) << 16) | (static_cast<std::uint32_t>(c.green()) << 8) | c.blue(); }();
        haveRibbon = false;
        for (const auto& b : lists.bands) {
            const double f0 = fracOf(b.startHz, v.centreHz, v.spanHz), f1 = fracOf(b.stopHz, v.centreHz, v.spanHz);
            if (f1 < 0 || f0 > 1) { continue; }
            // THE BAND PLAN'S PALETTE (window-gaps-2, rows 258, 270): the saved Colour picks each band's colour by its service class
            fig.ribbon.push_back({static_cast<float>(std::clamp(f0, 0.0, 1.0)), static_cast<float>(std::clamp(f1, 0.0, 1.0)), b.name,
                                  foxsdr::slintbands::bandPlanColour(duties.interfaceHalf().bandPlanPalette, b.service, b.colour, accentRgb)});
            // A BAND WITH A CHANNEL PLAN HAS A NAME THAT CAN BE PRESSED (lane CH1, core/channel_ui.hpp planForBand)
            if (!cascade::core::channelui::planForBand(b.name, b.startHz, b.stopHz).empty()) {
                fig.ribbon.back().action = cascade::core::channelui::bandActionLabel(b.name);
                fig.ribbon.back().loHz = b.startHz;
                fig.ribbon.back().hiHz = b.stopHz;
            }
            if (!haveRibbon || fig.ribbon.size() == 1) { lastRibbonRgba = fig.ribbon.back().rgba; haveRibbon = true; }
        }
        // THE BOOKMARK MARKS (docs 6.52): none while "On the spectrum" is off (bookmarkMarkers, as the classic drawBookmarkMarkers has it); the
        // names stack onto up to three rows while "Stack close names" is on (bookmarkStackNames), one row otherwise - bookmarkNameRows is the rule.
        if (duties.interfaceHalf().bookmarkMarkers) {
            std::vector<BookmarkName> names;
            std::vector<double> nameHz;
            for (const auto& b : lists.bookmarks) { const double f = fracOf(b.hz, v.centreHz, v.spanHz); if (f >= 0 && f <= 1 && names.size() < 64) { names.push_back({f, b.name, b.favourite}); nameHz.push_back(b.hz); } }
            const std::vector<int> rows = bookmarkNameRows(names, static_cast<double>(rv.wells.size.traceW), kSpectrumCapCharPx, duties.interfaceHalf().bookmarkStackNames ? kBookmarkNameMaxRows : 1);
            for (std::size_t i = 0; i < names.size(); ++i) { fig.bookmarks.push_back({static_cast<float>(names[i].pos), names[i].label, names[i].favourite, rows[i]}); fig.bookmarkHz.push_back(nameHz[i]); }
        }
        int dashedSeen = 0;   // a crowd of dashed lines costs the frame (each is a stack of small rectangles, measured: 256 marks with one in five dashed took the tick interval from 33 to 40 ms): past 8 they are drawn solid
        for (const auto& m : lists.marks) {
            const double f = fracOf(m.hz, v.centreHz, v.spanHz);
            const double w = m.span && v.spanHz > 0 ? m.widthHz / v.spanHz : 0.0;
            if (f + w < 0 || f > 1) { continue; }
            const std::uint8_t a = static_cast<std::uint8_t>(std::max<std::uint32_t>(0x60, m.rgba & 0xffu));
            FigureMark fm{static_cast<float>(f), static_cast<float>(w), m.name, 0, 0, 0, 0, m.dashed};
            fm.hz = m.hz;
            if (fm.dashed && ++dashedSeen > 8) { fm.dashed = false; }
            fm.tip = m.plugin + '' + m.credit;   // (the module's name and its credit for now, joined by US; the layout below turns them into the tooltip of a name that is drawn)
            if (m.rgba != 0) { fm.a = a; fm.r = static_cast<std::uint8_t>(m.rgba >> 24); fm.g = static_cast<std::uint8_t>(m.rgba >> 16); fm.b = static_cast<std::uint8_t>(m.rgba >> 8); }
            fig.marks.push_back(fm);
            if (!m.spectrumOnly) { fig.wfMarks.push_back(fm); }
        }
        {   // LANE B (S20, S21): the automatic peak labels and the A and B markers share the marks' rows, "+N" tabs and tooltips
            const auto lbMark = [&](double hz, const std::string& label, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
                const double f = fracOf(hz, v.centreHz, v.spanHz);
                if (f < 0 || f > 1) { return; }
                FigureMark fm{static_cast<float>(f), 0.0f, label, a, r, g, b, false};
                fm.hz = hz;
                fig.marks.push_back(fm);
                fig.wfMarks.push_back(fm);
            };
            for (const auto& p : rv.peaks) { lbMark(p.hz, fmtNum(p.hz / 1e6, 4) + " " + fmt("%.0f dB", static_cast<double>(p.db)), 0xff, 0xc0, 0x4a, 0xc0); }
            if (rv.ab.aSet || rv.ab.bSet) {
                const float* fr = rv.frame.empty() ? nullptr : rv.frame.data();
                if (rv.ab.aSet) { lbMark(rv.ab.aHz, foxsdr::slintextras::abLabelA(rv.ab, foxsdr::slintextras::levelAtHz(fr, rv.frame.size(), rv.lastInfo.centreHz, rv.lastInfo.spanHz, rv.ab.aHz)), 0x5a, 0xe0, 0x9a, 0xf0); }
                if (rv.ab.bSet) { lbMark(rv.ab.bHz, foxsdr::slintextras::abLabelB(rv.ab, foxsdr::slintextras::levelAtHz(fr, rv.frame.size(), rv.lastInfo.centreHz, rv.lastInfo.spanHz, rv.ab.bHz), rv.abRead), 0x5a, 0xe0, 0x9a, 0xf0); }
            }
        }
        {   // THE NAMES OF PLUGIN MARKS (lane S1, mark_layout.hpp): stacked into rows, what fits no row counted into "+N" tabs; a name that is drawn gets its tooltip (what it is, its frequency, the plugin it came from)
            const int specRows = std::clamp((plot.h - 24) / 14, 1, 3), wfRows = plot.h >= 200 ? 3 : 2;
            const auto place = [&](std::vector<FigureMark>& marks, int rows, std::vector<PaneFigures::MarkTabFig>& tabs) {
                std::vector<foxsdr::slintmarks::MarkName> names;
                names.reserve(marks.size());
                for (const FigureMark& m : marks) { names.push_back({m.pos, foxsdr::slintmarks::characterCount(m.label)}); }
                const foxsdr::slintmarks::MarkLayout lay = foxsdr::slintmarks::declutter(names, plot.w, kSpectrumCapCharPx, rows);
                for (std::size_t i = 0; i < marks.size(); ++i) {
                    FigureMark& m = marks[i];
                    m.row = lay.row[i];
                    const std::size_t us = m.tip.find('');
                    const std::string plugin = us == std::string::npos ? m.tip : m.tip.substr(0, us);
                    const std::string credit = us == std::string::npos ? std::string() : m.tip.substr(us + 1);
                    m.tip.clear();
                    if (m.row >= 0) { m.tip = foxsdr::slintlanem::withCredit(foxsdr::slintmarks::tooltipText(m.label, fmtMHz(m.hz), plugin.empty() ? std::string() : cascade::core::formatText(cascade::i18n::tr("from %s"), plugin.c_str())), credit); }
                }
                for (const auto& t : lay.tabs) {
                    PaneFigures::MarkTabFig tab;
                    tab.pos = static_cast<float>(t.pos);
                    tab.count = static_cast<int>(t.items.size());
                    tab.row = rows;
                    for (const std::size_t i : t.items) { tab.items.emplace_back(marks[i].label, marks[i].hz); }
                    tabs.push_back(std::move(tab));
                }
            };
            place(fig.marks, specRows, fig.markTabs);
            place(fig.wfMarks, wfRows, fig.wfMarkTabs);
        }
        for (const auto& m : lists.markers) {
            const double f = fracOf(m.hz, v.centreHz, v.spanHz);
            if (f < 0 || f > 1) { continue; }
            fig.markers.push_back({static_cast<float>(f), "M" + std::to_string(m.id) + " " + fmtNum(m.hz / 1e6, 3) + " MHz"});
        }
        fig.markerCount = static_cast<int>(lists.markers.size());
        fig.keyFoot = cascade::core::formatText(rangeManual ? cascade::i18n::tr("FLOOR %s \xC2\xB7 CEILING %s \xC2\xB7 manual") : cascade::i18n::tr("FLOOR %s \xC2\xB7 CEILING %s \xC2\xB7 auto"), fmt("%.0f dB", st.dbMin).c_str(), fmt("%.0f dB", st.dbMax).c_str());
        for (int i = 0; i < 5; ++i) { fig.keyLabels.push_back(fmt("%.0f", st.dbMin + (st.dbMax - st.dbMin) * i / 4.0)); }
        fig.footTuned = fmtMHz(st.tunedHz);
        fig.footRest = " \xC2\xB7 " + waterfallFootRight(st, lists.decodersFed.empty() ? std::string() : lists.decodersFed.front());
    };
    // THE MAIN WINDOW'S PICTURE (layout One): the selected radio's pane figures as the properties of ui/main.slint, each model set only when its content changed.
    const auto publishPicture = [&](RadioView& rv) {
        const PaneFigures& fig = rv.fig;
        Signatures& psigs = rv.sigs;
        if (fig.newFrame) {
            ui->set_trace_image(rv.wells.traceImage());
            ui->set_waterfall_image(rv.wells.waterfallImage());
            rv.wells.flip();
            ui->set_spectrum_caption(ss(fig.spectrumCaption));
            ui->set_span_text(ss(fig.spanText));
            ui->set_waterfall_foot_left(ss(fig.footLeft));
            // window gaps lane 4: a figure that would meet the reception-gap break's two ages is left out, the break's own two ages own that room (the classic's rule: two figures printed over each other say less than either)
            const float gapAt = fig.wfChrome.gapPos;
            if (psigs.changed("age", sigOf(fig.ageTicks) + fmt("|g%.4f", static_cast<double>(gapAt)))) {
                std::vector<AgeTick> ticks;
                for (const auto& tk : fig.ageTicks) {
                    const float at = static_cast<float>(tk.frac == 0.0 ? 22.0 / rv.wells.size.wfH : tk.frac);
                    { const float rows = (at - gapAt) * static_cast<float>(rv.wells.size.wfH); if (gapAt >= 0.0f && rows > -26.0f && rows < 15.0f) { continue; } }   // a figure's top edge is its place: its 12 rows must not meet the break's two labels (13 rows above the rail, 14 below)
                    ticks.push_back({at, ss(tk.label)});
                }   // "now" sits under the Age caption, as the sheet draws it
                ui->set_age_ticks(std::make_shared<slint::VectorModel<AgeTick>>(std::move(ticks)));
            }
            ui->set_show_peak(fig.showPeak && !fig.airListening);   // no passband peak while the Airband monitor listens: the band is not drawn
            ui->set_peak_text(ss(fig.peakText));
        }
        if (fig.peakAgeSet) { ui->set_peak_age(ss(fig.peakAge)); }
        if (psigs.changed("freq", sigOf(fig.freqTicks))) { std::vector<AxisTick> ft; for (const auto& tk : fig.freqTicks) { ft.push_back({static_cast<float>(tk.frac), ss(tk.label)}); } ui->set_freq_ticks(std::make_shared<slint::VectorModel<AxisTick>>(std::move(ft))); }
        if (psigs.changed("db", sigOf(fig.dbTicks))) { std::vector<DbTick> dt; for (const auto& tk : fig.dbTicks) { dt.push_back({static_cast<float>(tk.frac), ss(tk.label)}); } ui->set_db_ticks(std::make_shared<slint::VectorModel<DbTick>>(std::move(dt))); }
        ui->set_vfo_pos(fig.vfoPos);
        ui->set_vfo_half(fig.vfoHalf);
        ui->set_show_vfo(!fig.airListening);
        airMarksMax = std::max(airMarksMax, fig.airMarks.size());
        if (fig.airListening) { ui->set_show_peak(false); }
        {   // window gaps lane 4: the Airband captions and marks, the gap break, the key's coverage note and the range rail
            ui->set_airband_block(ss(fig.airBlock));
            ui->set_airband_hearing(ss(fig.airHearing));
            std::string sig; for (const auto& m : fig.airMarks) { sig += fmt("%.5f|", m.from) + fmt("%.5f|", m.to) + (m.open ? "o" : "s") + ";"; }
            if (psigs.changed("airmarks", sig)) {
                std::vector<AirbandChannel> chs;
                for (const auto& m : fig.airMarks) { chs.push_back({m.from, m.to, m.open}); }
                ui->set_airband_channels(std::make_shared<slint::VectorModel<AirbandChannel>>(std::move(chs)));
            }
            const auto& wc = fig.wfChrome;
            ui->set_wf_gap_pos(wc.gapPos);
            ui->set_wf_gap_above(ss(wc.gapAbove));
            ui->set_wf_gap_below(ss(wc.gapBelow));
            ui->set_wf_rail_pos(wc.railPos);
            ui->set_wf_rail_label(ss(wc.railPos >= 0 ? cascade::i18n::tr("RANGE CHANGED") : std::string()));
            ui->set_key_coverage(ss(wc.coveredRows > 0 ? std::string(cascade::i18n::tr("APPLIES TO")) + " " + cascade::core::formatText(cascade::i18n::tr("TOP %d LINES"), wc.coveredRows) : std::string()));
        }
        {
            std::string sig; for (const auto& b : fig.ribbon) { sig += fmt("%.5f|", b.from) + fmt("%.5f|", b.to) + b.label + fmt("|%08x;", b.rgba); }
            if (psigs.changed("ribbon", sig)) {
                std::vector<BandSegment> ribbon;
                for (const auto& b : fig.ribbon) { ribbon.push_back({b.from, b.to, ss(b.label), foxsdr::slintbands::ribbonColour(b.rgba), ss(b.action)}); }
                ui->set_ribbon(std::make_shared<slint::VectorModel<BandSegment>>(std::move(ribbon)));
            }
        }
        {
            std::string sig; for (const auto& b : fig.bookmarks) { sig += fmt("%.5f|", b.pos) + b.label + (b.favourite ? "*" : "") + fmt("%d;", b.row); }
            if (psigs.changed("bookmarks", sig)) {
                std::vector<BookmarkMark> bms;
                for (const auto& b : fig.bookmarks) { bms.push_back({b.pos, ss(b.label), b.favourite, b.row}); }
                ui->set_bookmarks(std::make_shared<slint::VectorModel<BookmarkMark>>(std::move(bms)));
            }
        }
        {
            const auto toMark = [](const FigureMark& m) { return PluginMark{m.pos, m.width, ss(m.label), slint::Color::from_argb_uint8(m.a, m.r, m.g, m.b), m.dashed, m.row, ss(m.tip)}; };
            const auto toTab = [](const PaneFigures::MarkTabFig& t) { return MarkTab{t.pos, t.count, t.row}; };
            std::string sig; for (const auto& m : fig.marks) { sig += fmt("%.5f|", m.pos) + fmt("%.5f|", m.width) + m.label + (m.dashed ? "d" : "") + std::to_string(m.row) + m.tip + ";"; }
            std::string wsig; for (const auto& m : fig.wfMarks) { wsig += fmt("%.5f|", m.pos) + fmt("%.5f|", m.width) + m.label + std::to_string(m.row) + ";"; }
            std::string tsig; for (const auto& t : fig.markTabs) { tsig += fmt("%.5f|", t.pos) + std::to_string(t.count) + ";"; }
            std::string wtsig; for (const auto& t : fig.wfMarkTabs) { wtsig += fmt("%.5f|", t.pos) + std::to_string(t.count) + ";"; }
            if (psigs.changed("marks", sig)) { std::vector<PluginMark> marks; for (const auto& m : fig.marks) { marks.push_back(toMark(m)); } ui->set_marks(std::make_shared<slint::VectorModel<PluginMark>>(std::move(marks))); }
            if (psigs.changed("wfmarks", wsig)) { std::vector<PluginMark> wfMarks; for (const auto& m : fig.wfMarks) { wfMarks.push_back(toMark(m)); } ui->set_wf_marks(std::make_shared<slint::VectorModel<PluginMark>>(std::move(wfMarks))); }
            if (psigs.changed("marktabs", tsig)) { std::vector<MarkTab> tabs; for (const auto& t : fig.markTabs) { tabs.push_back(toTab(t)); } ui->set_mark_tabs(std::make_shared<slint::VectorModel<MarkTab>>(std::move(tabs))); }
            if (psigs.changed("wfmarktabs", wtsig)) { std::vector<MarkTab> tabs; for (const auto& t : fig.wfMarkTabs) { tabs.push_back(toTab(t)); } ui->set_wf_mark_tabs(std::make_shared<slint::VectorModel<MarkTab>>(std::move(tabs))); }
        }
        {
            std::string sig; for (const auto& m : fig.markers) { sig += fmt("%.5f|", m.pos) + m.label + ";"; }
            if (psigs.changed("markers", sig)) {
                std::vector<UserMarker> ums;
                for (const auto& m : fig.markers) { ums.push_back({m.pos, ss(m.label)}); }
                ui->set_markers(std::make_shared<slint::VectorModel<UserMarker>>(std::move(ums)));
            }
        }
        ui->set_marker_count(fig.markerCount);
        ui->global<ToolsEvents>().set_markers_drop_text(ss(state.tunedHz > 0.0 ? fmt("%.3f MHz", state.tunedHz / 1e6) : std::string()));
        ui->global<ToolsEvents>().set_markers_drop_ready(state.tunedHz > 0.0 && lists.markers.size() < 200);
        ui->set_key_foot(ss(fig.keyFoot));
        {
            std::string sig; for (const auto& k : fig.keyLabels) { sig += k + ";"; }
            if (psigs.changed("keylabels", sig)) {
                std::vector<slint::SharedString> keyLabels;
                for (const auto& k : fig.keyLabels) { keyLabels.push_back(ss(k)); }
                ui->set_key_labels(std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(keyLabels)));
            }
        }
        ui->set_waterfall_foot_tuned(ss(fig.footTuned));
        ui->set_waterfall_foot_rest(ss(fig.footRest));
        if (hoverX >= 0) { ui->set_cursor_text(ss(cursorText(rv.hzAtFrac(hoverX), rv.dbAtFrac(hoverX)))); }
    };

    // ---- the tick: heartbeat, read_state, lists, read_spectrum, poll_results -> properties ----
    // THE HOST'S OWN TICK TIME (state workspace.tickms / tickp95, docs/multi-radio-records/screen-s4.md): the last 300 ticks' wall time from the heartbeat to the end of the tick, the host's work with the
    // live radios (reads, pictures, the models) - not the render, which the event loop does after the tick.
    std::deque<double> tickMs;
    struct TickTimer {
        std::deque<double>& d;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        explicit TickTimer(std::deque<double>& dq) : d(dq) {}
        ~TickTimer() { d.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count()); if (d.size() > 300) { d.pop_front(); } }
    };
    const auto onTick = [&] {
        const TickTimer tickTimer(tickMs);
        (void)api->heartbeat(session);
        if (const int32_t rs = api->read_state(session, &state); rs < 0) {
            // A removed radio leaves the session's focus on a number with no radio behind it: every focused read answers NO_DEVICE until the session sets another (docs/api-0.3-additions.md 9.21) and the tick
            // would stop here for good. The facts say which radios are left, the selection moves to the lowest and the focus follows (refreshRadios); a radio that is still there is asked for again.
            if (rs == FOXAPI_NO_DEVICE) {
                refreshRadios();
                if (workspace.occupied(radios.selected)) { (void)engineReads.focus(static_cast<std::uint32_t>(radios.selected) + 1u); }
            }
            return;
        }
        foxsdr::slintkit::LiveTable::setListRadio(listRadioNow());
        const bool listMoved = state.listSeq != lastListSeq || listRadioNow() != lastListRadio;
        lastListRadio = listRadioNow();
        if (listMoved) {
            lastListSeq = state.listSeq;
            refreshLists();
            // The Radio body's "Follow the band plan's mode when retuning": the engine's switch, a fact in the lists' block ("1"/"0"; not yet published reads as on).
            char followBuf[8] = {};
            const int32_t n = api->get_setting(session, "fact.bandPlan.followMode", followBuf, sizeof(followBuf));
            followBandPlan = n < 0 || std::string(followBuf, static_cast<std::size_t>(std::max<int32_t>(0, std::min<int32_t>(n, 7)))) != "0";
            ui->set_follow_band_plan(followBandPlan);
        }
        ++tickNo;
        if (handoverAt > 0 && tickNo == handoverAt) {
            if (cascade::core::windowmode::Face face{}; cascade::core::windowmode::faceFromWord(handoverFace, face)) { modeSwitch.choose(face); } else { ui->invoke_menu_activated(1993); }
        }   // engine fixes 7 (test seam)
        if (tickNo % 4 == 1) { std::string hq, hm; world.fact("fact.radio.handoff", hq); world.fact("fact.radio.handoffMoved", hm); radioMoveHost.poll(hq, hm); }   // field fix A2
        if (addSheetCapture) { addSheetCapture(tickNo); }
        if (tickNo % 8 == 3) {   // lane B: the band zoom's list follows the baseband and the bands (the first publish may precede the first frame)
            std::string zsig;
            for (const auto& z : zoomChoices()) { zsig += z.label + "|"; }
            if (zsig != lookZoomSig) { lookZoomSig = zsig; publishLook(); }
        }
        // THE RADIOS THE ENGINE HAS (fact.radio.count and the per-radio facts): read when the lists moved and every eighth tick besides - a radio added or removed does not move the lists'
        // fingerprint (screen-s4.md), and the panes must follow within a quarter of a second.
        if (listMoved || tickNo % 8 == 1) { refreshRadios(); }
        // TEST SEAM: the strip shows the selected radio; when that is a made-up one its state replaces the engine's here (radio 1's is kept in realState)
        if (seam) { realState = state; if (radios.selected > 0) { state = seam->state(radios.selected, realState); } }
        selected().state = state;   // the selected radio's picture works from the state the strip reads (until the per-radio read of engine stage 3)
        // THE SAVED BAND ZOOM, ONCE (screenlook_logic.hpp): from the first spectrum on, when the list offers the pick. A picture the user has zoomed by hand meanwhile is left as it is.
        if (zoomRestore.pending() && selected().lastInfo.spanHz > 0) {
            RadioView& rv = selected();
            if (rv.view.spanHz > 0) {
                zoomRestore.cancel();
            } else {
                const std::vector<ZoomChoice> z = zoomChoices();
                std::vector<std::string> keys;
                for (const ZoomChoice& c : z) { keys.push_back(c.key); }
                const int i = zoomRestore.due(tickNo, keys);
                if (i >= 0) {
                    showZoomChoice(rv, z[static_cast<std::size_t>(i)], i);
                    publishLook();
                }
            }
        }
        const bool running = (state.flags & FOXAPI_RX_RUNNING) != 0;

        // the strip
        ui->set_running(running);
        ui->set_decoding((state.flags & FOXAPI_RX_DECODER_ACTIVE) != 0);
        ui->set_muted(cascade::gui::masterMuteLamp(state));
        if (tickNo % 8 == 1) {   // the generator standing in for a radio that did not open is shown as the window's own fault state: the FAIL lamp and the receiver chip (host_logic.cpp statusCards)
            standInSentence.clear();
            faultSentence.clear();
            const RadioTrouble trouble = selectedRadioTrouble(radios.selected + 1, [&](const char* key, std::string& out) { return world.fact(key, out); });   // (lane RF2: the selected radio's, not always the first's)
            if (cascade::core::plainerr::isHpsdrSentence(trouble.fault)) { faultSentence = cascade::core::plainerr::plainStoppedText(trouble.fault); }   // (lane HL1)
            const std::string& line = trouble.standIn;
            if (!line.empty()) { standInSentence = cascade::core::plainerr::plainSourceLine(line); }
        }
        if (tickNo % 8 == 5) {   // THE "SAMPLES ARE BEING DROPPED" WARNING (lane KM1, 0.99.121): the engine decides (core/drop_warning.hpp); this window shows it on the receiver chip
            std::string rc;
            const int nRadios = world.fact("fact.radio.count", rc) ? std::max(1, std::atoi(rc.c_str())) : 1;
            dropSentence = cascade::core::dropwarn::firstSentence(static_cast<unsigned>(nRadios), [&](const std::string& key, std::string& out) { return world.fact(key.c_str(), out); });
            simpleTrouble = foxsdr::simpleview::radioTroubleLine(static_cast<int>(radios.selected) + 1, [&](const std::string& key, std::string& out) { return world.fact(key.c_str(), out); });
            simpleSource = foxsdr::simpleview::sourceOf(static_cast<int>(radios.selected) + 1, [&](const std::string& key, std::string& out) { return world.fact(key.c_str(), out); });
        }
        ui->set_failed((state.flags & FOXAPI_RX_FAULTED) != 0 || !standInSentence.empty());
        {   // the MUTE lamp's key (lane FS2): its own state, and a sentence naming the saved key that does the same
            if (!muteKeyRead || muteKeyLines != duties.interfaceHalf().keyBindings) {
                muteKeyRead = true;
                muteKeyLines = duties.interfaceHalf().keyBindings;
                const int row = foxsdr::slintsystem::keyActionIndexOf("mute");
                muteKeyName = row < 0 ? std::string() : foxsdr::slintsystem::formatChord(foxsdr::slintsystem::keyTableFromConfig(muteKeyLines)[static_cast<std::size_t>(row)]);
            }
            ui->set_mute_own(cascade::gui::muteKeyOwn(state));
            std::string tipOwnFact, tipDataFact;   // (lane MU2: which holders are data decoders, so the key's hint does not call them "held")
            if (!world.fact("fact.mute.ownSound", tipOwnFact)) { tipOwnFact.clear(); }
            if (!world.fact("fact.mute.dataOnly", tipDataFact)) { tipDataFact.clear(); }
            ui->set_mute_tip(ss(cascade::gui::muteKeyTip(state, muteKeyName, cascade::gui::muteHolders(state, tipOwnFact, tipDataFact))));
        }
        ui->set_centre_tuning_on(state.ctun != 0);
        ui->set_maximised(ui->window().is_maximized());
        edgeDragFollow();   // drive fixes 7: an edge being dragged follows the system's pointer on every tick, wherever the pointer is
        {   // the screen follows the real window size (maximise, restore, a DPI change)
            const auto sz = ui->window().size();
            const float sf = std::max(0.5f, ui->window().scale_factor());
            const foxsdr::slintlook::SizeMirror::Step mirror = sizeMirror.tick(sz.width, sz.height, ui->window().scale_factor(), osScaleForMirror());
            if (mirror.write) { ui->set_win_w(mirror.winW); ui->set_win_h(mirror.winH); }
            if (mirror.repair) { ui->window().set_size(slint::PhysicalSize({mirror.repairW, mirror.repairH})); }
            (void)sf;
        }
        ui->set_tuned_text(ss(fmtMHz(state.tunedHz)));
        const auto d = digitsOf(state.tunedHz);
        {
            std::string sig; for (int v : d) { sig += static_cast<char>('0' + v); }
            if (sigs.changed("digits", sig)) { ui->set_digits(std::make_shared<slint::VectorModel<int>>(std::vector<int>(d.begin(), d.end()))); }
        }
        ui->set_leading_zeros(leadingZeros(d));
        ui->set_converter_text(ss(lists.converter ? "via " + lists.converterName : std::string()));
        ui->set_converter_warn(lists.converter);
        ui->set_tune_hint(ss(tuneHint(lists.converter)));
        {   // slint-gaps.md items 2 and 3: the digit grouping, the padlock, and the note a refused tuning gesture leaves under the counter for three seconds
            if (tickNo % 30 == 1) { winHc = (bounded.bounded() && std::getenv("FOXSDR_SLINT_WINDOWS_HC") != nullptr) ? std::getenv("FOXSDR_SLINT_WINDOWS_HC")[0] == '1' : foxsdr::slintgaps::windowsHighContrast(); }
            auto& lk = foxsdr::slintgaps::FrequencyLock::instance();
            lk.setSelected(workspace.selectedRadio());
            ui->set_freq_locked(lk.locked(workspace.selectedRadio()));
            ui->set_digit_dots(wsMemory.saved().dotStyle);
            if (channelsp) { channelsp->tick(static_cast<long>(tickNo)); }   // lane CH1: before the note below, so a refusal it hears of shows at once
            if (lk.refusals() != lockSeen) { lockSeen = lk.refusals(); noteTick = tickNo; noteText = cascade::i18n::tr("Frequency locked"); }
            if (noteTick > 0 && tickNo - noteTick < 90) { ui->set_converter_text(ss(noteText)); ui->set_converter_warn(true); }
            if (tickNo <= 3 || tickNo % 15 == 0) { foxsdr::slintguard::installWindowGuards(); }   // outside-resize.md: every top-level window of this thread, again and again (new windows join)
            if (!dropInstalled && tickNo >= 20 && tickNo % 15 == 0) {   // the OS file drop: once the window exists, our drop target takes the place of the backend's
                if (void* hw = foxsdr::slintgaps::findMainWindow()) { dropInstalled = foxsdr::slintgaps::installFileDrop(hw, [&](const std::string& p) { if (handleDrop) { handleDrop(p); } }); }
            }
            if (laneKp && !laneKOff) {
                ui->set_system_extra_base(systemBank.testerShown() ? 10 : 9);
                laneKp->tick(state, static_cast<long>(tickNo));
                if (laneKp->takeGradientChanged()) { eachRadio([&](RadioView& rv) { rv.wells.picture.assign(rv.wells.picture.size(), Rgba{0x06, 0x07, 0x0a, 255}); rv.wfHistory.clear(); }); }   // the user's gradient: old lines cannot be recoloured
            }   // screen lane K (FOXSDR_SLINT_LANEK_OFF=1, a bounded run only, leaves it out)
            if (laneLp && !laneKOff) { laneLp->tick(static_cast<long>(tickNo)); }   // screen lane L (the same switch leaves it out)
            if (setupGuide) { setupGuide->tick(); }   // the plugin setup walkthrough: finished checks and moved settings
            if (netRadioSetup) { netRadioSetup->tick(); }   // the setup screen of a network radio follows the search
            lastScannerState = {state.scannerState, state.scanCurrentHz};   // screen lane S4
            lastPlayState.filePlays = state.fileSource != 0; lastPlayState.positionS = state.filePositionSec; lastPlayState.durationS = state.fileDurationSec; lastPlayState.loopStartS = state.fileLoopStartSec; lastPlayState.loopEndS = state.fileLoopEndSec; lastPlayState.startUnixMs = state.fileStartUnixMs; lastPlayState.sampleRateHz = state.sampleRateHz; lastPlayState.recIq = static_cast<int>(state.recordIqFormat); lastPlayState.recAudio = static_cast<int>(state.recordAudioFormat);   // screen lane S3
            if (laneS3p && !laneKOff) { laneS3p->tick(static_cast<long>(tickNo)); }   // screen lane S3 (the same switch leaves it out)
            lastFilePositionSec = state.filePositionSec;   // screen lane M: the selected radio's position in the file it plays
            if (s4bp && !laneKOff) { s4bp->tick(static_cast<long>(tickNo)); }   // screen lane S4b
            if (s4p && !laneKOff) { s4p->tick(static_cast<long>(tickNo)); }   // screen lane S4 (the same switch leaves it out)
            if (laneMp && !laneKOff) { laneMp->tick(static_cast<long>(tickNo)); }   // screen lane M (the same switch leaves it out)
            if (laneS1p && !laneKOff) { laneS1p->tick(state, static_cast<long>(tickNo)); }   // screen lane S1 (the same switch leaves it out)
            if (laneS2p && !laneKOff && !laneS2Off) { laneS2p->tick(state, static_cast<long>(tickNo)); }   // screen lane S2 (the same switch leaves it out)
            if (s5p && !laneKOff) { s5p->tick(static_cast<long>(tickNo)); }   // screen lane S5
            if (laneXp) { laneXp->tick(static_cast<long>(tickNo)); }   // lane X: the speed test's progress
            if (tourp) { tourp->tick(static_cast<long>(tickNo)); }   // the first-launch tour
            findReveal.tick();                                          // a chosen search row: scroll its control into view and mark it
            {   // RADIO SETUP by itself (setup_auto.hpp)
                if (ui->get_radio_setup().shown) { setupAutoDone = true; }
                if (ui->global<Tour>().get_open()) { setupTourSeen = true; }
                if (boot.frames < 0 && signalBank.setupDontShow() != setupMemory.dontShow) {
                    setupMemory.dontShow = signalBank.setupDontShow();
                    (void)foxsdr::slintsetup::write(setupDir, setupMemory);
                }
                if (!setupAutoDone && tickNo > 12) {   // after the first-run wizard has had its moment (it opens at tick 6)
                    foxsdr::slintsetup::Moment moment;
                    moment.memory = setupMemory;
                    moment.otherSheetUp = ui->get_modal_busy();
                    moment.tourSeen = setupTourSeen;
                    // the tour's card may still arrive for as long as it waits for the website's answer
                    moment.tourMayStillCome = setupTourPending && std::chrono::steady_clock::now() - setupWindowUp < std::chrono::milliseconds(foxsdr::slinttour::kOfferAnswerMs + 1000);
                    if (setupMemory.launches >= 1 && setupMemory.launches <= foxsdr::slintsetup::kAutoLaunches) {
                        moment.foundNoRadio = signalBank.setupFoundNoRadio();
                        moment.programLaunches = signalBank.programLaunches();
                    }
                    if (moment.foundNoRadio && signalBank.setupNoRadioOnUsb() && !setupDir.empty() && cascade::core::setup::setupWasShown(std::filesystem::path(setupDir))) {
                        moment.noRadioOnUsb = moment.setupShown = setupAutoDone = true;   // the Classic window's rule: after the setup, "no radio at all" is not news
                        cascade::core::diagLogf("radio setup: not opened on its own - no radio on the USB ports, and the first-time setup has been finished or closed here");
                    }
                    if (foxsdr::slintsetup::openByItself(moment)) {
                        setupAutoDone = true;
                        ui->global<SignalEvents>().invoke_source_setup();   // the route the RADIO SETUP key takes
                    }
                }
            }
            {   // lane X, WG2-1492: the tester usage recorder looks at the engine twice a second while a code is set
                const cascade::core::AppConfig& half = duties.interfaceHalf();
                testerDuty.setToken(!half.testerAppToken.empty() ? half.testerAppToken : half.testerToken, std::time(nullptr), monoSeconds());
                if (testerDuty.armed() && tickNo % 15 == 0) { testerDuty.note(foxsdr::slinttester::collectFacts(api, session, state.flags, testerWebSeen, testerCatSeen), monoSeconds()); }
            }
            if (gaps1) { gaps1->tick(static_cast<long>(tickNo)); }   // window gaps lane 1
            if (!laneCOff) { laneC.tick(state, static_cast<long>(tickNo)); }   // screen lane C: scanner block, memories, clock, sheets (FOXSDR_SLINT_LANEC_OFF=1, a bounded run only, leaves it out: the frame-cost comparison)
            if (!lists.converter && !(noteTick > 0 && tickNo - noteTick < 90)) {   // T9: the airband channel's name where the counter says "via ..." (a note or a converter keeps the place)
                const std::string ch = cascade::core::airbandChannelName(state.tunedHz);
                if (!ch.empty()) { ui->set_converter_text(ss(cascade::core::formatText(cascade::i18n::tr("Channel %s"), ch.c_str()))); }
            }
            // FI4: the first run's own sound, and its one line where the counter says "via ..." (until the person tunes away from it)
            if (!firstSoundDecided && tickNo >= 2) {
                firstSoundDecided = true;
                std::string keep;
                world.fact("fact.source.keep", keep);
                cascade::core::firstsound::Startup start;
                start.newProfile = restored.newProfile;
                start.settingsLoaded = restored.loaded;
                start.bounded = bounded.bounded();
                start.setupPlays = setupPlays;
                start.setupRan = setupOffered;
                start.savedRadioKept = !keep.empty();
                start.radioOpen = (state.flags & (FOXAPI_RX_DEVICE_OPEN | FOXAPI_RX_DEVICE_OPENING)) != 0u;
                firstSoundTable = std::make_unique<foxsdr::slintkit::LiveTable>(api, session);
                cascade::core::firstsound::FirstSoundHost::Io io;
                io.readList = [t = firstSoundTable.get()](std::uint32_t list, std::uint32_t index, FoxListItem* out) { return t->readList(list, index, out); };
                io.fact = [t = firstSoundTable.get()](const std::string& key, std::string& out) { return t->fact(key, out); };
                io.submit = [&](const FoxCommand& c) { submit(c); };
                io.spectrum = [&](std::uint64_t since, FoxSpectrumInfo& info, float* bins, std::uint32_t cap) { return api->read_spectrum(session, since, &info, bins, cap); };
                firstSound = cascade::core::firstsound::startFirstSound(start, configPath, std::move(io));
            }
            if (firstSound) {
                firstSound->tick(state, static_cast<double>(nowMs()) / 1000.0);
                if (!firstSound->line().empty()) {
                    ui->set_converter_text(ss(firstSound->line()));
                    ui->set_converter_warn(true);
                }
            }
            if (bounded.bounded()) {
                if (const char* preview = std::getenv("FOXSDR_FAKE_FIRST_SOUND_LINE"); preview != nullptr && *preview != '\0') {
                    ui->set_converter_text(ss(std::string(cascade::i18n::tr(std::strcmp(preview, "none") == 0 ? cascade::core::firstsound::kNoStationEnglish : cascade::core::firstsound::kPlayingEnglish))));
                    ui->set_converter_warn(true);
                }
            }
            if (helpAtTick > 0 && tickNo == helpAtTick) { ui->invoke_menu_activated(605); }
            for (const auto& ms : menuSeam) { if (tickNo == ms.first) { ui->invoke_menu_activated(ms.second); } }
            for (DropStep& ds : dropSeam) {
                if (ds.done || tickNo < ds.tick || !handleDrop) { continue; }
                ds.done = true;
                if (ds.path.rfind("event:", 0) == 0 || ds.path.rfind("textevent:", 0) == 0) {   // the toolkit's drop route, end to end: a DropEvent carrying a file path (event:) or only text (textevent:) goes to the window's own callbacks
                    slint::language::DropEvent ev;
                    if (ds.path[0] == 'e') { const std::string p = ds.path.substr(6); ev.data.set_file_paths(std::vector<std::filesystem::path>{std::filesystem::path(std::u8string(p.begin(), p.end()))}); }
                    else { ev.data.set_plain_text(ss(ds.path.substr(10))); }
                    if (ui->invoke_file_drop_can(ev) == slint::language::DragAction::Copy) { ui->invoke_file_dropped(ev); }
                    continue;
                }
                handleDrop(ds.path);
            }
        }
        ui->set_mode_index(modeIndex(state.demodMode));
        ui->set_mode_hint(ss(modeHint(state)));
        const bool agc = (state.flags & FOXAPI_RX_DEVICE_AGC) != 0;
        ui->set_gain_auto(agc);
        ui->set_gain_enabled(lists.haveGain && !agc);
        ui->set_gain_auto_enabled((state.flags & FOXAPI_RX_AGC_SUPPORTED) != 0);
        ui->set_gain_auto_tooltip(ss(!(state.flags & FOXAPI_RX_DEVICE_OPEN) ? "No radio is open" : !(state.flags & FOXAPI_RX_AGC_SUPPORTED) ? "This radio has no automatic gain" : "Automatic gain - the radio sets its own gain"));
        std::string gainTxt = gainText(lists.haveGain, agc, 0, lists.gainUnit);
        if (lists.haveGain) {
            FoxListItem it{}; it.structSize = sizeof(it);
            if (readListFor(api, session, listRadioNow(), FOXAPI_LIST_GAINS, 0, &it) > 0) {
                const double range = std::max(1e-9, lists.gainMax - lists.gainMin);
                ui->set_gain_norm(static_cast<float>(std::clamp((it.value[3] - lists.gainMin) / range, 0.0, 1.0)));
                ui->set_gain_wheel_step(cascade::core::gainWheelStep(lists.gainMin, lists.gainMax, lists.gainStep));
                gainTxt = gainText(true, agc, it.value[3], lists.gainUnit);
            }
            ui->set_gain_hint(ss(gainHintText(agc, lists.gainStage, state.deviceName)));   // user bug A: under automatic gain the slider is off, and the hint says why
            ui->set_gain_tooltip(ss(agc ? gainHintText(true, lists.gainStage, state.deviceName) : cascade::core::formatText(cascade::i18n::tr("Gain - the radio's first stage; drag the slider, or scroll over it (%s)"), std::string(lists.gainStage).c_str())));
        } else {
            ui->set_gain_norm(0.f); ui->set_gain_hint(ss(std::string(cascade::i18n::tr("no gain stage"))));
            std::string keep, srcError;   // WHY IT IS DEAD: no radio is open; when a saved radio did not open, the source error is the whole sentence (the Source section's own words)
            world.fact("fact.source.keep", keep);
            world.fact("fact.status.sourceError", srcError);
            srcError = cascade::core::plainerr::plainSourceLine(srcError);
            ui->set_gain_tooltip(ss((state.flags & FOXAPI_RX_DEVICE_OPEN) ? std::string(cascade::i18n::tr("This radio has no gain stage"))
                                    : (!keep.empty() && !srcError.empty()) ? cascade::core::formatText(cascade::i18n::tr("No radio is open: %s"), srcError.c_str())
                                    : std::string(cascade::i18n::tr("No radio is open - choose one in the Source section"))));
        }
        ui->set_gain_text(ss(gainTxt));
        const bool sqAuto = squelchAuto(state.squelchDb);
        ui->set_squelch_auto(sqAuto);
        {
            const auto& air = toolsBank.models().airband;
            ui->set_airband_on(air.listening && air.here);
            if (air.listening && air.here) {   // THE MONITOR'S SQUELCH (over -110..0): the dial reads and sets that one, the receiver's is left where it was
                ui->set_squelch_norm(air.squelch_norm);
                ui->set_squelch_text(ss(wholeDbText(air.squelch_db)));
                ui->set_squelch_hint(ss(""));
            } else {
                ui->set_squelch_norm(static_cast<float>(squelchNorm(state.squelchDb)));
                ui->set_squelch_text(ss(sqAuto ? std::string("open") : wholeDbText(state.squelchDb)));
                ui->set_squelch_hint(ss(std::string(sqAuto ? cascade::i18n::tr("Automatic: follows the noise floor") : cascade::i18n::tr("Manual threshold"))));
            }
        }
        ui->set_squelch_auto_tooltip(ss(sqAuto ? cascade::i18n::tr("Automatic squelch - sits 8 dB above the measured noise floor") : cascade::i18n::tr("Automatic squelch - follows the noise floor so weak carriers open it and noise does not")));
        ui->set_volume_norm(static_cast<float>(state.volume));
        ui->set_volume_text(ss(fmtNum(state.volume, 2)));
        const bool haveAudio = running && (state.flags & FOXAPI_RX_SINK_OPEN);
        ui->set_level_norm(static_cast<float>(haveAudio ? levelNorm(state.audioLevelDb) : 0.0));
        ui->set_level_text(ss(levelText(state.audioLevelDb, haveAudio)));
        const bool biasPresent = (state.flags & FOXAPI_RX_BIAS_TEE_PRESENT) != 0, biasOn = (state.flags & FOXAPI_RX_BIAS_TEE_ON) != 0;
        ui->set_bias_tee_present(biasPresent); ui->set_bias_tee_on(biasOn);
        ui->set_bias_hint(ss(biasHint(biasPresent, biasOn)));
        {   // THE QUESTION PROMISES ONLY WHAT WILL HAPPEN, in the classic window's two sentences (app_window_bias_key.cpp): an "on" is not put back for every radio
            std::string mayRemember;
            world.fact("fact.biasTee.mayRemember", mayRemember);
            const char* after = mayRemember == "1" ? cascade::i18n::tr("FoxSDR will switch it on again whenever this radio is opened, until you turn it off.")
                                                   : cascade::i18n::tr("FoxSDR cannot remember this for this radio: it will not switch it on again when the radio is next opened.");
            ui->set_bias_question_text(ss(std::string(state.deviceName) + ": " + after));
        }
        ui->set_muted_by(ss(cascade::gui::pluginMuteDown(state) ? state.audioMutedBy : ""));   // the mute is really down (gui/tuning_reads.hpp)
        {   // WHICH OF THE HOLDERS HAVE SOUND OF THEIR OWN, and which are data decoders (lane MU2): two facts, read with the state
            std::string ownFact, dataFact;
            if (!world.fact("fact.mute.ownSound", ownFact)) { ownFact.clear(); }
            if (!world.fact("fact.mute.dataOnly", dataFact)) { dataFact.clear(); }
            const cascade::gui::MuteHolders holders = cascade::gui::muteHolders(state, ownFact, dataFact);
            ui->set_muted_own(ss(holders.ownSound));
            ui->set_muted_data_only(ss(holders.dataOnly));
        }
        ui->set_playing_note(ss(cascade::gui::programmeNote(state)));                          // ...or a plugin's own sound is playing in its place
        ui->set_hold_attention(std::chrono::steady_clock::now() < holdAttentionUntil && cascade::gui::pluginMuteDown(state));   // the Mute key was just pressed over a plugin's hold (lane MU1)
        {   // A RUNNING I/Q DECODER DENIED PART OF THE STREAM (lane MU1): the engine's verdict of the last ten seconds, said beside the hold note
            std::string starved;
            if (!world.fact("fact.plugin.starved", starved)) { starved.clear(); }
            ui->set_starved_note(ss(cascade::gui::starvedNote(cascade::gui::parseStarvedFact(starved))));
        }
        {   // WHAT THE RADIO WAS LAST RETUNED FOR BY ITSELF, while there is a way back from it (lane E18)
            std::string retunedFor;
            if (!world.fact("fact.retune.what", retunedFor)) { retunedFor.clear(); }
            ui->set_retuned_for(ss(retunedFor));
        }
        {   // PLUGIN UPDATES WAITING, counted at start from the catalogue copy on disk (lane G): a note in the status bar until the store page has been opened
            const auto& un = extendBank.updatesNote();
            ui->set_updates_note(ss(un.text));
            ui->set_updates_note_tip(ss(un.tip));
        }
        // THE SAVED COUNTER SCALE, READINGS SCALE AND TUNER SWITCHES (window-gaps-2, rows 35, 36, 40, 156, 158, 1394, 1396): the interface half's values drive the figures; a change is applied once.
        {
            const cascade::core::AppConfig& lh = duties.interfaceHalf();
            const float wantReadings = std::clamp(lh.readingsScale, 1.0f, 3.0f);
            askedCounter = lh.counterScale >= 2 ? 2 : 1;
            const float wantCounter = foxsdr::slintlook::fitCounterScale(static_cast<float>(askedCounter), wantReadings, static_cast<float>(ui->get_win_w()));   // what the strip can hold (Bench Classic XL at 1600 px)
            if (ui->global<Theme>().get_counter_scale() != wantCounter) { ui->global<Theme>().set_counter_scale(wantCounter); }
            if (ui->global<Theme>().get_reading_scale() != wantReadings) { ui->global<Theme>().set_reading_scale(wantReadings); }
            if (lh.counterSwitches != lastSwitches) { lastSwitches = lh.counterSwitches; showNudges = lh.counterSwitches; }
        }
        ui->set_show_nudges(showNudges);
        // THE BAND PLAN'S SIZE (window-gaps-2, rows 269, 274): the saved tier sets the ribbon's height on every pane (small 8 px, medium 13, large 20)
        {
            const std::string& sz = duties.interfaceHalf().bandPlanSize;
            const int tier = sz == "large" ? 3 : sz == "medium" ? 2 : 1;
            if (ui->get_ribbon_size() != tier) { ui->set_ribbon_size(tier); }
        }

        // the rail and the panel
        ui->set_bank_index(bankIndex);
        {
            std::vector<SectionRow> rows = sectionsFor(bankIndex);
            if (bankIndex == 0 && rows.size() > 5) { rows[5].open = transmitBank.pageOpen(); }   // the Transmit row is lit while its page is open
            std::string sig = std::to_string(bankIndex) + ":";
            for (const auto& r : rows) { sig += std::string(r.name) + "|" + std::string(r.chip) + "|" + std::to_string(static_cast<int>(r.tone)) + "|" + (r.open ? "1" : "0") + ";"; }
            if (sigs.changed("sections", sig)) { ui->set_sections(std::make_shared<slint::VectorModel<SectionRow>>(std::move(rows))); }
        }
        // the bank header's chip: SIGNAL says whether the receiver runs; DECODE says whether a decoder runs (the same count the Decoders row carries; window gaps 3: it read "--"
        // beside a store row whose own chip read fine); the other banks have no summary of their own and keep the dash
        const bool decodersUp = bankIndex == 1 && state.decodersRunning > 0;
        ui->set_bank_chip(ss(bankIndex == 0 ? std::string(running ? cascade::i18n::tr("RECEIVING") : cascade::i18n::tr("STOPPED")) : bankIndex == 1 ? (decodersUp ? cascade::core::formatText(cascade::i18n::tr("%d RUNNING"), static_cast<int>(state.decodersRunning)) : std::string(cascade::i18n::tr("IDLE"))) : std::string()));   // TOOLS, EXTEND and SYSTEM have no state to show: no chip (must-fix lane A, WG3-chips)
        ui->set_bank_chip_tone(((bankIndex == 0 && running) || decodersUp) ? ChipTone::Good : ChipTone::Neutral);
        const double lo = 3000.0, hi = std::max(lo + 1.0, 0.9 * state.channelRateHz);
        ui->set_passband_norm(static_cast<float>(std::clamp((state.bandwidthHz - lo) / (hi - lo), 0.0, 1.0)));
        ui->set_passband_text(ss(fmtKHz(state.bandwidthHz)));
        ui->set_tune_step_text(ss(tuneStepLabel(tuneStepHz)));
        std::string band;
        for (const auto& b : lists.bands) { if (state.tunedHz >= b.startHz && state.tunedHz <= b.stopHz) { band = b.name; break; } }
        ui->set_source_line(ss(sourceLine(state, band)));
        ui->set_rate_line(ss(rateLine(state)));
        ui->set_converter_line(ss(lists.converter ? "via " + lists.converterName + " \xC2\xB7 LO " + fmtMHz(lists.converterLoHz) : std::string()));

        // THE DECK (stage S4): every open radio's state - the selected one's is the strip's, the others are read per radio - then the strip, the lamps, the mix and the card into the window
        foxsdr::slintworkspace::DeckInputs deck;
        deck.mask = workspace.mask();
        deck.selectedSlot = radios.selected;
        {
            const int dW = static_cast<int>(ui->get_win_w()), dH = static_cast<int>(ui->get_win_h());
            deck.shownLayout = workspace.shownLayout(dW, dH);
            deck.page = workspace.page();
            for (int s = 0; s < kMaxRadios; ++s) {
                if (!workspace.occupied(s)) { deckStates[static_cast<std::size_t>(s)] = FoxReceiverState{}; deckHave[static_cast<std::size_t>(s)] = false; continue; }
                FoxReceiverState st{}; st.structSize = sizeof(st);
                bool have = true;
                if (s == radios.selected) { st = state; }
                else if (seam && s == 0) { st = realState; }
                else if (seam && seam->fake(s)) { st = seam->state(s, realState); }
                else if (FOXAPI_HAS(api, read_radio_state)) { have = api->read_radio_state(session, static_cast<std::uint32_t>(s) + 1u, &st) >= 0; }
                else { have = false; }
                if (have) { deckStates[static_cast<std::size_t>(s)] = st; }
                deckHave[static_cast<std::size_t>(s)] = have || deckHave[static_cast<std::size_t>(s)];
            }
            deck.facts = radioFacts;
            deck.states = deckStates;
            deck.haveState = deckHave;
            deck.soloRadio = soloRadio;
            std::vector<std::string> held;
            for (int s = 0; s < kMaxRadios; ++s) { if (workspace.occupied(s) && !radioFacts[static_cast<std::size_t>(s)].device.empty()) { held.push_back(radioFacts[static_cast<std::size_t>(s)].device); } }
            followDeviceRows(deviceRows, addOpen && tickNo % 8 == 0, deviceListRead, deviceFactRead);   // the search answers on a later pass, and a radio may come or go while the card is open
            deck.choices = addAllChoices(deviceRows, held);
            deck.freeSlots = kMaxRadios - workspace.radioCount();
            deck.addNote = addNote;
            deck.addOpen = addOpen;
            deck.removeConfirm = removeConfirm;
            if (removeConfirm != 0 && !workspace.occupied(removeConfirm - 1)) { removeConfirm = 0; deck.removeConfirm = 0; }
            deck.linkOn = linkGroup.on();
            deckPublisher.publish(deck);
            // LINK TUNING (link_logic.hpp): every open radio's tuned frequency is read (above, once a tick); a move of one linked radio is asked of the others as SET_FREQUENCY aimed at each follower, so the gaps are
            // kept. A radio at a limit stays where its device leaves it (the pane says so), the others move.
            {
                std::array<LinkReading, kMaxRadios> rd{};
                for (int s = 0; s < kMaxRadios; ++s) { rd[static_cast<std::size_t>(s)].valid = workspace.occupied(s) && deckHave[static_cast<std::size_t>(s)]; rd[static_cast<std::size_t>(s)].tunedHz = deckStates[static_cast<std::size_t>(s)].tunedHz; }
                for (const LinkMove& m : linkGroup.step(rd, workspace.mask(), [&](int slot) { return testRanges[static_cast<std::size_t>(std::clamp(slot, 0, kMaxRadios - 1))]; })) {
                    FoxCommand c = op(FOXAPI_OP_SET_FREQUENCY);
                    c.num[0] = m.hz;
                    submit(c, static_cast<std::uint32_t>(m.slot) + 1u);
                }
            }
            // THE SAVED LAYOUT: a saved selection comes back when its radio is open (inside the first ten seconds); then what the user changed is kept, a moment after the last change
            {
                int rr = 0, rp = 0;
                if (wsMemory.restoreDue(static_cast<long>(tickNo), workspace.mask(), rr, rp)) { (void)workspace.select(rr, engineReads); workspace.setPage(rp); }
                std::array<float, 8> sp{};
                const auto splits = ui->global<WorkspaceModel>().get_splits();
                for (std::size_t i = 0; i < sp.size(); ++i) { sp[i] = splits && i < splits->row_count() ? splits->row_data(i).value_or(kPaneSplitDefault) : kPaneSplitDefault; }
                if (wsMemory.observe(workspace.layout(), sp, linkGroup.on(), linkGroup.excluded())) { wsSaveSince = static_cast<long>(tickNo); }
                if (wsMemory.dirty() && static_cast<long>(tickNo) - wsSaveSince >= 15) {
                    cascade::core::AppConfig half = duties.interfaceHalf();
                    const std::string text = wsMemory.text(half.view3d);
                    if (text != half.view3d) { half.view3d = text; (void)duties.saveInterfaceHalf(half); }
                    wsMemory.markWritten();
                }
            }
        }
        // the status bar
        HostExtras x;
        x.gainText = gainTxt == "N/A" ? std::string() : gainTxt;
        x.antenna = lists.antennaCount > 1 ? lists.antenna : std::string();
        x.webPort = lists.webPort; x.webRefused = lists.webRefused;
        if (!world.fact("fact.mute.ownSound", x.muteOwnSoundFact)) { x.muteOwnSoundFact.clear(); }   // who holds the sound, by kind (lane MU2)
        if (!world.fact("fact.mute.dataOnly", x.muteDataOnlyFact)) { x.muteDataOnlyFact.clear(); }
        outputRate.add(state.decoderLinesTotal, nowMs());
        x.outputMeasured = outputRate.measured(); x.outputRate = outputRate.perSecond(); x.outputMeanS = outputRate.meanSeconds();
        x.recorderValue = lists.recorderValue; x.recorderDetail = lists.recorderDetail;
        x.standInSentence = standInSentence;
        x.dropSentence = dropSentence;   // the receiver chip says so while an episode lasts
        x.faultSentence = faultSentence;
        std::vector<StatusCard> cards;
        std::string cardSig;
        // STAGE S4: with several radios the bar starts with one chip per open radio (a click selects it); today's chips follow
        chipRadios.clear();
        // A RUNNING PATCH IS VISIBLE WHEREVER THE PERSON IS (lane E38): the engine keeps a running patch when another page is shown, so the bar's first chip says it is running, on which radios,
        // and a click opens the patch page; the bar's Stop key stops it.
        const bool patchAway = patchBank.patchRunning() && ui->get_view_index() != 1;
        ui->set_patch_stop_shown(patchAway);
        if (patchAway) {
            std::string who;
            for (const std::string& l : patchBank.runningRadioLabels()) { who += (who.empty() ? "" : ", ") + l; }
            chipRadios.push_back(-1);
            cardSig += "patch|" + who + ";";
            cards.push_back({ss(cascade::i18n::tr("PATCH RUNNING")), ss(who), ss(cascade::i18n::tr("Click to open the patch page.")), ChipTone::Good, LampState::Green, true,
                             std::make_shared<slint::VectorModel<slint::SharedString>>(std::vector<slint::SharedString>{})});
        }
        if (workspace.radioCount() > 1) {
            // With more than four radios, or in a window narrower than 1500 px, the chip is the radio's tag and its lamp only (the status bar has no room for the state words beside today's chips and its two
            // keys); the state word and the figures are its detail lines, which a click on a chip opens
            const bool terse = workspace.radioCount() > 4 || static_cast<int>(ui->get_win_w()) < 1500;
            // STAGE S5 (found in the 1280 x 720 shot with eight radios: the status bar's last key was cut off): with more than four radios in a window under 1500 px even the tag-and-lamp chips are too many for the
            // bar, so they become ONE chip, "Radios 1-8", with the worst state's lamp and one line per radio (state, frequency, mode) that a click opens; the MASTER lamps in the bar over the view say the same
            // and select (the chip no longer does).
            // STAGE S6 (the sweep, 34 languages x 1280 and 800: with three or four radios the chips pushed the status bar's own words and its last keys past the window's edge, which one radio never did): the one chip from three
            // radios up under 1500 px, and from two radios up under 1000 px
            const bool collapse = (workspace.radioCount() > 2 && static_cast<int>(ui->get_win_w()) < 1500) || (workspace.radioCount() > 1 && static_cast<int>(ui->get_win_w()) < 1000);
            if (collapse) {
                const std::vector<RadioChipData> chips = deckPublisher.chips(deck);
                std::vector<slint::SharedString> chipLines;
                bool anyRun = false, anyFail = false;
                std::string sig = "radios";
                for (const RadioChipData& rc : chips) {
                    anyRun = anyRun || (rc.lampLit && !rc.lampRed);
                    anyFail = anyFail || rc.lampRed;
                    chipLines.push_back(ss(rc.key + "  " + rc.value + "  " + rc.detail));
                    sig += "|" + rc.key + rc.value + rc.detail;
                }
                const std::string key = pageLabel(chips.empty() ? 1 : chips.front().radio, chips.empty() ? 1 : chips.back().radio);
                chipRadios.push_back(0);
                cardSig += key + sig + (anyRun ? "G" : "-") + (anyFail ? "R" : "-") + ";";
                cards.push_back({ss(key), ss(""), ss(""), anyFail ? ChipTone::Err : ChipTone::Neutral, anyFail ? LampState::Red : anyRun ? LampState::Green : LampState::Off, true,
                                 std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(chipLines))});
            }
            for (const RadioChipData& rc : collapse ? std::vector<RadioChipData>() : deckPublisher.chips(deck)) {
                chipRadios.push_back(rc.radio);
                const std::string chipValue = terse ? std::string() : rc.value;
                cardSig += rc.key + "|" + chipValue + "|" + (terse ? rc.value + "," + rc.detail : rc.detail) + "|" + std::to_string(rc.tone) + (rc.lampLit ? "L" : "-") + (rc.lampRed ? "R" : "-") + ";";
                std::vector<slint::SharedString> chipLines;
                if (terse) { chipLines.push_back(ss(rc.value)); chipLines.push_back(ss(rc.detail)); }
                cards.push_back({ss(rc.key), ss(chipValue), ss(terse ? std::string() : rc.detail),
                                 rc.tone == 1 ? ChipTone::Good : rc.tone == 2 ? ChipTone::Warn : rc.tone == 3 ? ChipTone::Err : ChipTone::Neutral,
                                 rc.lampLit ? (rc.lampRed ? LampState::Red : LampState::Green) : LampState::Off, true,
                                 std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(chipLines))});
            }
        }
        for (const auto& c : statusCards(state, x)) {
            cardSig += c.key + "|" + c.value + "|" + c.detail + "|" + std::to_string(static_cast<int>(c.tone)) + "|" + (c.lampLit ? "L" : "-") + (c.lampRed ? "R" : "-");
            for (const auto& l : c.lines) { cardSig += "/" + l; }
            cardSig += ";";
            std::vector<slint::SharedString> lines;
            for (const auto& l : c.lines) { lines.push_back(ss(l)); }
            cards.push_back({ss(c.key), ss(c.value), ss(c.detail),
                             c.tone == foxsdr::slinthost::CardTone::Good ? ChipTone::Good : c.tone == foxsdr::slinthost::CardTone::Warn ? ChipTone::Warn : c.tone == foxsdr::slinthost::CardTone::Err ? ChipTone::Err : ChipTone::Neutral,
                             c.lampLit ? (c.lampRed ? LampState::Red : LampState::Green) : LampState::Off, c.lampShown,
                             std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(lines))});
        }
        if (sigs.changed("status", cardSig)) { ui->set_status(std::make_shared<slint::VectorModel<StatusCard>>(std::move(cards))); }

        // THE PICTURES: the per-pane work for each pane on screen (layout One: the selected radio's, the only one), then its figures into the window
        // THE WORKSPACE: layout One is today's path, untouched (the selected radio painted at the picture size of today and published into the window's own properties). A multi-pane layout reads and
        // paints each radio on screen at the size of its pane and publishes it into its row of the workspace model; the selected radio is read in either case (the strip, the banks and the 3D history
        // follow it), and a radio that is not on screen is not read. In the seam, radios 2 to N answer from made-up state.
        const int winW = static_cast<int>(ui->get_win_w()), winH = static_cast<int>(ui->get_win_h());
        const int shownLayout = workspace.shownLayout(winW, winH);
        if (shownLayout != lastShownLayout || radios.selected != lastSelectedSlot) {   // the window's own properties may hold another radio's figures: send them all again
            selected().sigs.last.clear();
            lastShownLayout = shownLayout;
            lastSelectedSlot = radios.selected;
        }
        workspacePublisher.publishLayout(workspace, winW, winH, ui->get_band_plan_on() ? ui->get_ribbon_size() : 0);
        paneGainOfSelected = gainTxt == "N/A" ? std::string() : gainTxt;
        if (shownLayout == kLayoutOne) {
            workspace.restorePictures(radios.selected);
            layoutOnePlot.w = std::max(60, static_cast<int>(ui->get_one_plot_w()));
            layoutOnePlot.h = std::max(30, static_cast<int>(ui->get_one_plot_h()));
            view3dBank.paneScreen({});   // layout One has no panes: every pane's 3D surface is freed (the choices are kept)
            paneTick(selected(), layoutOnePlot, true);
            ++paneTicks[static_cast<std::size_t>(radios.selected)];
            publishPicture(selected());
        } else {
            const auto& wm = ui->global<WorkspaceModel>();
            const int cellW = static_cast<int>(wm.get_cell_w()), cellH = static_cast<int>(wm.get_cell_h());
            const auto splits = wm.get_splits();
            std::array<bool, kMaxRadios> onScreen{};
            for (const PaneCell& c : workspace.cells(winW, winH)) { if (c.occupied) { onScreen[static_cast<std::size_t>(c.slot)] = true; } }
            view3dBank.paneScreen(onScreen);   // the panes' 3D surfaces: made for a pane that appeared, freed for a pane that left
            for (const int slot : workspace.slotsToTick(winW, winH)) {
                RadioView& rv = radios.at(slot);
                if (slot == radios.selected) { rv.state = state; }
                else if (seam && slot == 0) { rv.state = realState; }
                else if (seam && seam->fake(slot)) { rv.state = seam->state(slot, realState); }
                else if (FOXAPI_HAS(api, read_radio_state)) {
                    FoxReceiverState st{}; st.structSize = sizeof(st);
                    if (api->read_radio_state(session, static_cast<std::uint32_t>(slot) + 1u, &st) >= 0) { rv.state = st; }
                }
                const float split = splits && static_cast<std::size_t>(slot) < splits->row_count() ? splits->row_data(static_cast<std::size_t>(slot)).value_or(kPaneSplitDefault) : kPaneSplitDefault;
                if (cellW > 0 && cellH > 0) { workspace.fitPictures(slot, cellW, cellH, split); }
                paneTick(rv, rv.plot, slot == radios.selected);
                ++paneTicks[static_cast<std::size_t>(slot)];
                if (!onScreen[static_cast<std::size_t>(slot)]) { continue; }
                foxsdr::slintworkspace::PaneContext ctx;
                ctx.texts = paneTexts(slot + 1, rv.state, slot == radios.selected ? paneGainOfSelected : std::string());
                ctx.decoder = (seam && seam->fake(slot)) ? std::string() : radioDecoder[static_cast<std::size_t>(slot)];
                ctx.notice = paneNotice(radioFacts[static_cast<std::size_t>(slot)].refusal, restoreText, slot + 1, cascade::core::plainerr::plainSourceLine(radioFacts[static_cast<std::size_t>(slot)].note));
                if (seam && slot == 1) { ctx.decoder = "APRS"; }   // TEST SEAM: one made-up decoder chip, so the pane's chip is seen
                ctx.traceMode = traceMode;
                const auto h = paneHover[static_cast<std::size_t>(slot)];
                ctx.hoverX = h.first;
                if (h.first >= 0) { ctx.cursorText = cursorText(rv.hzAtFrac(h.first), rv.dbAtFrac(h.first)); }
                ctx.linkShown = linkGroup.on();
                {
                    const LinkState ls = linkGroup.stateOf(slot, workspace.mask());
                    ctx.link = static_cast<int>(ls);
                    ctx.linkLabel = paneLinkLabel(slot + 1);
                    ctx.linkTip = ls == LinkState::CouldNotFollow ? couldNotFollowTip(slot + 1, fmtMHz(rv.state.tunedHz)) : paneLinkTip(ls == LinkState::Linked);
                }
                workspacePublisher.publishPane(rv, ctx);
                {   // this pane's 3D surface, from THIS radio's window, range and state
                    foxsdr::slintview3d::PaneFrame pf;
                    pf.running = (rv.state.flags & FOXAPI_RX_RUNNING) != 0;
                    pf.dbMin = rv.state.dbMin;
                    pf.dbMax = rv.state.dbMax;
                    pf.centreHz = rv.fig.view.centreHz;
                    pf.spanHz = rv.fig.view.spanHz;
                    pf.tunedHz = rv.state.tunedHz;
                    pf.nowMs = nowMs();
                    pf.captionAge = cascade::i18n::tr("Age (s)");
                    for (const auto& m : lists.markers) { pf.markers.push_back({m.hz, "M" + std::to_string(m.id) + " " + fmtNum(m.hz / 1e6, 3) + " MHz"}); }
                    view3dBank.publishPane(slot, pf, ui->get_view_index() == 0);
                }
            }
        }
        const ViewWindow v = selected().fig.view;   // the window the figures were laid out for (before this tick's frame moved the baseband)

        // answers: log anything the engine refused (a refusal UI is the notices of phase 3)
        FoxCommandResult r[8]; for (auto& x2 : r) { x2.structSize = sizeof(x2); }
        const int32_t got = api->poll_results(session, r, 8);
        for (int32_t i = 0; i < got; ++i) {
            refusalPopup.onAnswer(r[i]);   // 0.99.113: the answer to a radio choice THIS window sent, refused because a patch part holds the radio -> the popup
            toolsBank.onAnswer(r[i]);   // the answers the airband section waits for (an airport's rows, a preset's chunks, Listen, Export, Remove)
            extendBank.onAnswer(r[i]);  // a SERVER_CONFIG's (Web access and CAT control): a refusal becomes the web box's red line
            patchBank.onAnswer(r[i]);   // the draft's SET_GRAPH (its commit is settled by this answer) and the radio scan's
            transmitBank.onAnswer(r[i]);   // a refused LATCH or consent (the Transmit page's key note)
            deckOnAnswer(r[i]);
            if (netRadioSetup) { netRadioSetup->onAnswer(r[i]); }   // lane F2: the answer to the setup screen's Open
            if (laneLp) { laneLp->onAnswer(r[i]); }   // screen lane L: the refusal of an op it sent
            if (laneMp) { laneMp->onAnswer(r[i]); }   // screen lane M: the same
            if (laneS1p) { laneS1p->onAnswer(r[i]); }   // screen lane S1: the same
            if (laneS2p) { laneS2p->onAnswer(r[i]); }   // screen lane S2: the same
            if (s4bp) { s4bp->onAnswer(r[i]); }       // screen lane S4b: the same
            if (s4p) { s4p->onAnswer(r[i]); }         // screen lane S4: the same
            if (s5p) { s5p->onAnswer(r[i]); }   // screen lane S5: the same
            if (laneS3p) { laneS3p->onAnswer(r[i]); }   // screen lane S3: the same
            if (r[i].status != FOXAPI_OK && r[i].status != FOXAPI_NO_CHANGE) { std::fprintf(stderr, "foxsdr-slint: op 0x%04x answered %d: %s\n", r[i].op, r[i].status, r[i].message); }
        }

        // THE PLUGIN KIT'S DUTIES (plugin_kit.hpp): the directive, the poll, the pictures, the lists when they moved, the front end's facts,
        // the browser's tiles, the track-info lines, the plugin-use table, the events and the tickets - then its pages (kit_publish.cpp).
        kit.tick(state, listMoved, face == Face::Nixie ? "nixie" : face == Face::Drum ? "neon" : "plain");
        // VEHICLE MODE: after the kit (its targets are this tick's). --vehicle is the "start with Windows" start: asked for once the window is up and ticking.
        if (boot.vehicle && tickNo == 3) { vehicle.request(true); }
        vehicle.tick(state, monoSeconds());
        notices.tick(static_cast<std::int64_t>(nowMs()));   // after the kit's directive: the modules a transfer brought are in place
        extendBank.publish(state);   // before the kit's pages: the store page of kind 9 is built from the model this hands over
        for (const FoxCommandResult& r2 : kit.takeUnclaimedResults()) { refusalPopup.onAnswer(r2); patchBank.onAnswer(r2); transmitBank.onAnswer(r2); deckOnAnswer(r2); if (laneLp) { laneLp->onAnswer(r2); } if (laneMp) { laneMp->onAnswer(r2); } if (laneS1p) { laneS1p->onAnswer(r2); } if (laneS2p) { laneS2p->onAnswer(r2); } if (s4p) { s4p->onAnswer(r2); } if (s5p) { s5p->onAnswer(r2); } if (laneS3p) { laneS3p->onAnswer(r2); } }   // an answer the kit's own poll took first: the draft waits for it
        patchBank.publish(state);    // before the kit's pages too: the Patch presets page of kind 10 is built from the model this hands over
        transmitBank.publish(state); // ... and the Transmit page of kind 11 (and the key's batch for this tick)
        // THE MAP'S LOOK, from the interface half each tick (SYSTEM > Display saves it there): the aircraft icon size, the trail width and the trail style, bounded
        // as the classic window bounds them (map_compositor.hpp mapLookOf). The kit republishes the maps only when the look changed.
        simpleBank->tick(state);   // THE SIMPLE VIEW: before the kit publishes, so a page its face asks for is built this tick
        {   // SIMPLE'S SQUELCH (above): on starting to play, on another radio, and when a station is picked - never merely because the threshold moved (a knob is the person's hand).
            // What a plugin or the Airband monitor plays is not touched.
            const auto& air = toolsBank.models().airband;
            const int radio = radios.selected + 1;
            const bool playing = simpleBank->simple() && ui->global<::SimpleView>().get_face() == 0 && (state.flags & FOXAPI_RX_RUNNING) != 0u
                && state.audioMutedBy[0] == '\0' && cascade::gui::programmeNote(state).empty() && !(air.listening && air.here);
            const bool edge = simpleSquelch.newlyPlaying(playing, radio);
            if (!simpleBank->simple()) { simpleSquelchGiveBack(); }
            if (playing) {
                const foxsdr::simplesquelch::Now now{state.squelchDb, simpleSquelchAutoOn()};
                simpleSquelch.saw(radio, now);
                if (edge || simpleStationPicked) { simpleSquelchSend(simpleSquelch.open(radio, now)); }
            }
            simpleStationPicked = false;
        }
        swfPage.tick(state);       // ...and its waterfall, after it has said which face is in front
        modeSwitch.tick();         // THE MODE CONTROL: the face in front, republished only when it or the words changed
        if (savedNoteUntil != std::chrono::steady_clock::time_point{} && std::chrono::steady_clock::now() >= savedNoteUntil) { savedNoteUntil = {}; ui->set_saved_note(ss("")); }
        if (simpleVisit && simpleBank->simple()) { endVisit(); }   // back in the Simple view by any way (the view key, the search box)
        publisher.setRadios(workspace.mask());
        publisher.setMapLook(foxsdr::slintmap::mapLookOf(duties.interfaceHalf().aircraftIconPx, duties.interfaceHalf().mapTrailWidthPx, duties.interfaceHalf().mapTrailStyle));
        publisher.setListColumns(duties.interfaceHalf().mapListColumns);
        publisher.publish(state);
        signalBank.setSelectedRadio(workspace.selectedRadio());
        signalBank.publish(state);
        systemBank.publish(state);
        scopeBank.publish(state, static_cast<double>(nowMs()) / 1000.0);
        {   // the 3D surface of the waterfall: repainted only while it is the page on screen and something it shows moved
            publishExport();   // lane S1: a finished file, and what the selected radio's store holds
            foxsdr::slintview3d::Wf3dContext wf3d;
            wf3d.visible = ui->get_view_index() == 0;
            wf3d.running = (state.flags & FOXAPI_RX_RUNNING) != 0;
            wf3d.dbMin = state.dbMin;
            wf3d.dbMax = state.dbMax;
            wf3d.centreHz = v.centreHz;
            wf3d.spanHz = v.spanHz;
            wf3d.tunedHz = state.tunedHz;
            wf3d.nowMs = nowMs();
            if (wf3d.visible) { for (const auto& m : lists.markers) { wf3d.markers.push_back({m.hz, "M" + std::to_string(m.id) + " " + fmtNum(m.hz / 1e6, 3) + " MHz"}); } }
            view3dBank.publish(wf3d);
            view3dBank.publishRadar(scopeBank.radar3dFeed(), wf3d.nowMs);   // the radar scope's 3D airspace: its feed is empty unless the SCOPE tab is up with a position
            view3dBank.publishTunnel(scopeBank.tunnel3dFeed(), wf3d.nowMs); // the demod scope's 3D tunnel: its feed is empty unless the window is open on a baseband input
            view3dBank.publishSurvey(wf3d.nowMs);                           // the Survey Engine page's 3D surface: read from the kit's panel, only while that page is on screen
            {   // the Radiosondes page's 3D track: the host records the balloons' heard altitudes every tick, draws only while that page is on screen
                foxsdr::slintview3d::View3DPublisher::SondeContext sc;
                sc.nowMs = wf3d.nowMs;
                sc.hasRx = (state.flags & FOXAPI_RX_POSITION_SET) != 0u;
                sc.rxLatDeg = state.rxLatDeg;
                sc.rxLonDeg = state.rxLonDeg;
                view3dBank.publishSonde(sc);
            }
        }
        toolsBank.setScopeFacts(scopeBank.demodSignal(), scopeBank.demodOpen(), scopeBank.demodLive(), scopeBank.radarOn());
        toolsBank.publish(state, systemBank.models().serial.gps);
        if (!retuneProbe.empty()) {
            ++retuneProbeTicks;
            if (retuneProbeTicks == 40) {
                const int notches = std::atoi(retuneProbeField(0).c_str());
                for (int n = 0; n < notches; ++n) { zoomView(kZoomPerNotch, 0.5); }
            }
            if (retuneProbeTicks == 50 && retuneProbeField(2) == "off") { ui->invoke_follow_band_plan_toggled(false); }
            if (retuneProbeTicks == 60) { ui->invoke_typed(ss(retuneProbeField(1))); }
        }
        if (toolsProbe && ++toolsProbeTicks == 60) {
            auto&& te = ui->global<ToolsEvents>();
            te.invoke_bookmark_search(ss("kord"));
            te.invoke_position_lat(ss("51.50"));
            te.invoke_position_lon(ss("-0.12"));
            te.invoke_airband_code(ss("kord"));
            te.invoke_airband_freq(ss("118.1"));
            te.invoke_airband_name(ss("Probe tower"));
        }
        if (extendProbe && ++extendProbeTicks == 60) {
            auto&& xe = ui->global<ExtendEvents>();
            xe.invoke_web_port(ss("9090"));
            xe.invoke_web_user(ss("probe"));
            xe.invoke_store_search(ss("ads"));
            xe.invoke_store_sites_toggle();
            xe.invoke_store_site_draft(ss("https://example.invalid/index.json"));
        }
        // the bounded run's self-capture of the language path: at tick 60 the Language dropdown picks the code (save, setLanguage, bundled translation, re-publish)
        if (!languageChangeCapture.empty() && ++captureTicks == 60) { systemBank.languageChangeForCapture(languageChangeCapture); }
    };

    // THE SCRIPTED INPUT (input_script.hpp, input_target.hpp; docs 6.47): FOXSDR_INPUT_SCRIPT names a file of steps that a bounded run plays
    // against this window's controls by their accessible labels, each step's effect read back from the engine through the table by name
    // (`state`). Only in a bounded run, like every other hook here; a script that does not parse ends the run before the window opens
    // (exit 2), a step that fails or is never reached makes the run exit 3.
    // `state radio.<n>.<field>` (design 3.6: the drive language's per-radio read-back) is `state workspace.r.<n>.<field>`: radio n's own state whichever radio is selected - running, tuned, centre, mode,
    // volume, muted, agc, agcfixed, nb, nbthreshold, device, rate, decoder, notice, gains, gainstage, rates, ratenames, antennas, antennanames. Plain `state <name>` stays the selected radio.
    std::function<std::string(const std::string&, std::string&)> readStateOf;
    const auto readState = [&](const std::string& nameIn, std::string& out) -> std::string {
        if (nameIn.rfind("radio.", 0) == 0) { return readStateOf("workspace.r." + nameIn.substr(6), out); }
        const std::string& name = nameIn;
        static const std::pair<const char*, std::uint32_t> flagNames[] = {
            {"running", FOXAPI_RX_RUNNING}, {"deviceOpen", FOXAPI_RX_DEVICE_OPEN}, {"faulted", FOXAPI_RX_FAULTED}, {"muted", FOXAPI_RX_MUTED},
            {"squelchOpen", FOXAPI_RX_SQUELCH_OPEN}, {"stereo", FOXAPI_RX_STEREO_ENABLED}, {"stereoActive", FOXAPI_RX_STEREO_ACTIVE}, {"nr", FOXAPI_RX_NR},
            {"notch", FOXAPI_RX_NOTCH}, {"autoNotch", FOXAPI_RX_AUTO_NOTCH}, {"agc", FOXAPI_RX_DEVICE_AGC}, {"agcSupported", FOXAPI_RX_AGC_SUPPORTED},
            {"recordingIq", FOXAPI_RX_RECORDING_IQ}, {"recordingAudio", FOXAPI_RX_RECORDING_AUDIO}, {"scanner", FOXAPI_RX_SCANNER_ACTIVE},
            {"decoderActive", FOXAPI_RX_DECODER_ACTIVE}, {"txAvailable", FOXAPI_RX_TX_AVAILABLE}, {"txKeyed", FOXAPI_RX_TX_KEYED}, {"sinkOpen", FOXAPI_RX_SINK_OPEN},
            {"webListening", FOXAPI_RX_WEB_LISTENING}, {"biasTeePresent", FOXAPI_RX_BIAS_TEE_PRESENT}, {"biasTeeOn", FOXAPI_RX_BIAS_TEE_ON},
            {"patchRunning", FOXAPI_RX_PATCH_RUNNING}, {"deviceOpening", FOXAPI_RX_DEVICE_OPENING}, {"positionSet", FOXAPI_RX_POSITION_SET}};
        for (const auto& f : flagNames) { if (name == f.first) { out = (state.flags & f.second) ? "1" : "0"; return std::string(); } }
        static const std::pair<const char*, std::uint32_t> listNames[] = {
            {"modes", FOXAPI_LIST_MODES}, {"bandwidths", FOXAPI_LIST_BANDWIDTHS}, {"devices", FOXAPI_LIST_DEVICES}, {"sampleRates", FOXAPI_LIST_SAMPLE_RATES},
            {"gains", FOXAPI_LIST_GAINS}, {"antennas", FOXAPI_LIST_ANTENNAS}, {"bookmarks", FOXAPI_LIST_BOOKMARKS}, {"decoders", FOXAPI_LIST_DECODERS},
            {"plugins", FOXAPI_LIST_PLUGINS}, {"catalogue", FOXAPI_LIST_CATALOGUE}, {"audioDevices", FOXAPI_LIST_AUDIO_DEVICES}, {"freqMarkers", FOXAPI_LIST_FREQ_MARKERS},
            {"marks", FOXAPI_LIST_MARKERS}, {"bandPlan", FOXAPI_LIST_BAND_PLAN}, {"presets", FOXAPI_LIST_PRESETS}, {"deviceOptions", FOXAPI_LIST_DEVICE_OPTIONS},
            {"serialPorts", FOXAPI_LIST_SERIAL_PORTS}, {"userPresets", FOXAPI_LIST_USER_PRESETS}, {"bookmarkGroups", FOXAPI_LIST_BOOKMARK_GROUPS},
            {"statusLines", FOXAPI_LIST_STATUS_LINES}, {"converters", FOXAPI_LIST_CONVERTERS}, {"patchNodes", FOXAPI_LIST_PATCH_NODES}, {"patchWires", FOXAPI_LIST_PATCH_WIRES},
            {"recordings", FOXAPI_LIST_RECORDINGS}, {"decoderLines", FOXAPI_LIST_DECODER_LINES}, {"bandPlans", FOXAPI_LIST_BAND_PLANS}, {"muteCauses", FOXAPI_LIST_MUTE_CAUSES},
            {"pluginCommands", FOXAPI_LIST_PLUGIN_COMMANDS}, {"servers", FOXAPI_LIST_SERVERS}, {"airbandChannels", FOXAPI_LIST_AIRBAND_CHANNELS},
            {"pluginSettings", FOXAPI_LIST_PLUGIN_SETTINGS}, {"storeUpdates", FOXAPI_LIST_STORE_UPDATES}, {"gps", FOXAPI_LIST_GPS}, {"patchPresetsList", FOXAPI_LIST_PATCH_PARTS}};
        // count.<list> / list.<list>.count|names|details|values - <list> a name above or the table's number; names and details are joined by " | "
        if (name.rfind("count.", 0) == 0 || name.rfind("list.", 0) == 0) {
            const bool count = name.rfind("count.", 0) == 0;
            std::string spec = name.substr(count ? 6 : 5);
            std::string what = "count";
            if (!count) {
                const std::size_t dot = spec.find('.');
                if (dot == std::string::npos) { return "list.<list>.count|names|details|values, not " + name; }
                what = spec.substr(dot + 1);
                spec = spec.substr(0, dot);
            }
            std::uint32_t id = 0;
            for (const auto& l : listNames) { if (spec == l.first) { id = l.second; } }
            if (id == 0 && !spec.empty() && std::isdigit(static_cast<unsigned char>(spec[0]))) { id = static_cast<std::uint32_t>(std::atoi(spec.c_str())); }
            if (id == 0) { return "no list named " + spec; }
            int n = 0;
            std::string joined;
            readList(id, [&](const FoxListItem& it) {
                ++n;
                const std::string piece = what == "names" ? std::string(it.name) : what == "details" ? std::string(it.detail) : fmt("%.6f", it.value[0]);
                joined += (joined.empty() ? "" : " | ") + piece;
            });
            if (what == "count") { out = std::to_string(n); return std::string(); }
            if (what == "names" || what == "details" || what == "values") { out = joined; return std::string(); }
            return "list.<list>.count|names|details|values, not " + name;
        }
        // pluginSetting.<catalogue id>.<key>: one plugin setting as the engine holds it, found by its module and its key (lane E30). The table's own fact.plugin.setting.<n>
        // counts across every fitted module's settings, so its number moves when another module is fitted: no script addresses a setting by it.
        if (name.rfind("pluginSetting.", 0) == 0) {
            const std::string rest = name.substr(14);
            const std::size_t dot = rest.find('.');
            if (dot == std::string::npos || dot == 0u) { return "pluginSetting.<catalogue id>.<key>, not " + name; }
            const std::string head = rest.substr(0, dot) + "-", key = rest.substr(dot + 1);
            bool found = false;
            std::string value;
            readList(FOXAPI_LIST_PLUGIN_SETTINGS, [&](const FoxListItem& it) {
                const std::string file = it.detail;
                if (found || file.size() <= head.size() || file.compare(0, head.size(), head) != 0 || file[head.size()] < '0' || file[head.size()] > '9') { return; }
                const std::string fact = "fact.plugin.setting." + std::to_string(static_cast<long long>(it.id));
                std::string spec;
                if (!world.fact((fact + ".spec").c_str(), spec) || spec.substr(0, spec.find('\x1F')) != key) { return; }
                found = world.fact(fact.c_str(), value);
            });
            if (!found) { return "no setting " + key + " of a fitted module " + rest.substr(0, dot); }
            out = value;
            return std::string();
        }
        // update.<shown|headline|note|primary|withdrawn>: the update card as the duties made it (docs 6.63: the kill switch's notice is read back through these)
        if (name.rfind("update.", 0) == 0) {
            const UpdateCardModel& card = duties.card();
            const std::string what = name.substr(7);
            if (what == "shown") { out = card.shown ? "1" : "0"; return std::string(); }
            if (what == "headline") { out = card.headline; return std::string(); }
            if (what == "note") { out = card.note; return std::string(); }
            if (what == "primary") { out = card.primary; return std::string(); }
            if (what == "withdrawn") { out = card.withdrawn ? "1" : "0"; return std::string(); }
            if (what == "critical") { out = card.critical ? "1" : "0"; return std::string(); }
            if (what == "error") { out = card.error; return std::string(); }
            return "update.shown|headline|note|primary|withdrawn|critical|error, not " + name;
        }
        // team.<shown|id|more|important|date|lines>: the team message card as the duties made it (window gaps lane 1: Seen is read back through these)
        if (name.rfind("team.", 0) == 0) {
            const foxsdr::slinthost::TeamMessageModel& t = duties.teamMessage();
            const std::string what = name.substr(5);
            if (what == "shown") { out = t.shown ? "1" : "0"; return std::string(); }
            if (what == "id") { out = t.id; return std::string(); }
            if (what == "more") { out = std::to_string(t.more); return std::string(); }
            if (what == "important") { out = t.important ? "1" : "0"; return std::string(); }
            if (what == "date") { out = t.date; return std::string(); }
            if (what == "lines") { for (const std::string& l : t.lines) { out += (out.empty() ? "" : " / ") + l; } return std::string(); }
            if (what == "seen") { for (const std::string& s : duties.interfaceHalf().messagesSeen) { out += (out.empty() ? "" : ",") + s; } return std::string(); }
            return "team.shown|id|more|important|date|lines|seen, not " + name;
        }
        if (name.rfind("fact.", 0) == 0) { return world.fact(name.c_str(), out) ? std::string() : "no fact " + name; }
        // LANE S1 read-backs. layouts.count (the user's own), layouts.names (all, "|" between), layouts.open (the sheet), layouts.note; layout.<bank|sections|rail|view|split|workspace|link|wf3d|selected|tuned|mode>
        // (the window as a layout would capture it NOW); export.<note|working|rows|segments|path|length|format> (the selected radio's store and the last file); marks.[r<n>.]<named|tabs|total|wfnamed|wftabs|tabitems0>
        // (the names of plugin marks as laid out: drawn, "+N" tabs, all marks, and how many names tab 0 stands for); trace.<mode|decay|density> (the trace display: 0 normal 1 peak 2 average 3 persistence)
        if (name.rfind("layouts.", 0) == 0) {
            const std::string what = name.substr(8);
            if (what == "count") { out = std::to_string(layoutBook.user().size()); return std::string(); }
            if (what == "names") { std::string j; for (const auto& l : layoutBook.all()) { j += (j.empty() ? "" : "|") + l.name; } out = j; return std::string(); }
            if (what == "open") { out = ui->global<LayoutsModel>().get_open() ? "1" : "0"; return std::string(); }
            if (what == "note") { out = layoutNote; return std::string(); }
            return "layouts.<count|names|open|note>, not " + name;
        }
        if (name.rfind("layout.", 0) == 0) {
            const std::string what = name.substr(7);
            const foxsdr::slintlayouts::Window w = layoutWindow();
            if (what == "bank") { out = std::to_string(w.bank); }
            else if (what == "sections") { out = std::to_string(w.sections); }
            else if (what == "rail") { out = w.railFolded ? "1" : "0"; }
            else if (what == "view") { out = std::to_string(w.view); }
            else if (what == "split") { out = std::to_string(w.splitPct); }
            else if (what == "workspace") { out = std::to_string(w.workspace); }
            else if (what == "link") { out = w.link ? "1" : "0"; }
            else if (what == "wf3d") { out = w.wf3d ? "1" : "0"; }
            else if (what == "panes") { out = std::to_string(w.wf3dPanes); }
            else if (what == "selected") { out = std::to_string(w.selected); }
            else if (what == "tuned") { out = std::to_string(w.tunedHz); }
            else if (what == "mode") { out = std::to_string(w.mode); }
            else { return "layout.<bank|sections|rail|view|split|workspace|link|wf3d|panes|selected|tuned|mode>, not " + name; }
            return std::string();
        }
        if (name.rfind("export.", 0) == 0) {
            const std::string what = name.substr(7);
            const foxsdr::slintexport::SpectrumStore& store = spectrumStores[static_cast<std::size_t>(radios.selected)];
            if (what == "note") { out = exportNote; }
            else if (what == "working") { out = exportJob.pending() ? "1" : "0"; }
            else if (what == "rows") { out = std::to_string(store.rows()); }
            else if (what == "segments") { out = std::to_string(store.segments()); }
            else if (what == "path") { out = std::string(ui->global<ExportModel>().get_path()); }
            else if (what == "length") { out = std::to_string(exportLengthIdx); }
            else if (what == "format") { out = std::to_string(exportFormatIdx); }
            else if (what == "lastpath") { out = exportLastPath; }
            else if (what == "fileinfo" || what == "peakoffset") {
                // A BOUNDED RUN'S read-back of the last file written: fileinfo = what kind of file and how much is in it, peakoffset = the strongest column of the newest row of a FoxSDR spectrum file, in Hz
                // from the segment's centre (the carrier's place, as a file reader would find it)
                std::vector<std::uint8_t> bytes;
                if (!exportLastPath.empty()) {
                    if (std::FILE* f = std::fopen(exportLastPath.c_str(), "rb")) {
                        std::uint8_t buf[8192];
                        std::size_t n;
                        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) { bytes.insert(bytes.end(), buf, buf + n); }
                        std::fclose(f);
                    }
                }
                if (bytes.empty()) { return std::string("no file has been written"); }
                const bool fsw = bytes.size() > 4 && std::memcmp(bytes.data(), "FXSP", 4) == 0;
                const bool png = bytes.size() > 8 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G';
                if (what == "peakoffset") {
                    if (!fsw) { return std::string("the last file is not a FoxSDR spectrum file"); }
                    const auto snap = foxsdr::slintexport::readBinary(bytes);
                    if (!snap || snap->empty()) { return std::string("the file cannot be read back"); }
                    const foxsdr::slintexport::Segment& seg = snap->segments.back();
                    const std::size_t row = seg.rows() - 1;
                    std::uint32_t best = 0;
                    for (std::uint32_t c = 1; c < seg.columns; ++c) { if (seg.levels[row * seg.columns + c] > seg.levels[row * seg.columns + best]) { best = c; } }
                    out = fmt("%.0f", (static_cast<double>(best) + 0.5) * seg.spanHz / static_cast<double>(seg.columns) - seg.spanHz / 2.0);
                } else if (png) {
                    out = "png " + foxsdr::slintexport::pngText(bytes, "FoxSDR");
                } else if (fsw) {
                    const auto snap = foxsdr::slintexport::readBinary(bytes);
                    out = snap ? "fsw rows=" + std::to_string(snap->rows()) + " segments=" + std::to_string(snap->segments.size()) : std::string("fsw unreadable");
                } else {
                    std::size_t rows = 0;
                    std::size_t at = 0;
                    while (at < bytes.size()) {   // lines that are not '#' header lines
                        std::size_t end = at;
                        while (end < bytes.size() && bytes[end] != 10) { ++end; }
                        if (end > at && bytes[at] != '#') { ++rows; }
                        at = end + 1;
                    }
                    out = "csv rows=" + std::to_string(rows);
                }
            }
            else { return "export.<note|working|rows|segments|path|length|format|lastpath|fileinfo|peakoffset>, not " + name; }
            return std::string();
        }
        // pane.r<n>.<what> (lane X, row P1): what radio n's pane was last PUBLISHED with, read back from the row the window holds
        if (name.rfind("pane.", 0) == 0) {
            std::string what = name.substr(5);
            int slot = radios.selected;
            if (what.size() > 2 && what[0] == 'r' && std::isdigit(static_cast<unsigned char>(what[1])) != 0 && what.find('.') != std::string::npos) {
                slot = std::clamp(std::atoi(what.c_str() + 1) - 1, 0, kMaxRadios - 1);
                what = what.substr(what.find('.') + 1);
            }
            const auto& d = workspacePublisher.publishedRow(slot).pane;
            if (what == "airmarks") { out = std::to_string(d.airband_channels ? d.airband_channels->row_count() : 0u); }
            else if (what == "airmarksmax") { out = std::to_string(workspacePublisher.maxAirMarks(slot)); }
            else if (what == "airblock") { out = d.airband_block.empty() ? std::string("-") : std::string(d.airband_block.data(), d.airband_block.size()); }
            else if (what == "airhearing") { out = d.airband_hearing.empty() ? std::string("-") : std::string(d.airband_hearing.data(), d.airband_hearing.size()); }
            else if (what == "showvfo") { out = d.show_vfo ? "1" : "0"; }
            else if (what == "peak") { out = d.peak.empty() ? std::string("-") : std::string(d.peak.data(), d.peak.size()); }
            else if (what == "gap") { out = fmt("%.3f", static_cast<double>(d.wf_gap_pos)); }
            else if (what == "gapabove") { out = d.wf_gap_above.empty() ? std::string("-") : std::string(d.wf_gap_above.data(), d.wf_gap_above.size()); }
            else if (what == "gapbelow") { out = d.wf_gap_below.empty() ? std::string("-") : std::string(d.wf_gap_below.data(), d.wf_gap_below.size()); }
            else if (what == "rail") { out = fmt("%.3f", static_cast<double>(d.wf_rail_pos)); }
            else if (what == "raillabel") { out = d.wf_rail_label.empty() ? std::string("-") : std::string(d.wf_rail_label.data(), d.wf_rail_label.size()); }
            else { return "pane.[r<n>.]<airmarks|airmarksmax|airblock|airhearing|showvfo|peak|gap|gapabove|gapbelow|rail|raillabel>, not " + name; }
            return std::string();
        }
        if (name.rfind("marks.", 0) == 0) {
            std::string what = name.substr(6);
            int slot = radios.selected;
            if (what.size() > 2 && what[0] == 'r' && std::isdigit(static_cast<unsigned char>(what[1])) != 0 && what.find('.') != std::string::npos) {
                slot = std::clamp(std::atoi(what.c_str() + 1) - 1, 0, kMaxRadios - 1);
                what = what.substr(what.find('.') + 1);
            }
            const PaneFigures& f = radios.at(slot).fig;
            const auto drawn = [](const std::vector<FigureMark>& v) { int n = 0; for (const auto& m : v) { n += m.row >= 0 ? 1 : 0; } return n; };
            if (what == "named") { out = std::to_string(drawn(f.marks)); }
            else if (what == "tabs") { out = std::to_string(f.markTabs.size()); }
            else if (what == "total") { out = std::to_string(f.marks.size()); }
            else if (what == "wfnamed") { out = std::to_string(drawn(f.wfMarks)); }
            else if (what == "wftabs") { out = std::to_string(f.wfMarkTabs.size()); }
            else if (what == "tabitems0") { out = std::to_string(f.markTabs.empty() ? 0 : f.markTabs[0].items.size()); }
            else { return "marks.[r<n>.]<named|tabs|total|wfnamed|wftabs|tabitems0>, not " + name; }
            return std::string();
        }
        // patchface.<s|m><k>.<what> (docs/multi-radio-records/patch-faces.md): the PATCH page's Spectrum and Map faces, measured from what they were painted from
        if (name.rfind("patchface.", 0) == 0) { return patchBank.faceState(name.substr(10), out); }
        // wf.<what> (lane B): the waterfall's and the readouts' read-backs
        if (name.rfind("wf.", 0) == 0) {
            const std::string what = name.substr(3);
            RadioView& rv = selected();
            if (what == "palette") { out = std::to_string(paletteIdx); }
            else if (what == "speed") { out = std::to_string(speedIdx); }
            else if (what == "stamp") { out = std::to_string(stampMode); }
            else if (what == "lines") { out = std::to_string(rv.pacer.lines()); }
            else if (what == "rowspacing") { out = fmt("%.4f", rv.secondsPerRow); }
            else if (what == "keycustom") { out = ui->global<WaterfallLook>().get_custom() ? "1" : "0"; }
            else if (what == "ticks") { out = std::to_string(rv.shownAgeTicks.size()); }
            else if (what == "tick1") { out = rv.shownAgeTicks.size() > 1 ? rv.shownAgeTicks[1].label : std::string("-"); }
            else if (what == "tick1frac") { out = rv.shownAgeTicks.size() > 1 ? fmt("%.4f", rv.shownAgeTicks[1].frac) : std::string("-"); }
            else if (what == "foot") { out = rv.fig.footLeft; }
            // window gaps lane 4: the gap break, the key's coverage, the range rail and what the Airband monitor puts on the plots
            else if (what == "gap") { out = fmt("%.3f", static_cast<double>(rv.fig.wfChrome.gapPos)); }
            else if (what == "gapabove") { out = rv.fig.wfChrome.gapAbove.empty() ? std::string("-") : rv.fig.wfChrome.gapAbove; }
            else if (what == "gapbelow") { out = rv.fig.wfChrome.gapBelow.empty() ? std::string("-") : rv.fig.wfChrome.gapBelow; }
            else if (what == "rail") { out = fmt("%.3f", static_cast<double>(rv.fig.wfChrome.railPos)); }
            else if (what == "cover") { out = std::to_string(rv.fig.wfChrome.coveredRows); }
            else if (what == "airlistening") { out = rv.fig.airListening ? "1" : "0"; }
            else if (what == "airmarks") { out = std::to_string(rv.fig.airMarks.size()); }
            else if (what == "airmarksmax") { out = std::to_string(airMarksMax); }   // the most marks any picture of this run has had: a block lands and moves, so one tick may have none
            else if (what == "airopen") { std::size_t n = 0; for (const auto& m : rv.fig.airMarks) { n += m.open ? 1u : 0u; } out = std::to_string(n); }
            else if (what == "airblock") { out = rv.fig.airBlock.empty() ? std::string("-") : rv.fig.airBlock; }
            else if (what == "airhearing") { out = rv.fig.airHearing.empty() ? std::string("-") : rv.fig.airHearing; }
            else if (what == "showvfo") { out = ui->get_show_vfo() ? "1" : "0"; }
            else if (what == "showpeak") { out = ui->get_show_peak() ? "1" : "0"; }
            else if (what.rfind("px", 0) == 0) {   // wf.px<x>: the newest line's colour at column x as RRGGBB
                const std::size_t x = static_cast<std::size_t>(std::atoi(what.c_str() + 2));
                if (x >= rv.wells.size.wfW) { return "wf.px<x>: x is off the picture"; }
                const Rgba c = rv.wells.picture[x];
                out = cascade::core::formatText("%02X%02X%02X", static_cast<unsigned>(c.r), static_cast<unsigned>(c.g), static_cast<unsigned>(c.b));
            }
            else if (what == "hipx") {   // the strongest-looking pixel of the newest line (the carrier): RRGGBB
                Rgba best{}; int bs = -1;
                for (std::uint32_t x = 0; x < rv.wells.size.wfW; ++x) { const Rgba c = rv.wells.picture[x]; const int sum = c.r + c.g + c.b; if (sum > bs) { bs = sum; best = c; } }
                out = cascade::core::formatText("%02X%02X%02X", static_cast<unsigned>(best.r), static_cast<unsigned>(best.g), static_cast<unsigned>(best.b));
            }
            else if (what == "toppx") { std::size_t lit = 0; for (std::uint32_t x = 0; x < rv.wells.size.wfW; ++x) { const Rgba c = rv.wells.picture[x]; lit += (c.r > 0x30 || c.g > 0x30 || c.b > 0x30) ? 1 : 0; } out = std::to_string(lit); }
            else { return "wf.<palette|speed|stamp|lines|rowspacing|keycustom|ticks|tick1|tick1frac|foot|px<x>|hipx|toppx>, not " + name; }
            return std::string();
        }
        // look.<what> (lane B): the extras' read-backs - the peak labels, SNR, channel power, tracker, A / B, reference, history, the zoom and the compact window
        if (name.rfind("lb.", 0) == 0) {
            const std::string what = name.substr(3);
            RadioView& rv = selected();
            if (what == "peaks") { out = std::to_string(rv.peaks.size()); }
            else if (what == "peakhz") { out = rv.peaks.empty() ? std::string("0") : fmt("%.0f", rv.peaks.front().hz); }
            else if (what == "snr") { out = rv.snr.valid ? fmt("%.1f", rv.snr.snrDb) : std::string("-"); }
            else if (what == "floor") { out = rv.snr.valid ? fmt("%.1f", rv.snr.floorDb) : std::string("-"); }
            else if (what == "power") { out = fmt("%.1f", rv.channelPowerDb); }
            else if (what == "trackvalid") { out = rv.track.valid ? "1" : "0"; }
            else if (what == "trackhz") { out = fmt("%.0f", rv.track.hz); }
            else if (what == "trackoffset") { out = fmt("%.1f", rv.track.offsetHz); }
            else if (what == "abset") { out = std::to_string((rv.ab.aSet ? 1 : 0) + (rv.ab.bSet ? 2 : 0)); }
            else if (what == "abdeltahz") { out = fmt("%.0f", rv.abRead.deltaHz); }
            else if (what == "abdeltadb") { out = std::isnan(rv.abRead.deltaDb) ? std::string("nan") : fmt("%.1f", rv.abRead.deltaDb); }
            else if (what == "refset") { out = rv.reference.set ? "1" : "0"; }
            else if (what == "refcols") { std::size_t n = 0; for (const float f : rv.traceState.reference) { n += std::isnan(f) ? 0 : 1; } out = std::to_string(n); }
            else if (what == "history") { out = std::to_string(rv.history.samples().size()); }
            else if (what == "historyfile") { out = lookHistoryPath; }
            else if (what == "historyrows") {   // the rows (not the # lines or the header) of the CSV the last save wrote
                std::size_t rows = 0;
                if (!lookHistoryPath.empty()) { std::ifstream in(lookHistoryPath); std::string line; while (std::getline(in, line)) { if (!line.empty() && line[0] != '#' && line.rfind("utc,", 0) != 0) { ++rows; } } }
                out = std::to_string(rows);
            }
            else if (what == "shape") { out = std::to_string(traceShape); }
            else if (what == "minhold") { std::size_t n = 0; for (const float f : rv.traceState.minHold) { n += f < 299.0f ? 1 : 0; } out = std::to_string(n); }
            else if (what == "zoomspan") { out = fmt("%.0f", rv.currentView().spanHz); }
            else if (what == "zoomcentre") { out = fmt("%.0f", rv.currentView().centreHz); }
            else if (what == "compact") { out = ui->get_compact_strip() ? "1" : "0"; }
            else if (what == "railfolded") { out = ui->get_rail_folded() ? "1" : "0"; }
            else if (what == "bookmarks") { out = std::to_string(rv.fig.bookmarkHz.size()); }
            else if (what == "status") { out = lookStatus; }
            else { return "lb.<peaks|peakhz|snr|floor|power|trackvalid|trackhz|trackoffset|abset|abdeltahz|abdeltadb|refset|refcols|history|historyfile|historyrows|shape|minhold|zoomspan|zoomcentre|compact|railfolded|bookmarks|status>, not " + name; }
            return std::string();
        }
        if (name.rfind("trace.", 0) == 0) {
            const std::string what = name.substr(6);
            if (what == "mode") { out = std::to_string(traceMode); }
            else if (what == "decay") { out = std::to_string(persistenceDecayIdx); }
            else if (what == "density") { std::size_t n = 0; for (const float d : selected().traceState.density) { n += d > 0.0f ? 1 : 0; } out = std::to_string(n); }
            else { return "trace.<mode|decay|density>, not " + name; }
            return std::string();
        }
        // figure.<what> (lane S1): the One layout's picture as the host laid it out - plotheight / plotwidth (the pixels the window reports for the spectrum's plot, which the dB labels and the frequency
        // ticks are laid out over), dbticks (how many dB labels), dbpitch (the smallest gap between two of them in pixels, 0 with fewer than two)
        if (name.rfind("figure.", 0) == 0) {
            const std::string what = name.substr(7);
            if (what == "plotheight") { out = std::to_string(layoutOnePlot.h); return std::string(); }
            if (what == "plotwidth") { out = std::to_string(layoutOnePlot.w); return std::string(); }
            std::vector<Tick> ticks;   // the LABELLED ticks (the unlabelled ones are only lines)
            for (const Tick& t : selected().fig.dbTicks) { if (!t.label.empty()) { ticks.push_back(t); } }
            if (what == "dbticks") { out = std::to_string(ticks.size()); return std::string(); }
            if (what == "dbpitch") {
                double least = 0.0;
                for (std::size_t i = 1; i < ticks.size(); ++i) { const double gap = std::fabs(ticks[i].frac - ticks[i - 1].frac) * layoutOnePlot.h; least = i == 1 ? gap : std::min(least, gap); }
                out = fmt("%.1f", least);
                return std::string();
            }
            return "figure.<plotheight|plotwidth|dbticks|dbpitch>, not " + name;
        }
        if (name == "ui.language") { out = cascade::i18n::current(); return std::string(); }   // the code in force (docs 6.62: the CJK drive scripts read it and the face named below)
        if (name == "ui.cjkFamily") { out = std::string(ui->global<Theme>().get_cjk_family()); return std::string(); }
        if (name.rfind("transmit.", 0) == 0) { return transmitBank.readState(name, out); }   // the Transmit page's page / key / sent / withheld read-back (transmit_publish.hpp)
        // cfg.<field>: the interface half of the settings AS THE HOST HOLDS IT (host_duties interfaceHalf, kept by every bank's saveInterfaceHalf) - the
        // read-back for a control whose value never reaches the engine (the theme, the trail style, the diagnostics switch...). Scalars and strings;
        // a bool reads "true" / "false". An Engine-owned field reads the value the host loaded at start, not the engine's: ask the engine's state for those.
        if (name.rfind("cfg.", 0) == 0) {
            const std::string field = name.substr(4);
            const cascade::core::AppConfig& half = duties.interfaceHalf();
            bool hit = false, supported = true;
            cascade::core::forEachConfigField([&](const char* n, cascade::core::ConfigOwner, bool, auto member) {
                if (hit || field != n) { return; }
                hit = true;
                using T = std::decay_t<decltype(half.*member)>;
                if constexpr (std::is_same_v<T, bool>) { out = (half.*member) ? "true" : "false"; }
                else if constexpr (std::is_same_v<T, std::string>) { out = half.*member; }
                else if constexpr (std::is_floating_point_v<T>) { out = fmt("%.6f", static_cast<double>(half.*member)); }
                else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) { out = std::to_string(static_cast<long long>(half.*member)); }
                else { supported = false; }
            });
            if (!hit) { return "no settings field named " + field; }
            if (!supported) { return "cfg." + field + " is not a scalar or a string"; }
            return std::string();
        }
        // look.<what>: what the window is DRAWN with (docs 6.61), read from the window itself, not from the settings: scale (Window::scale_factor), width / height (the
        // logical size the screen lays out in), bg (the ground colour in force, "#rrggbb"), accent, face (nixie / neon / plain)
        // shown.<what>: whether a dialog or page is up (docs 6.61): import (the import dialog), storePlugin (the Plugin store's plugin page), about
        // store.railChip / store.railLamp / store.railOpen: what the DECODE bank's "Plugin store" row is DRAWN with (the window's own decode-rows model, row id "store"),
        // not what the logic computed: the chip word the user reads, the lamp (the LampState order: 0 off, 1 green, 2 amber, 3 red, 4 yellow) and whether the page is up.
        if (name == "store.bankChip") { out = std::string(ui->get_bank_chip()); return std::string(); }   // the bank header's own chip (top right of the bank)
        if (name == "store.railChip" || name == "store.railLamp" || name == "store.railOpen") {
            const auto rows = ui->get_decode_rows();
            if (rows) {
                for (std::size_t i = 0; i < rows->row_count(); ++i) {
                    const auto rowOpt = rows->row_data(i);
                    if (!rowOpt) { continue; }
                    const DecodeRow r = *rowOpt;
                    if (std::string(r.id) != "store") { continue; }
                    if (name == "store.railChip") { out = std::string(r.chip); }
                    else if (name == "store.railLamp") { out = std::to_string(static_cast<int>(r.dot)); }
                    else { out = r.open ? "1" : "0"; }
                    return std::string();
                }
            }
            return "no Plugin store row in the DECODE bank";
        }
        if (name.rfind("notices.", 0) == 0) {   // the notices sheet and a page's Notices heading (0.99.118)
            if (!notices.stateOf(name, out)) { return "notices.<open|step|sheet|heading.<file or catalogue key>>, not " + name; }
            return std::string();
        }
        if (name == "plugins.folder") {   // what is in the run's plugin folder, by file name: how a script proves that Cancel installed nothing
            out = cascade::core::pluginFolderFiles();
            return std::string();
        }
        if (name.rfind("store.", 0) == 0) {   // window gaps 3: the store page's strip, facts and notice, a fitted module's body, the DECODE row's chip, the clean-up foot
            if (!extendBank.stateOf(name.substr(6), out)) { return "store.<pictureIndex|frames|reach|facts|notice|noticeTick|keyEnabled|whatItDoes|chip|chipLit|cleanupLabel|cleanupOpen|cleanupReport|module.<key>.<frames|index|details|whatItDoes|facts|catalogued>>, not " + name; }
            return std::string();
        }
        if (name.rfind("shown.", 0) == 0) {
            const std::string what = name.substr(6);
            if (what == "import") { out = ui->get_import_dialog().shown ? "1" : "0"; return std::string(); }
            if (what == "storePlugin") { out = extendBank.models().store.plugin.shown ? "1" : "0"; return std::string(); }
            if (what == "about") { out = ui->get_about_open() ? "1" : "0"; return std::string(); }
            return "shown.import|storePlugin|about, not " + name;
        }
        if (name == "saved.note") { out = std::string(ui->get_saved_note()); return std::string(); }   // where the last screenshot went (the note over the view)
        if (name == "focus.place") { out = std::string(ui->global<FocusProbe>().get_place()); return std::string(); }   // which of the strip's and title bar's keyboard scopes took the focus last (drive fixes 2, item 9)
        if (name == "palette.count") { out = std::to_string(paletteActions.size()); return std::string(); }   // the command palette's rows for the query last typed (drive fixes 2, item 6)
        if (name == "palette.first") { out = paletteActions.empty() ? std::string() : std::string(paletteActions.front().kind) + " " + paletteActions.front().title; return std::string(); }
        if (name == "find.state") { out = findReveal.state(); return std::string(); }     // the control a search row led to: none, looking, shown, section, missing
        if (name == "find.label") { out = findReveal.label(); return std::string(); }
        if (name == "find.visible") { out = findReveal.visible() ? "1" : "0"; return std::string(); }
        if (name == "palette.titles") {
            out.clear();
            for (const PaletteAction& pa : paletteActions) { out += (out.empty() ? "" : " | ") + pa.title; }
            return std::string();
        }
        if (name.rfind("look.", 0) == 0) {
            const std::string what = name.substr(5);
            const auto hex = [](const slint::Color& c) {
                char b[16];
                std::snprintf(b, sizeof(b), "#%02x%02x%02x", static_cast<unsigned>(c.red()), static_cast<unsigned>(c.green()), static_cast<unsigned>(c.blue()));
                return std::string(b);
            };
            if (what == "scale") { out = fmt("%.2f", static_cast<double>(ui->window().scale_factor())); return std::string(); }
            if (what == "width") { out = fmt("%.0f", static_cast<double>(ui->get_win_w())); return std::string(); }
            if (what == "height") { out = fmt("%.0f", static_cast<double>(ui->get_win_h())); return std::string(); }
            if (what == "physw") { out = std::to_string(ui->window().size().width); return std::string(); }   // the window's real size in physical pixels (drive fixes 1)
            if (what == "physh") { out = std::to_string(ui->window().size().height); return std::string(); }
            if (what == "maximised") { out = ui->window().is_maximized() ? "1" : "0"; return std::string(); }
            if (what == "minimised") { out = ui->window().is_minimized() ? "1" : "0"; return std::string(); }
            if (what == "gainhint") { out = std::string(ui->get_gain_hint()); return std::string(); }   // user bug A: the words beside the gain slider
            if (what == "gainenabled") { out = ui->get_gain_enabled() ? "1" : "0"; return std::string(); }
            if (what == "x") { out = std::to_string(ui->window().position().x); return std::string(); }   // user bug C: where the window is, and what the start-time fit did
            if (what == "y") { out = std::to_string(ui->window().position().y); return std::string(); }
            if (what == "startmax") { out = startMaximised ? "1" : "0"; return std::string(); }
            if (what == "outside" || what == "controls") {   // user bug C3: how many controls with an accessible label are laid out partly or wholly outside the window's own box (and how many there are)
                int all = 0, outside = 0;
                const float ww = ui->get_win_w(), wh = ui->get_win_h();
                slint::testing::ElementHandle::visit_elements(ui, [&](const slint::testing::ElementHandle& e) {
                    const auto label = e.accessible_label();
                    if (!label.has_value() || label->empty()) { return; }
                    ++all;
                    const auto pos = e.absolute_position();
                    const auto size = e.size();
                    if (pos.x < -0.5f || pos.y < -0.5f || pos.x + size.width > ww + 0.5f || pos.y + size.height > wh + 0.5f) { ++outside; }
                });
                out = std::to_string(what == "outside" ? outside : all);
                return std::string();
            }
            if (what == "minw") { out = fmt("%.0f", static_cast<double>(winMinW)); return std::string(); }
            if (what == "minh") { out = fmt("%.0f", static_cast<double>(winMinH)); return std::string(); }
            if (what == "bg") { out = hex(ui->global<Theme>().get_bg()); return std::string(); }
            if (what == "accent") { out = hex(ui->global<Theme>().get_accent()); return std::string(); }
            if (what == "face") { out = face == Face::Nixie ? "nixie" : face == Face::Drum ? "neon" : "plain"; return std::string(); }
            return "look.scale|width|height|physw|physh|maximised|minimised|x|y|startmax|outside|controls|minw|minh|gainhint|gainenabled|bg|accent|face, not " + name;
        }
        if (name == "tunedHz") { out = fmt("%.6f", state.tunedHz); return std::string(); }
        if (name == "centreHz") { out = fmt("%.6f", state.centreHz); return std::string(); }
        if (name == "vfoOffsetHz") { out = fmt("%.6f", state.vfoOffsetHz); return std::string(); }
        if (name == "sampleRateHz") { out = fmt("%.6f", state.sampleRateHz); return std::string(); }
        if (name == "channelRateHz") { out = fmt("%.6f", state.channelRateHz); return std::string(); }
        if (name == "bandwidthHz") { out = fmt("%.6f", state.bandwidthHz); return std::string(); }
        if (name == "setup.autoChecked") { out = signalBank.autoSetupStarted() ? "1" : "0"; return std::string(); }
        if (name == "setup.sheet") { out = ui->get_radio_setup().shown ? "1" : "0"; return std::string(); }   // is the Radio setup page up
        if (name == "squelchDb") { out = fmt("%.6f", state.squelchDb); return std::string(); }
        if (name == "volume") { out = fmt("%.6f", state.volume); return std::string(); }
        if (name == "dbMin") { out = fmt("%.6f", state.dbMin); return std::string(); }
        if (name == "dbMax") { out = fmt("%.6f", state.dbMax); return std::string(); }
        if (name == "nrStrength") { out = fmt("%.6f", state.nrStrength); return std::string(); }
        if (name == "notchHz") { out = fmt("%.6f", state.notchHz); return std::string(); }
        // AGC choice and noise blanker (lane C): the selected radio's settings and its two measurements, as the engine publishes them
        if (name == "agcMode") { out = std::to_string(state.agcMode); return std::string(); }
        if (name == "agcFixedGainDb") { out = fmt("%.6f", state.agcFixedGainDb); return std::string(); }
        if (name == "agcGainDb") { out = fmt("%.6f", state.agcGainDb); return std::string(); }
        if (name == "nbEnabled") { out = std::to_string(state.nbEnabled); return std::string(); }
        if (name == "nbThresholdDb") { out = fmt("%.6f", state.nbThresholdDb); return std::string(); }
        if (name == "nbBlankedPct") { out = fmt("%.6f", state.nbBlankedPct); return std::string(); }
        if (name == "txFrequencyHz") { out = fmt("%.6f", state.txFrequencyHz); return std::string(); }
        if (name == "demodMode") { out = std::to_string(state.demodMode); return std::string(); }
        if (name == "mode") { out = modeName(state.demodMode); return std::string(); }
        if (name == "deemphasis") { out = std::to_string(state.deemphasis); return std::string(); }
        if (name == "decodersRunning") { out = std::to_string(state.decodersRunning); return std::string(); }
        if (name == "decodersFitted") { out = std::to_string(state.decodersFitted); return std::string(); }
        if (name == "decoderLinesTotal") { out = std::to_string(state.decoderLinesTotal); return std::string(); }
        if (name == "gainDb") {
            FoxListItem it{}; it.structSize = sizeof(it);
            if (readListFor(api, session, listRadioNow(), FOXAPI_LIST_GAINS, 0, &it) <= 0) { return std::string("no gain stage"); }
            out = fmt("%.6f", it.value[3]); return std::string();
        }
        if (name == "deviceName") { out = state.deviceName; return std::string(); }
        if (name == "sinkName") { out = state.sinkName; return std::string(); }
        if (name == "faultMessage") { out = state.faultMessage; return std::string(); }
        if (name == "audioMutedBy") { out = state.audioMutedBy; return std::string(); }
        if (name == "mutekey.own") { out = ui->get_mute_own() ? "1" : "0"; return std::string(); }
        if (name == "mutekey.tip") { const auto t = ui->get_mute_tip(); out.assign(t.data(), t.size()); return std::string(); }
        // kit.<what>: what the plugin kit holds (the bounded summary's figures, docs 6.49): plugins, tracks, panels, instruments, pictures, lines, mapPages
        if (name == "simple.state") { out = simpleBank->stateLine(); return std::string(); }   // the Simple view: which view, which face, the rail, the stations found
        if (name == "mode.state") { out = modeSwitch.stateLine(); return std::string(); }   // the mode key (0.99.121): the face in front, whether its list is open, the rows
        if (name.rfind("kit.", 0) == 0) {
            const std::string what = name.substr(4);
            std::size_t n = 0;
            if (what == "plugins") { n = kit.lists().rows.size(); }
            else if (what == "tracks") { n = kit.tracks().size(); }
            else if (what == "panels") { n = kit.panels().size(); }
            else if (what == "instruments") { n = kit.instruments().size(); }
            else if (what == "pictures") { n = kit.images().size(); }
            else if (what == "lines") { n = kit.decoderLines().size(); }
            else if (what == "mapPages") { n = kit.mapPages().size(); }
            else if (what == "menus") { out = publisher.simpleMenus() ? "simple" : "expert"; return std::string(); }   // the plugin menus' mode
            else if (what == "list") { out = publisher.menusListLine(); return std::string(); }   // Simple's "Your plugins", row by row ("" in Expert)
            else if (what == "stripText") { out = publisher.stripTextsLine(); return std::string(); }
            else if (what == "strip") { out = publisher.stripsLine(); return std::string(); }   // lane E36: the status strips of the open plugin pages
            else if (what == "paths") { n = kit.paths().size(); }   // E39: the trails (paths) the plugins hold: a map shows a trail for each target that has one
            else if (what == "tuneops") { n = kit.tuneOps(); }   // lane E35: the kit's ops that start, stop or retune (showing a page must add none)
            else if (what == "tilesNote") { out = publisher.tilesNoteLine(); return std::string(); }   // user bug B: the note over a map page while its tiles are missing ("" none); the `kit.` names were a closed list, so the line below never answered
            else { return "kit.plugins|tracks|panels|instruments|pictures|lines|mapPages|tuneops|tilesNote|strip|stripText|menus|list, not " + name; }
            out = std::to_string(n);
            return std::string();
        }
        // globe.<propagation|ft8|goes|solar|satellites|status>: the 3D views' state (globe_publish.hpp stateText, docs 6.65)
        if (name.rfind("globe.", 0) == 0) { out = publisher.globeState(name.substr(6)); return std::string(); }
        // mapj.<what>: screen lane J's state (kit_publish_mapj.cpp mapJState: layers, cells, grid, labels, lines, hidden, units, replay, replaySpeed, replayPos, recorded, filter, conditions, antennaRows, antennaError, skyRows)
        if (name.rfind("mapj.", 0) == 0) { out = publisher.mapJState(name.substr(5)); return std::string(); }
        // scope.<what>: the scope modes' own state (scope_publish.hpp readState: demodOpen, signal, live, audioCount, bins, segments, ..., radarOn, range ...)
        if (name.rfind("scope.", 0) == 0) { return scopeBank.readState(name.substr(6), out); }
        // view3d.<what>: the 3D views' own state (view3d_publish.hpp readState: wf.on, wf.azimuth, wf.elevation, wf.zoom, wf.depth, wf.shading, wf.renders, wf.triangles, wf.pixels ...)
        if (name.rfind("view3d.", 0) == 0) { return view3dBank.readState(name.substr(7), out); }
        // lanec.<what>: screen lane C (lanec_publish.hpp readState)
        if (name == "lanec.logcopies") { out = std::to_string(publisher.copyCount()); return std::string(); }
        if (name == "lanec.logcopy") { out = publisher.lastCopy(); return std::string(); }
        if (name.rfind("lanec.", 0) == 0) { return laneC.readState(name.substr(6), out); }
        if (name == "lk.zoomspan") { out = fmt("%.0f", lastZoomSelected); return std::string(); }
        if (name.rfind("channels.", 0) == 0) { return channelsp ? channelsp->readState(name.substr(9), out) : std::string("no channels control"); }
        if (name.rfind("ll.", 0) == 0) { return laneLp ? laneLp->readState(name.substr(3), out) : std::string("no lane L"); }
        if (name.rfind("netsetup.", 0) == 0) { return netRadioSetup ? netRadioSetup->readState(name.substr(9), out) : std::string("no network radio setup"); }
        if (name.rfind("setup.", 0) == 0) { return setupGuide ? setupGuide->readState(name.substr(6), out) : std::string("no setup walkthrough"); }
        // markers.<shown|rows|error|empty|row.<n>>: the Markers window's model as the host last handed it over (window gaps lane 1; row.<n> = "M<number> <frequency> <noted> | <note>")
        if (name.rfind("markers.", 0) == 0) {
            const auto& mm = toolsBank.models().markers;
            const std::string what = name.substr(8);
            if (what == "shown") { out = mm.shown ? "1" : "0"; return std::string(); }
            if (what == "rows") { out = std::to_string(mm.rows.size()); return std::string(); }
            if (what == "error") { out = mm.error; return std::string(); }
            if (what == "empty") { out = mm.empty_line; return std::string(); }
            if (what == "drop") { const auto t = ui->global<ToolsEvents>().get_markers_drop_text(); out.assign(t.data(), t.size()); return std::string(); }
            if (what.rfind("row.", 0) == 0) {
                const std::size_t i = static_cast<std::size_t>(std::max(1, std::atoi(what.c_str() + 4))) - 1;
                if (i >= mm.rows.size()) { return "no marker row " + what; }
                const auto& r = mm.rows[i];
                out = "M" + std::to_string(r.number) + " " + r.hz_text + " " + r.dropped + " | " + r.note;
                return std::string();
            }
            return "markers.shown|rows|error|empty|drop|row.<n>, not " + name;
        }
        if (name.rfind("mute.", 0) == 0) { return publisher.muteState(name.substr(5), out); }
        if (name == "window.guard.clamps") { out = std::to_string(foxsdr::slintguard::guardClampCount()); return std::string(); }
        if (name.rfind("sysmenu.", 0) == 0) { return sysMenuState ? sysMenuState(name.substr(8), out) : std::string("no system menu"); }
        if (name.rfind("gaps1.", 0) == 0) { return gaps1 ? gaps1->readState(name.substr(6), out) : std::string("no window gaps 1"); }
        if (name.rfind("s2.", 0) == 0) { return laneS2p ? laneS2p->readState(name.substr(3), out) : std::string("no lane S2"); }
        if (name.rfind("s4b.", 0) == 0) { return s4bp ? s4bp->readState(name.substr(4), out) : std::string("no lane S4b"); }
        if (name.rfind("s4.", 0) == 0) { return s4p ? s4p->readState(name.substr(3), out) : std::string("no lane S4"); }
        if (name.rfind("s3.", 0) == 0) { return laneS3p ? laneS3p->readState(name.substr(3), out) : std::string("no lane S3"); }
        if (name.rfind("tour.", 0) == 0) { return tourp ? tourp->readState(name.substr(5), out) : std::string("no tour"); }
        if (name.rfind("lx.", 0) == 0) { return laneXp ? laneXp->readState(name.substr(3), out) : std::string("no lane X"); }
        if (name.rfind("lm.", 0) == 0) { return laneMp ? laneMp->readState(name.substr(3), out) : std::string("no lane M"); }
        if (name == "openask.opened") {
            out = openRecord->read();
            while (!out.empty() && out.back() == '\n') { out.pop_back(); }
            for (char& ch : out) { if (ch == '\n') { ch = ';'; } }
            return std::string();
        }
        if (name == "openask.count" || name == "openask.rows") { return laneMp ? laneMp->readState(name.substr(4), out) : std::string("no lane M"); }
        if (name.rfind("s1.", 0) == 0) { return laneS1p ? laneS1p->readState(name.substr(3), out) : std::string("no lane S1"); }
        if (name.rfind("s5.", 0) == 0) { return s5p ? s5p->readState(name.substr(3), out) : std::string("no lane S5"); }
        if (name.rfind("lk.", 0) == 0) { return laneKp ? laneKp->readState(name.substr(3), out) : std::string("no lane K"); }
        // gaps.<what>: the classic-window gaps (docs/multi-radio-records/slint-gaps.md)
        if (name.rfind("gaps.", 0) == 0) {
            const std::string w = name.substr(5);
            auto& lk = foxsdr::slintgaps::FrequencyLock::instance();
            if (w == "locked") { out = lk.locked(workspace.selectedRadio()) ? "1" : "0"; return std::string(); }
            if (w.rfind("locked.", 0) == 0) { out = lk.locked(std::atoi(w.c_str() + 7)) ? "1" : "0"; return std::string(); }
            if (w == "lockmask") { out = std::to_string(lk.mask()); return std::string(); }
            if (w == "lockrefusals") { out = std::to_string(lk.refusals()); return std::string(); }
            if (w == "savedlock") { out = std::to_string(wsMemory.saved().locked); return std::string(); }
            if (w == "dots") { out = std::to_string(wsMemory.saved().dotStyle); return std::string(); }
            if (w == "editor") { out = std::string(ui->get_editor_text()); return std::string(); }
            if (w == "lockedlabel") { out = std::string(ui->get_converter_text()); return std::string(); }
            if (w == "dropnote") { out = dropNote; return std::string(); }
            if (w == "drops") { out = std::to_string(dropsTaken); return std::string(); }
            if (w == "refuseddrops") { out = std::to_string(dropsRefused); return std::string(); }
            if (w == "sdrplay") { out = signalBank.sdrPlayRestartState(); return std::string(); }
            if (w == "sdrplaycalls") { out = std::to_string(signalBank.sdrPlayRestartCalls()); return std::string(); }
            if (w == "help") { out = std::to_string(helpOpened); return std::string(); }
            if (w == "diagcopies") { out = std::to_string(systemBank.diagCopies()); return std::string(); }
            if (w == "diagstatus") { out = systemBank.bundleStatus(); return std::string(); }
            if (w == "hc") { out = wsMemory.saved().highContrast ? "1" : "0"; return std::string(); }
            if (w == "winhc") { out = winHc ? "1" : "0"; return std::string(); }
            if (w == "meterstyles") { out = duties.interfaceHalf().meterStyleRate + "," + duties.interfaceHalf().meterStyleVolume; return std::string(); }
            if (w == "ribbonsize") { out = std::to_string(ui->get_ribbon_size()); return std::string(); }   // the band plan ribbon's tier now drawn: 1 small, 2 medium, 3 large
            if (w == "ribboncolour") {   // the first band of the last ribbon built: its colour as #rrggbbaa, "none" when no band was in view
                if (!haveRibbon) { out = "none"; return std::string(); }
                char b[16]; std::snprintf(b, sizeof(b), "#%08x", lastRibbonRgba); out = b;
                return std::string();
            }
            if (w == "ledger") { out = systemBank.ledgerOn() ? "1" : "0"; return std::string(); }   // window-gaps-2: the pointer ledger's tick
            if (w == "ledgerline") { out = std::string(ui->global<PointerLedger>().get_line()); return std::string(); }   // what the strip SHOWS (drive fixes 3, item 6: the host-side copy was cleared and the strip kept its line)
            if (w == "probestarts") { out = std::to_string(systemBank.sdrPlayDiag().startsCalled()); return std::string(); }   // the SDRplay diagnostic's stand-in child was started this many times
            if (w == "probebias") { out = systemBank.sdrPlayDiag().lastStartedWithBias() ? "1" : "0"; return std::string(); }
            if (w == "proberunning") { out = systemBank.sdrPlayDiag().running() ? "1" : "0"; return std::string(); }
            if (w == "probereport") { out = systemBank.sdrPlayDiag().report(); return std::string(); }
            if (w == "skin") { out = skinNow; return std::string(); }
            if (w == "counterscale") { out = std::to_string(askedCounter); return std::string(); }
            if (w == "counterfit") { out = std::to_string(static_cast<int>(ui->global<Theme>().get_counter_scale() * 100.0f + 0.5f)); return std::string(); }   // the scale DRAWN, in per cent: the asked one less what the strip cannot hold
            if (w == "readingscale") { out = std::to_string(static_cast<int>(ui->global<Theme>().get_reading_scale() * 10.0f + 0.5f)); return std::string(); }
            if (w == "nudges") { out = showNudges ? "1" : "0"; return std::string(); }
            if (w == "clip") { out = fakeClip; return std::string(); }
            if (w == "savenote") { out = publisher.lastSaveNote(); return std::string(); }
            if (w == "helpurl") { out = helpUrlOverride; return std::string(); }
            if (w == "dropinstalled") { out = dropInstalled ? "1" : "0"; return std::string(); }
            if (w == "droprefusedatdrag") { out = std::to_string(dropEventsRefused); return std::string(); }
            return "gaps.locked|locked.<n>|lockmask|lockrefusals|savedlock|dots|editor|lockedlabel|dropnote|drops|refuseddrops|droprefusedatdrag|sdrplay|sdrplaycalls|help, not " + name;
        }
        // workspace.<what>: the radio workspace's own state (docs/multi-radio-records/screen-s3.md): layout (chosen), shown, page, pages, selected (1-based), radios, cells (the shown cells' radio numbers, 0 = empty),
        // ticks.<n> (how many ticks radio n's pictures were read), tuned.<n> / running.<n> (the host's last read of radio n), pic.<n> (its trace picture, WxH), cell (one pane's size, WxH), fell (1 = the small-window notice)
        if (name.rfind("workspace.", 0) == 0) {
            const std::string what = name.substr(10);
            const int winW = static_cast<int>(ui->get_win_w()), winH = static_cast<int>(ui->get_win_h());
            const auto slotOf = [&](const std::string& tail) { return std::clamp(std::atoi(tail.c_str()) - 1, 0, kMaxRadios - 1); };
            if (what == "layout") { out = std::to_string(workspace.layout()); }
            else if (what == "shown") { out = std::to_string(workspace.shownLayout(winW, winH)); }
            else if (what == "page") { out = std::to_string(workspace.page()); }
            else if (what == "pages") { out = std::to_string(workspace.pageCount()); }
            else if (what == "selected") { out = std::to_string(workspace.selectedRadio()); }
            else if (what == "radios") { out = std::to_string(workspace.radioCount()); }
            else if (what == "fell") { out = workspace.fellBack(winW, winH) ? "1" : "0"; }
            else if (what == "cells") {
                out.clear();
                for (const PaneCell& c : workspace.cells(winW, winH)) { if (!out.empty()) { out += ","; } out += std::to_string(c.occupied ? c.slot + 1 : 0); }
            }
            else if (what.rfind("ticks.", 0) == 0) { out = std::to_string(paneTicks[static_cast<std::size_t>(slotOf(what.substr(6)))]); }
            else if (what.rfind("tuned.", 0) == 0) { out = fmt("%.0f", radios.at(slotOf(what.substr(6))).state.tunedHz); }
            else if (what.rfind("running.", 0) == 0) { out = (radios.at(slotOf(what.substr(8))).state.flags & FOXAPI_RX_RUNNING) ? "1" : "0"; }
            else if (what.rfind("pic.", 0) == 0) { const auto& sz = radios.at(slotOf(what.substr(4))).wells.size; out = std::to_string(sz.traceW) + "x" + std::to_string(sz.traceH); }
            // peakoff.<n>: where the highest bin of radio n's last spectrum frame is, in Hz from that frame's centre (a test radio's tone, docs/multi-radio-records/screen-s4.md); peakdb.<n> its level;
            // frames.<n> how many frames radio n's pane has had
            else if (what.rfind("peakoff.", 0) == 0 || what.rfind("peakdb.", 0) == 0) {
                const bool off = what[4] == 'o';
                const RadioView& rv = radios.at(slotOf(what.substr(off ? 8 : 7)));
                if (rv.frame.empty() || !(rv.lastInfo.spanHz > 0)) { return std::string("radio ") + what.substr(off ? 8 : 7) + " has no spectrum frame yet"; }
                std::size_t best = 0;
                for (std::size_t i = 1; i < rv.frame.size(); ++i) { if (rv.frame[i] > rv.frame[best]) { best = i; } }
                out = off ? fmt("%.0f", (static_cast<double>(best) + 0.5) / static_cast<double>(rv.frame.size()) * rv.lastInfo.spanHz - rv.lastInfo.spanHz / 2.0) : fmt("%.1f", static_cast<double>(rv.frame[best]));
            }
            // STAGE S4 (docs/multi-radio-records/screen-s4.md): master.<n> the radio's MASTER lamp (0 dark, 1 green, 2 red), audio.<n> its route word, mute.<n> / vol.<n> / agc.<n> / nb.<n> its own
            // state as the deck last read it (the radio's, never the selected radio's), solo (the host's record, 0 = nobody), chips (the radios the status bar has a chip for), free (slots that
            // can still be added), choices (the card's devices), addnote (the engine's refusal as it worded it), removeask (the radio a question waits on), open (the sheet is up)
            // r.<n>.<field>: radio n's OWN state as the deck last read it, on screen or not (running, tuned, centre, mode, volume, muted, agc, agcfixed, nb, nbthreshold, device, rate); an error when
            // radio n is not open
            else if (what.rfind("r.", 0) == 0) {
                const std::size_t dot = what.find('.', 2);
                if (dot == std::string::npos) { return std::string("workspace.r.<n>.<field>, not ") + name; }
                const int s = slotOf(what.substr(2, dot - 2));
                if (!workspace.occupied(s)) { return "radio " + std::to_string(s + 1) + " is not open"; }
                const std::string field = what.substr(dot + 1);
                const FoxReceiverState& st = deckStates[static_cast<std::size_t>(s)];
                if (field == "running") { out = (st.flags & FOXAPI_RX_RUNNING) ? "1" : "0"; }
                else if (field == "tuned") { out = fmt("%.0f", st.tunedHz); }
                else if (field == "centre") { out = fmt("%.0f", st.centreHz); }
                else if (field == "mode") { out = modeName(st.demodMode); }
                else if (field == "volume") { out = fmt("%.2f", st.volume); }
                else if (field == "muted") { out = (st.flags & FOXAPI_RX_MUTED) ? "1" : "0"; }
                else if (field == "agc") { out = std::to_string(st.agcMode); }
                else if (field == "agcfixed") { out = fmt("%.1f", st.agcFixedGainDb); }
                else if (field == "nb") { out = std::to_string(st.nbEnabled); }
                else if (field == "nbthreshold") { out = fmt("%.1f", st.nbThresholdDb); }
                else if (field == "device") { out = st.deviceName; }
                else if (field == "rate") { out = fmt("%.0f", st.sampleRateHz); }
                // SCREEN STAGE S6: what radio n's pane says about its device and what the engine lists for THIS radio (read_radio_list by number, whatever the selection is)
                else if (field == "decoder") { out = radioDecoder[static_cast<std::size_t>(s)]; }
                else if (field == "notice") { out = paneNotice(radioFacts[static_cast<std::size_t>(s)].refusal, restoreText, s + 1, cascade::core::plainerr::plainSourceLine(radioFacts[static_cast<std::size_t>(s)].note)); }
                else if (field == "gains" || field == "rates" || field == "antennas" || field == "gainstage" || field == "ratenames" || field == "antennanames") {
                    const std::uint32_t list = (field == "gains" || field == "gainstage") ? FOXAPI_LIST_GAINS : (field == "rates" || field == "ratenames") ? FOXAPI_LIST_SAMPLE_RATES : FOXAPI_LIST_ANTENNAS;
                    int n = 0;
                    std::string joined;
                    for (std::uint32_t i = 0; i < 64; ++i) {
                        FoxListItem it{}; it.structSize = sizeof(it);
                        if (readListFor(api, session, static_cast<std::uint32_t>(s) + 1u, list, i, &it) <= static_cast<int32_t>(i)) { break; }
                        ++n;
                        if (field == "gainstage" && joined.empty()) { joined = it.name; }
                        if (field == "ratenames") { joined += (joined.empty() ? "" : " | ") + fmt("%.0f", it.value[0]); }
                        if (field == "antennanames") { joined += (joined.empty() ? "" : " | ") + std::string(it.name); }
                    }
                    out = (field == "gainstage" || field == "ratenames" || field == "antennanames") ? joined : std::to_string(n);
                }
                else { return "workspace.r.<n>.running|tuned|centre|mode|volume|muted|agc|agcfixed|nb|nbthreshold|device|rate|decoder|notice|gains|gainstage|rates|ratenames|antennas|antennanames, not " + name; }
            }
            // plugin.<file prefix>.radio / .picker: the radio a decoder plugin runs on (fact.plugin.<file>.radio as the kit read it) and the Runs-on picker's model for it ("<current>/<keys>", "" when not drawn)
            else if (what.rfind("plugin.", 0) == 0) {
                const std::size_t dot = what.rfind('.');
                const std::string prefix = what.substr(7, dot - 7), field = what.substr(dot + 1);
                const foxsdr::slintkit::PluginRow* row = nullptr;
                for (const auto& r : kit.lists().rows) { if (r.file.rfind(prefix + "-", 0) == 0) { row = &r; break; } }
                if (row == nullptr) { return "no plugin file starting " + prefix; }
                if (field == "radio") { out = std::to_string(row->radio); }
                else if (field == "picker") { const auto m = foxsdr::slintkit::runsOnFor(*row, workspace.mask()); out = m.shown() ? std::to_string(m.current) + "/" + std::to_string(m.keys.size()) : std::string(); }
                else if (field == "stopped") { out = row->stopped ? "1" : "0"; }
                else { return "workspace.plugin.<prefix>.radio|picker|stopped, not " + name; }
            }
            else if (what.rfind("master.", 0) == 0) {
                const int s = slotOf(what.substr(7));
                out = std::to_string(static_cast<int>(masterStateOf(radioFacts[static_cast<std::size_t>(s)], deckStates[static_cast<std::size_t>(s)])));
            }
            else if (what.rfind("audio.", 0) == 0) { out = radioFacts[static_cast<std::size_t>(slotOf(what.substr(6)))].audio; }
            else if (what.rfind("mute.", 0) == 0) { out = (deckStates[static_cast<std::size_t>(slotOf(what.substr(5)))].flags & FOXAPI_RX_MUTED) ? "1" : "0"; }
            else if (what.rfind("vol.", 0) == 0) { out = fmt("%.2f", deckStates[static_cast<std::size_t>(slotOf(what.substr(4)))].volume); }
            else if (what.rfind("agc.", 0) == 0) { out = std::to_string(deckStates[static_cast<std::size_t>(slotOf(what.substr(4)))].agcMode); }
            else if (what.rfind("nb.", 0) == 0) { out = std::to_string(deckStates[static_cast<std::size_t>(slotOf(what.substr(3)))].nbEnabled); }
            else if (what == "tickms" || what == "tickp95" || what == "tickn") {
                std::vector<double> v(tickMs.begin(), tickMs.end());
                if (v.size() < 10) { return std::string("fewer than ten ticks timed yet"); }
                std::sort(v.begin(), v.end());
                double sum = 0; for (const double x : v) { sum += x; }
                out = what == "tickn" ? std::to_string(v.size()) : what == "tickms" ? fmt("%.2f", sum / static_cast<double>(v.size())) : fmt("%.2f", v[static_cast<std::size_t>(static_cast<double>(v.size() - 1) * 0.95)]);
            }
            // STAGE S5: link (Link tuning is on, 0/1), linked (the radios in the group), link.<n> (0 left out or Link off, 1 linked, 2 could not follow), intended.<n> (the frequency the group wants of radio n, Hz),
            // together (what the last Start together measured, a bounded run), saved (the saved layout's text as the screen holds it), savedview (the interface half's whole setting text, as it would be written)
            else if (what == "link") { out = linkGroup.on() ? "1" : "0"; }
            else if (what == "linked") { out.clear(); for (int s = 0; s < kMaxRadios; ++s) { if (linkGroup.linked(s, workspace.mask())) { if (!out.empty()) { out += ","; } out += std::to_string(s + 1); } } }
            else if (what.rfind("link.", 0) == 0) { out = std::to_string(static_cast<int>(linkGroup.stateOf(slotOf(what.substr(5)), workspace.mask()))); }
            else if (what.rfind("intended.", 0) == 0) { out = fmt("%.0f", linkGroup.intendedHz(slotOf(what.substr(9)))); }
            else if (what == "pagekeys") { const auto pl = ui->global<WorkspaceModel>().get_page_labels(); out = std::to_string(pl ? pl->row_count() : 0); }   // (no model has been set until the first page key is offered)   // the page keys the bar has (0 where One is shown)
            else if (what == "together") { out = togetherNote; }
            else if (what == "togetherms") {   // the engine-clock spread of the first frames of the last Start together, in ms ("" until one has been measured)
                const std::size_t at = togetherNote.find("engineSpreadMs=");
                if (at == std::string::npos) { return std::string("no start together has been measured yet"); }
                out = std::to_string(std::atoll(togetherNote.c_str() + at + 15));
            }
            else if (what.rfind("split.", 0) == 0) {   // a radio's splitter share as the pane's model holds it, in percent
                const auto sp = ui->global<WorkspaceModel>().get_splits();
                const std::size_t i = static_cast<std::size_t>(slotOf(what.substr(6)));
                out = std::to_string(static_cast<int>(std::lround(static_cast<double>(sp && i < sp->row_count() ? sp->row_data(i).value_or(kPaneSplitDefault) : kPaneSplitDefault) * 100.0)));
            }
            else if (what == "saved") { out = workspaceBody(wsMemory.saved()); }
            else if (what == "savedview") { out = duties.interfaceHalf().view3d; }
            else if (what == "solo") { out = std::to_string(soloRadio); }
            else if (what == "chips") { out.clear(); for (const int r : chipRadios) { if (!out.empty()) { out += ","; } out += std::to_string(r); } }
            else if (what == "free") { out = std::to_string(kMaxRadios - workspace.radioCount()); }
            else if (what == "choices") { out = std::to_string(ui->global<WorkspaceModel>().get_add_choices()->row_count()); }
            else if (what == "addnote") { out = addNote; }
            else if (what == "lastadd") { out = lastAddAnswer; }
            else if (what == "removeask") { out = std::to_string(removeConfirm); }
            else if (what == "open") { out = addOpen ? "1" : "0"; }
            else if (what == "cell") { const auto& wm = ui->global<WorkspaceModel>(); out = fmt("%.0f", static_cast<double>(wm.get_cell_w())) + "x" + fmt("%.0f", static_cast<double>(wm.get_cell_h())); }
            else { return "workspace.layout|shown|page|pages|selected|radios|fell|cells|ticks.<n>|tuned.<n>|running.<n>|pic.<n>|peakoff.<n>|peakdb.<n>|master.<n>|audio.<n>|mute.<n>|vol.<n>|agc.<n>|nb.<n>|solo|chips|free|choices|addnote|removeask|open|cell, not " + name; }
            return std::string();
        }
        if (name == "bank") { out = std::to_string(ui->get_bank_index()); return std::string(); }
        if (name == "view") { out = std::to_string(ui->get_view_index()); return std::string(); }
        if (name == "pages") { out = publisher.pagesLine(); return std::string(); }
        if (name == "front") { out = publisher.frontLine(); return std::string(); }               // lane E35: what is in front
        if (name == "strip") { out = publisher.stripLine(); return std::string(); }               // lane E35: the front page's strip of its plugin's lines
        if (name == "mapnote") { out = publisher.mapNoteLine(); return std::string(); }             // lane E35: the DECODE bank's sentence about why it has no map
        if (name == "outputfilter") { out = publisher.outputFilterLine(); return std::string(); }   // lane E35: the plugin the Decoder output is filtered to
        if (name == "tick") { out = std::to_string(bounded.ticks() + 1); return std::string(); }
        return "no state named " + name;
    };
    readStateOf = readState;
    // The drive script's `radio add|remove` (input_script.hpp; a bounded run only): a GENERATOR radio opened or removed through the engine's real RADIO_ADD / RADIO_REMOVE, started running.
    const foxsdr::slintdrive::RadioHook radioHook = [&](const std::string& what, int n, double toneHz, double hz2) -> std::string {
        if (what == "range") {   // `radio range <n> <lo> <hi>`: a made-up tuning range for Link tuning (0 0 takes it away)
            if (n < 1 || n > kMaxRadios) { return "radio range takes a radio from 1 to 8"; }
            LinkRange& lr = testRanges[static_cast<std::size_t>(n - 1)];
            lr.known = hz2 > 0.0;
            lr.loHz = toneHz;
            lr.hiHz = hz2;
            return std::string();
        }
        if (what == "menu") { ui->invoke_menu_activated(static_cast<int>(toneHz)); return std::string(); }   // lane B, TEST ONLY: a pick of a right-click menu's item
        if (what == "menuslider") { ui->invoke_menu_slider_changed(static_cast<int>(toneHz), static_cast<float>(hz2)); return std::string(); }
        if (what == "menuhz") { menuHz = toneHz; return std::string(); }
        if (what == "zoomsel") { ui->global<SpectrumEvents>().invoke_zoom_selected(0, static_cast<float>(toneHz), static_cast<float>(hz2)); return std::string(); }   // lane K, TEST ONLY: a dragged selection from plot fraction `toneHz` to `hz2` (the scripted drag starts on a control, not on the plot)
        if (what == "pinch") { ui->global<SpectrumEvents>().invoke_pinch(0, static_cast<float>(toneHz), static_cast<float>(hz2)); return std::string(); }   // TEST ONLY: a pinch of factor `toneHz` about the plot fraction `hz2`
        if (what == "tune" || what == "mode" || what == "bw") {   // setup of a radio a script added: the ordinary op, aimed at that radio
            FoxCommand c = op(what == "tune" ? FOXAPI_OP_SET_FREQUENCY : what == "mode" ? FOXAPI_OP_SET_MODE : FOXAPI_OP_SET_BANDWIDTH);
            if (what == "mode") { c.ival[0] = static_cast<std::int64_t>(toneHz); } else { c.num[0] = toneHz; }
            submit(c, static_cast<std::uint32_t>(n));
            return std::string();
        }
        FoxCommand c = op(what == "add" ? FOXAPI_OP_RADIO_ADD : FOXAPI_OP_RADIO_REMOVE);
        c.ival[0] = n;
        if (what == "add") { c.ival[1] = 1; std::snprintf(c.text, sizeof(c.text), "generator"); c.num[0] = toneHz; }
        submit(c);
        return std::string();
    };
    // `radio addsrc <n> <id>`: RADIO_ADD with a source id (a file, an rtl_tcp or Pluto address, the sound card, a scanned device), started running; the engine's answer is kept in `workspace.lastadd`.
    const foxsdr::slintdrive::RadioSourceHook radioSourceHook = [&](int n, const std::string& source) -> std::string {
        FoxCommand c = op(FOXAPI_OP_RADIO_ADD);
        c.ival[0] = n; c.ival[1] = 1;
        std::snprintf(c.text, sizeof(c.text), "%s", source.c_str());
        submit(c);
        return std::string();
    };
    std::unique_ptr<foxsdr::slintdrive::SlintDriveTarget<MainWindow>> driveTarget;
    std::unique_ptr<foxsdr::slintdrive::Driver> drive;
    bool scriptRefused = false;
    if (const char* scriptPath = std::getenv("FOXSDR_INPUT_SCRIPT"); scriptPath != nullptr && scriptPath[0] != '\0' && bounded.bounded()) {
        std::string text;
        if (std::FILE* f = std::fopen(scriptPath, "rb")) {
            char buf[4096]; std::size_t n;
            while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) { text.append(buf, n); }
            std::fclose(f);
        } else {
            std::fprintf(stderr, "foxsdr-slint: input script: cannot read %s\n", scriptPath);
            scriptRefused = true;
        }
        if (!scriptRefused) {
            foxsdr::slintdrive::Script script = foxsdr::slintdrive::parseInputScript(text);
            for (const auto& e : script.errors) { std::fprintf(stderr, "foxsdr-slint: input script: %s\n", e.c_str()); }
            if (!script.errors.empty()) {
                std::fprintf(stderr, "foxsdr-slint: input script refused: %zu bad line(s) in %s\n", script.errors.size(), scriptPath);
                scriptRefused = true;
            } else {
                const bool hasShot = std::any_of(script.steps.begin(), script.steps.end(), [](const foxsdr::slintdrive::Step& s) { return s.verb == foxsdr::slintdrive::Verb::Shot; });
                if (const std::string warn = tallShotWarning(std::getenv("FOXSDR_SLINT_SIZE"), hasShot); !warn.empty()) { std::fprintf(stderr, "foxsdr-slint: input script: %s\n", warn.c_str()); }
                std::fprintf(stderr, "foxsdr-slint: input script: %zu steps from %s\n", script.steps.size(), scriptPath);
                driveTarget = std::make_unique<foxsdr::slintdrive::SlintDriveTarget<MainWindow>>(ui, readState, screenshotTo, radioHook, radioSourceHook);
                drive = std::make_unique<foxsdr::slintdrive::Driver>(std::move(script), *driveTarget);
            }
        }
    }
    const auto driveSay = [](const std::string& line) { std::fprintf(stderr, "foxsdr-slint: %s\n", line.c_str()); };

    // THE TICK = THE FRAME: the screen's reads, then the housekeeping (the sentinel's beat, the senders, the sweep, the update check), then the
    // update card if the duties changed it, then the bounded run's count. `--frames N` is N ticks and exit 0 (BoundedRun); a real session never
    // ends itself.
    std::optional<slint::PhysicalSize> wantedSize;   // FOXSDR_SLINT_SIZE, below
    // THE FRAME METER (frame_meter.hpp; B8): FOXSDR_SLINT_FRAME_LOG=1 in a bounded run measures the host's own 33 ms tick and, where the renderer allows it, each frame it finishes
    std::unique_ptr<foxsdr::slinthost::FrameMeter> frameMeter;
    if (std::getenv("FOXSDR_SLINT_FRAME_LOG") != nullptr && bounded.bounded()) {
        frameMeter = std::make_unique<foxsdr::slinthost::FrameMeter>();
        frameMeter->begin();
        { const char* mode = std::getenv("FOXSDR_SLINT_FRAME_LOG"); frameMeter->setSnapshots(mode != nullptr && std::string(mode) == "2"); }   // 2 = also time a full render every fifth tick
    }
    // USER BUG C: THE WINDOW FITS ITSELF AT START, always (it did so only when the interface size CHANGED, so with Interface size "Auto" a 1600 x 900 logical window opened as it was on any
    // screen, partly off it on a small one). Size = the wanted size or the monitor's work area, whichever is smaller; place = fully inside that work area; a work area under the smallest window
    // maximises the window and lowers the minimum for the session (look_logic.hpp fitStartWindow). It waits (a few ticks) for the system window, which names the monitor and the scale; a bounded
    // run that asks for an explicit size (FOXSDR_SLINT_SIZE) keeps it. FOXSDR_SLINT_WORK_AREA is the bounded run's seam for the monitor's work area.
    bool startFitDone = false;
    bool startFitOver = false;                 // the hold is over: the fit never touches the window again in this session (the user has it, or the hold ran out)
    float startFitScale = 0.0f;                // the scale the fit was made at: a scale that moves after it (a pinned interface size) is applyLook's, not ours to undo
    foxsdr::slintlook::StartFit startFit;
    foxsdr::slintlook::StartHold startHold;    // C1 + C2 (review 2026-11-23): what the window was before the fit, and what the user does to it while the fit is held
    // TEST SEAM (bounded run only): FOXSDR_SLINT_USER_ACT=<tick>:<move|resize|minimise> does at that tick what the user does with the window (a title drag, an edge drag, the minimise key), through the same calls.
    long userActTick = -1;
    std::string userActKind;
    if (const char* ua = std::getenv("FOXSDR_SLINT_USER_ACT"); ua != nullptr && bounded.bounded()) {
        char kind[16] = {0};
        long t = -1;
        if (std::sscanf(ua, "%ld:%15s", &t, kind) == 2 && t >= 1) { userActTick = t; userActKind = kind; }
    }
    const auto holdLook = [&]() {
        foxsdr::slintlook::HoldLook l;
        const auto sz = ui->window().size();
        const auto at = ui->window().position();
        l.w = sz.width; l.h = sz.height; l.x = at.x; l.y = at.y;
        l.maximised = ui->window().is_maximized();
        l.minimised = ui->window().is_minimized();
        return l;
    };
    const auto fitAtStart = [&](bool force) {
        if (startFitOver) { return; }
        if (!startFitDone) {
            if (wantedSize.has_value()) { startFitDone = true; startFitOver = true; return; }
            if (!force && foxsdr::slintgaps::findMainWindow() == nullptr) { return; }
            // USER BUG C3: Auto lowered to fit the screen - the look dispatches that scale on this very tick (applyLook, after this); the fit waits for it and is then made at the scale the window will keep
            { const foxsdr::slintlook::ScalePlan p = planNow(duties.interfaceHalf().interfaceScale, ui->window().scale_factor()); if (p.lowered && p.change && !force) { return; } }
            startFitDone = true;
            foxsdr::slintlook::WorkRect work;
            if (!workRectNow(work)) { std::fprintf(stderr, "foxsdr-slint: window fit: the monitor's work area is not known - the window stays as the system placed it\n"); startFitOver = true; return; }
            const auto pos = ui->window().position();
            startFitScale = ui->window().scale_factor();
            startFit = foxsdr::slintlook::fitStartWindow(ui->get_win_w(), ui->get_win_h(), kMinWindowW, kMinWindowH, startFitScale, work, pos.x, pos.y);
            startHold.begin(holdLook(), startFit);
            // a window that starts minimised or maximised (a shortcut set to "Run: Minimized" / "Maximized") is left exactly as it is: no fit, no lowered minimum
            if (startHold.look(holdLook(), nowMs()).kind == foxsdr::slintlook::HoldAction::Kind::User) {
                std::fprintf(stderr, "foxsdr-slint: window fit: the window starts %s - it is left as it is\n", ui->window().is_minimized() ? "minimised" : "maximised");
                startFitOver = true;
                return;
            }
            startHold.begin(holdLook(), startFit);   // (the look above only asked; the hold's own count starts here)
            winMinW = startFit.minW;
            winMinH = startFit.minH;
            startMaximised = startFit.maximise;
            std::fprintf(stderr, "foxsdr-slint: window fit: work area %dx%d at %d,%d, scale %.2f -> window %ux%u at %d,%d%s, smallest window %.0fx%.0f\n", work.right - work.left, work.bottom - work.top, work.left, work.top,
                         static_cast<double>(startFitScale), startFit.w, startFit.h, startFit.x, startFit.y, startFit.maximise ? " (maximised: the screen is smaller than the smallest window)" : "",
                         static_cast<double>(startFit.minW), static_cast<double>(startFit.minH));
        }
        if (ui->window().scale_factor() != startFitScale) { startFitOver = true; return; }   // the interface size's own change (applyLook) is not ours to undo
        if (windowUserTouched) {   // the user's own call (title drag, edge drag, maximise / minimise): the window is theirs
            startFitOver = true;
            std::fprintf(stderr, "foxsdr-slint: window fit: the window was moved, sized, maximised or minimised by the user - the fit lets go of it\n");
            return;
        }
        const foxsdr::slintlook::HoldAction act = startHold.look(holdLook(), nowMs());
        if (act.kind != foxsdr::slintlook::HoldAction::Kind::Reassert) {
            startFitOver = true;
            if (act.kind == foxsdr::slintlook::HoldAction::Kind::User) { std::fprintf(stderr, "foxsdr-slint: window fit: the window was moved, sized, maximised or minimised by the user - the fit lets go of it\n"); }
            return;
        }
        // size and place FIRST, the maximise after: a later Restore then gives the window that fits the screen, not the oversized one the system opened (review C1)
        if (act.setSize) { ui->window().set_size(slint::PhysicalSize({startFit.w, startFit.h})); sizeMirror.asked(startFit.w, startFit.h); }
        if (act.setPlace) { ui->window().set_position(slint::PhysicalPosition({startFit.x, startFit.y})); }
        if (act.setMaximised && !ui->window().is_maximized()) { ui->window().set_maximized(true); }
    };
    // THE WINDOW HAS STARTED (first_frame_guard.hpp): said once, when the event loop has kept running long enough past the first frames
    std::chrono::steady_clock::time_point loopBegan{};
    long loopTicks = 0;
    bool startSaid = false;
    // NOT A slint::Timer (host_tick.hpp): the body publishes, publishing destroys rows, and a row destroyed inside Slint's timer pass still has its own expired timer called.
    foxsdr::slinthost::HostTick tick;
    // THIS THREAD UNDER THE FREEZE WATCHDOG (window_watch.hpp), with the classic window's rules: started just before the loop, fed by the tick below.
    foxsdr::slintwatch::WindowWatch watch;
    void* watchedWindow = nullptr;
    // --diag-stall <ms> (process_boot.cpp): the window thread is held that long at its 60th tick, as the classic window holds its frame loop - the one way to see that a freeze of this thread is recorded
    int diagStallMs = boot.diagStallMs;
    long tickCount = 0;
    tick.start(std::chrono::milliseconds(33), [&] {
        // THE HEARTBEAT, first: what follows is what a freeze report is about.
        if (watchedWindow == nullptr || tickCount % 30 == 0) {
            if (void* now = foxsdr::slintgaps::findMainWindow()) { watchedWindow = now; }
        }
        watch.tick(watchedWindow);
        if (++tickCount == 60 && diagStallMs > 0) {
            std::fprintf(stderr, "foxsdr-slint: --diag-stall wedging the window thread for %d ms\n", diagStallMs);
            std::this_thread::sleep_for(std::chrono::milliseconds(diagStallMs));
            watch.watchdog().heartbeat(false);   // as the classic window: the held time is not also counted as a frame gap
        }
        if (!startSaid && foxsdr::slintguard::windowHasStarted(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - loopBegan).count(), ++loopTicks)) {
            windowStart.started();
            startSaid = true;
            if (bounded.bounded()) { std::fprintf(stderr, "foxsdr-slint: the window has started\n"); }
        }
        const auto meterBegan = frameMeter ? frameMeter->tickStart() : foxsdr::slinthost::FrameMeter::Clock::time_point{};
        if (userActTick > 0 && bounded.ticks() + 1 == userActTick) {   // the test seam above: what the user does with the window, through the calls the title bar and the edges make
            if (userActKind == "move") { ui->invoke_title_drag(60.0f, 40.0f); }
            else if (userActKind == "resize") { windowUserTouched = true; const auto sz = ui->window().size(); const std::uint32_t nw = sz.width > 300 ? sz.width - 120 : sz.width, nh = sz.height > 300 ? sz.height - 80 : sz.height; ui->window().set_size(slint::PhysicalSize({nw, nh})); sizeMirror.asked(nw, nh); }
            else if (userActKind == "minimise") { ui->invoke_minimise_clicked(); }
            std::fprintf(stderr, "foxsdr-slint: bounded run: the user's %s at tick %ld\n", userActKind.c_str(), userActTick);
        }
        fitAtStart(bounded.ticks() >= 30);
        if (wantedSize.has_value() && bounded.ticks() < 3) {
            ui->window().set_size(*wantedSize);
            if (bounded.ticks() == 2) {
                const auto sz = ui->window().size();
                std::fprintf(stderr, "foxsdr-slint: bounded run: window size now %ux%u\n", sz.width, sz.height);
            }
        }
        applyLook();
        onTick();
        if (drive) { drive->tick(bounded.ticks() + 1, driveSay); }   // this tick's number: the steps due now, after the screen's reads
        TickInput in;
        in.deviceOpening = (state.flags & FOXAPI_RX_DEVICE_OPENING) != 0;
        duties.poll(in);
        applyUpdateCard();
        applyTeamCard();
        applyRadioMessage();
        if (frameMeter) {
            frameMeter->tickEnd(meterBegan);
            if (frameMeter->wantsSnapshots() && bounded.ticks() % 5 == 0) {
                const auto t0 = foxsdr::slinthost::FrameMeter::Clock::now();
                (void)ui->window().take_snapshot();
                frameMeter->snapshotMs(std::chrono::duration<double, std::milli>(foxsdr::slinthost::FrameMeter::Clock::now() - t0).count());
            }
        }
        if (bounded.noteTick()) {
            if (shotAtEnd) { ui->invoke_shortcut(ss("screenshot")); }
            tick.stop();   // exactly N ticks: a slow last tick leaves the timer due, and nothing more may be queued behind the quit
            slint::quit_event_loop();
        }
    });

    // `--frames 0` produces no frame at all: the window is neither shown nor run. A refused script runs nothing either (exit 2 below).
    if (!bounded.skipsLoop() && !scriptRefused) {
        ui->show();
        // A bounded run's window size, FOXSDR_SLINT_SIZE=<w>x<h> in pixels (docs 6.47): a drive script whose section body is taller than the
        // default window reaches the controls below its bottom edge only when the window is tall enough - the element tree lists what is
        // laid out inside the window, nothing clipped away. The screen follows the real size at the next tick (set_win_w / set_win_h).
        if (const char* sizeEnv = std::getenv("FOXSDR_SLINT_SIZE"); sizeEnv != nullptr && bounded.bounded()) {
            unsigned w = 0, h = 0;
            if (std::sscanf(sizeEnv, "%ux%u", &w, &h) == 2 && w >= 624 && h >= 400 && w <= 8192 && h <= 8192) {
                ui->window().set_size(slint::PhysicalSize({w, h}));
                wantedSize = slint::PhysicalSize({w, h});   // asked again on the first ticks: a size set before the window is mapped was not kept
                std::fprintf(stderr, "foxsdr-slint: bounded run: window size %ux%u (FOXSDR_SLINT_SIZE)\n", w, h);
            } else {
                std::fprintf(stderr, "foxsdr-slint: FOXSDR_SLINT_SIZE=%s is not <w>x<h> within 624x400..8192x8192 - the default size stays\n", sizeEnv);
            }
        }
        cascade::core::stall::registerThreadRole(cascade::core::stall::Role::Window);   // (what a freeze report says this thread is: core/stall_context.hpp)
        fitAtStart(false);   // user bug C: at once when the system window exists, else on the first ticks
        duties.windowUp();
        {
            // The window's one rendering notifier: for the watch (a frame was drawn) and, in a measured run, the frame meter.
            const auto err = ui->window().set_rendering_notifier([&watch, &frameMeter](slint::RenderingState st, slint::GraphicsAPI) {
                if (st != slint::RenderingState::AfterRendering) { return; }
                watch.drawn();
                if (frameMeter) { frameMeter->drawn(); }
            });
            if (frameMeter) { frameMeter->setNotifier(!err.has_value()); }
        }
        {
            foxsdr::slintwatch::WindowWatch::Start s;
            s.reportDir = run.diagnosticsDir;
            s.diagnosticsOn = world.diagnosticsOn();
            s.graphicsMarkerPath = run.diagnosticsDir.empty() ? std::string() : cascade::core::graphicsFaultMarkerPath();
            s.displayStallSink = [ledger = cascade::core::globalStallLedger()] { ledger->note(); };
            watch.start(s);
            world.setDiagnosticsFollower([&watch](bool on) { watch.setDiagnosticsOn(on); });
        }
        loopBegan = std::chrono::steady_clock::now();
        slint::run_event_loop();
    }
    watch.beginShutdown();   // the teardown below has the shutdown budget; a teardown that really hangs is still reported
    windowStart.started();   // a loop that ended in order (or never had to run) is not a start-up fault, however short it was

    tick.stop();
    simpleBank->closing();   // Simple gives the radio's gain back while the engine is still running
    if (frameMeter) { std::fprintf(stderr, "foxsdr-slint: %s\n", frameMeter->summary().c_str()); }
    std::fprintf(stderr, "foxsdr-slint: %d frames painted, %d buffer detaches (0 = every frame reused its buffer)\n", selected().wells.frames, selected().wells.detaches);

    // THE END, in the order src/main.cpp and app_window.cpp hold: the window's part (the sentinel's first shutdown step, the sweep stopped and
    // its memory kept, the senders cancelled, the last half of the settings handed to the engine) while the engine is still running; then the
    // service's stop - one whole pass first, which applies what finish() handed over, the final-state save, the receiver's stop, the plugins'
    // release, the clean-exit marker; then the window's last two steps. The session is closed last: a session closed before the stop would
    // drop the half that finish() queued.
    duties.finish();
    // What the kit holds at the end of a bounded run, taken BEFORE the release lets the instances go.
    std::string kitLine;
    if (bounded.bounded()) {
        kitLine = "kit attached=" + std::to_string(kitAttached ? 1 : 0) + " plugins=" + std::to_string(kit.lists().rows.size()) + " tracks=" + std::to_string(kit.tracks().size()) +
                  " panels=" + std::to_string(kit.panels().size()) + " instruments=" + std::to_string(kit.instruments().size()) + " pictures=" + std::to_string(kit.images().size()) +
                  " lines=" + std::to_string(kit.decoderLines().size()) + " map pages=" + std::to_string(kit.mapPages().size()) + "; " + publisher.pagesLine() +
                  "; decode rows=" + std::to_string(ui->get_decode_rows() ? ui->get_decode_rows()->row_count() : std::size_t{0});
    }
    // The kit's own release of everything borrowed from the modules (the basemap and track-info tables, every instance) on this thread,
    // before the service's stop unmaps them. The port stays connected over the stop; ~PluginKit disconnects it (app_window.cpp closeWindow: a disconnect
    // before the stop would hand the plugin UI back to the engine in the middle of the shutdown).
    kit.release();
    service.stop();
    duties.closed();
    // SCREEN LANE K: the automatic backup, then the import, reset or profile switch the user asked for: after the engine's last save, or that save would overwrite it
    if (laneKp) { laneKp->flush(); const std::string laneKEnd = laneKp->finishAtExit(); if (!laneKEnd.empty()) { std::fprintf(stderr, "foxsdr-slint: lane K at exit: %s\n", laneKEnd.c_str()); } }
    api->close_session(session);
    world.setDiagnosticsFollower({});
    watch.stop();

    int exitCode = scriptRefused ? 2 : 0;
    if (drive) {
        std::fprintf(stderr, "foxsdr-slint: %s\n", drive->summaryLine().c_str());
        if (!drive->allRun()) { exitCode = 3; }
    }
    if (bounded.bounded()) {
#ifdef FOXSDR_SLINT_PROBE
        // The clip probe (docs 6.62, probe/CMakeLists.txt): every Text of the probe build carries an accessible-description that says how much room it has (tools/slint-clip-probe.py), read here
        // through the testing API once the window has settled and printed between two marker lines, with the window's size. tools/slint_clip_sweep.py reads what lies between them.
        std::fprintf(stderr, "CLIPPROBE-LOG begin\n");
        slint::testing::ElementHandle::visit_elements(ui, [](const slint::testing::ElementHandle& e) {
            const auto d = e.accessible_description();
            if (d.has_value() && std::string_view(*d).substr(0, 9) == "CLIPPROBE") { std::fprintf(stderr, "%s\n", std::string(*d).c_str()); }
        });
        std::fprintf(stderr, "CLIPPROBE-WINDOW %d %d\n", static_cast<int>(ui->window().size().width), static_cast<int>(ui->window().size().height));
        std::fprintf(stderr, "CLIPPROBE-LOG end\n");
#endif
        // What the kit holds at the end of a bounded run: the evidence that the port answered on this thread.
        {   // the host's own tick time with the radios this run had open (state workspace.tickms), for the record of screen stage S4
            std::vector<double> v(tickMs.begin(), tickMs.end());
            if (v.size() >= 10) {
                std::sort(v.begin(), v.end());
                double sum = 0; for (const double x : v) { sum += x; }
                std::fprintf(stderr, "foxsdr-slint: bounded run: host tick time over the last %zu ticks: mean %.2f ms, p95 %.2f ms, worst %.2f ms, %d radios open\n", v.size(), sum / static_cast<double>(v.size()),
                             v[static_cast<std::size_t>(static_cast<double>(v.size() - 1) * 0.95)], v.back(), workspace.radioCount());
            }
        }
        std::fprintf(stderr, "foxsdr-slint: bounded run: %s\n", kitLine.c_str());
        std::fprintf(stderr, "foxsdr-slint: bounded run: %s\n", signalBank.summaryLine().c_str());
        std::fprintf(stderr, "foxsdr-slint: bounded run: %s\n", systemBank.summaryLine().c_str());
        std::fprintf(stderr, "foxsdr-slint: bounded run: %s\n", toolsBank.summaryLine().c_str());
        std::fprintf(stderr, "foxsdr-slint: bounded run: %s\n", scopeBank.summaryLine().c_str());
        std::fprintf(stderr, "foxsdr-slint: bounded run: %s\n", view3dBank.summaryLine().c_str());
        std::fprintf(stderr, "foxsdr-slint: bounded run: %s\n", extendBank.summaryLine().c_str());
        std::fprintf(stderr, "foxsdr-slint: bounded run: %s\n", patchBank.summaryLine().c_str());
        std::fprintf(stderr, "foxsdr-slint: bounded run: %s\n", transmitBank.summaryLine().c_str());
        if (!retuneProbe.empty()) {
            // The picture as the last tick drew it, the tune and the mode the state carries, and the Radio body's checkbox.
            const ViewWindow v = currentView();
            std::fprintf(stderr, "foxsdr-slint: bounded run: retune probe picture=[%.0f, %.0f] Hz span=%.0f Hz tuned=%.0f Hz mode=%u follow=%d\n",
                         v.centreHz - v.spanHz / 2.0, v.centreHz + v.spanHz / 2.0, v.spanHz, state.tunedHz, state.demodMode, followBandPlan ? 1 : 0);
        }
        for (const auto& r : kit.lists().rows) {
            std::fprintf(stderr, "foxsdr-slint: plugin %-40s caps=0x%04x %s%s%s file=%s\n", r.name.c_str(), r.caps, r.loaded ? "loaded" : "REFUSED",
                         r.stopped ? " stopped" : "", r.asleep ? " asleep" : "", r.file.c_str());
        }
        // What the window itself holds at the end of a bounded run: the evidence that the duties' results reached its properties.
        std::string about(ui->get_about_text());
        std::replace(about.begin(), about.end(), '\n', '|');
        std::fprintf(stderr, "foxsdr-slint: bounded run: update card shown=%d headline=\"%s\" primary=\"%s\" progress=%.2f; about: %s\n",
                     ui->get_update_shown() ? 1 : 0, std::string(ui->get_update_headline()).c_str(), std::string(ui->get_update_primary()).c_str(),
                     static_cast<double>(ui->get_update_progress()), about.c_str());
        std::fprintf(stderr, "%s\n", bounded.exitLine(exitCode).c_str());
    }
    return exitCode;
}
