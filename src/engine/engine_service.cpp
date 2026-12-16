// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The engine's life without a window (engine extraction stage 7c). See engine_service.hpp for what each
// phase is. Each phase below is the window's own sequence with the window left out, written in the
// window's ORDER and with its comments where the order has a reason; the line numbers in the margin of
// each statement's comment are the places in src/gui/app_window.cpp it was read from (as of the stage
// 7c tree). tests/test_engine_service_order.cpp holds this file's order, and the window's, in one table:
// moving a statement here without moving it there - or the other way - is a red test, not a review
// comment.
#include "engine/engine_service.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include "core/app_commands.hpp"
#include "core/config_halves.hpp"
#include "core/consent_file.hpp"
#include "core/damaged_file.hpp"
#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/plugin_menus.hpp"
#include "core/receiver_tables.hpp"
#include "core/setup_flow.hpp"
#include "core/sys_first_run.hpp"
#include "core/thread_beats.hpp"
#include "engine/shutdown_guard.hpp"
#include "source/soundcard_source.hpp"

namespace cascade::engine {

namespace {

namespace cmd = cascade::core::cmd;

// How long a change must sit still before it is saved, and how long a failed save is waited out at most:
// the window's kConfigDebounceS and kConfigRetryCapS (app_window.cpp), seconds as doubles, as there.
constexpr double kConfigDebounceS = 2.0;
constexpr double kConfigRetryCapS = 300.0;
// The keeper looks at the published snapshot this often, not on every wake of the thread that calls it
// (the window looks once a frame, and compares fields; this compares text, which is dearer).
constexpr double kLookEveryS = 0.25;
// The longest the provisioning flags may take to settle: a password's hash is the long part, and a slow board's
// is seconds, not a minute.
constexpr std::chrono::milliseconds kProvisionBound{60000};
// How often the keeper THREAD (ServiceOptions::keeperThread) looks at the settings: its wait between looks, ended at once by stop() (a notify), so the
// join at the head of stop() costs one look at most and a look never blocks.
constexpr std::chrono::milliseconds kKeeperPeriod{100};
// The longest stop() waits for the pass ServiceOptions::finalPass asks for: a pass is a few milliseconds, and a stop that cannot get one in half a
// second goes on (what the interface submitted last is then lost, which is what a crash would have lost).
constexpr std::chrono::milliseconds kFinalPassBound{500};

}  // namespace

EngineService::EngineService(ServiceOptions options) : options_(std::move(options)) {
    // Before anything can scan: the engine is built and restored for a front end that is not here yet (ServiceOptions::frontEndFollows).
    if (options_.frontEndFollows) { engine_.expectFrontEnd(true); }
    engine_.setNetworkRadioSearchAllowed(options_.networkRadioSearch, options_.networkRadioTarget);   // lane F2: a real session only
}

EngineService::~EngineService() { stopKeeper(); }

std::string EngineService::settingsDirOf(const std::string& configPath) {
    if (configPath.empty()) { return std::string(); }
    const std::size_t cut = configPath.find_last_of("/\\");
    // A directory part, as written (the folder the window host and every path the engine has always been given name): "C:\...\foxsdr\config.json".
    if (cut == 2 && configPath[1] == ':') { return configPath.substr(0, 3); }   // "C:\config.json": the root keeps its separator ("C:" alone is the drive's current folder)
    if (cut != std::string::npos && cut > 0) { return configPath.substr(0, cut); }
    // No directory part - a bare file name, or a file at the root ("/x.json"): the folder the file is read from and written to. Resolved against the working
    // directory NOW, so the folder named does not follow a later chdir.
    std::error_code ec;
    const std::filesystem::path absolute = std::filesystem::absolute(std::filesystem::path(configPath), ec);
    if (ec) { return std::string(); }
    return absolute.parent_path().string();
}

std::string EngineService::settingsFileNameOf(const std::string& configPath) {
    if (configPath.empty()) { return std::string(); }
    const std::size_t cut = configPath.find_last_of("/\\");
    return cut == std::string::npos ? configPath : configPath.substr(cut + 1);
}

double EngineService::nowS() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - born_).count();
}

// The text the keeper compares. The window's configsEqual leaves out the same families and says why:
// the pending usage report grows a second every second, the clean-exit flag is bookkeeping (false while
// running, true only on the marker's own rewrite), and the session's start is constant for the session (it
// rides the forced first save). Comparing the report would keep the debounce from ever settling (it moves every
// second), so no change would ever be saved; comparing the marker would read as a change at the first look.
// The same holds for the INTERFACE'S half, which the engine now holds as well (shell retirement R5): the beta tester's
// running report, its retry queue and invalid-token flag, and the crash-upload limiter's memory move by themselves.
// core/config_halves.hpp names all ten once (`moves`), and clearBookkeeping blanks them - the mask the survey's trap T-a
// asks for (tests/test_engine_service_options.cpp holds it: an idle service whose half carries a report that moves every
// 100 ms makes no save).
//
// This is a compare of the WHOLE serialised file, not of a hand-kept list of fields as configsEqual is:
// a field a later build adds to AppConfig is compared by being written, so it cannot be one that "reaches
// the file only when something else happens to change" - the failure configsEqual's own header warns of.
// The cost is that a field that moves by itself and is not listed here would keep the debounce from settling, and
// nothing would be saved; tests/test_engine_service_keep.cpp (an idle stretch, then a change that must land) says so.
std::string EngineService::comparable(cascade::core::AppConfig cfg) {
    cascade::core::clearBookkeeping(cfg);
    return cascade::core::ConfigStore::serialize(cfg);
}

void EngineService::wedge(const char* seam, const char* what, int ms) const {
    std::FILE* const to = options_.diagToStdout ? stdout : stderr;
    std::fprintf(to, "%s: --diag-%s wedging %s for %d ms\n", options_.label.c_str(), seam, what, ms);
    std::fflush(to);
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void EngineService::phase(cascade::core::breadcrumb::Phase p) const {
    if (options_.breadcrumbs) { cascade::core::breadcrumb::setPhase(p); }
}

std::string EngineService::refusal(const cascade::core::ConfigLock& lock, const std::string& configPath) {
    using State = cascade::core::ConfigLock::State;
    if (lock.state() == State::Unavailable) {
        return "foxsdr-engine: not started - the lock that keeps two programs from saving one settings file at once "
               "could not be taken beside \"" + configPath + "\" (" + lock.error() +
               "), and without it nothing would stop a second program overwriting this one's settings";
    }
    std::string who = "another FoxSDR program";
    if (lock.holder().role == "cascade") {
        who = "the FoxSDR window application";
    } else if (lock.holder().role == "foxsdr-engine") {
        who = "another foxsdr-engine";
    }
    if (lock.holder().pid != 0) { who += " (process " + std::to_string(lock.holder().pid) + ")"; }
    return "foxsdr-engine: not started - " + who + " is already using the settings file \"" + configPath +
           "\". Two programs saving one settings file would overwrite each other's changes, so only one may use it "
           "at a time: close that program, or run this one on a settings file of its own with --config PATH";
}

// ---------------------------------------------------------------------------------------------------
// 1. THE LOCK.
//
// POSITION: before anything reads the file. A program that is going to read a settings file and later
// rewrite it from what it read must be the only one that may: a window that was open beside it would
// have its own changes put back by this one's next save. Hermetic: nothing to lock.
// ---------------------------------------------------------------------------------------------------
bool EngineService::acquireConfig(std::string& sentence) {
    if (!persistent()) { return true; }
    const cascade::core::ConfigLock::State state = lock_.acquire(options_.configPath, options_.label);
    if (state == cascade::core::ConfigLock::State::Held) { return true; }
    if (options_.lock == ServiceLock::BestEffort) {
        // The window application's way (src/main.cpp, stage 7c): a second window has always been allowed to start, and one that cannot get the lock
        // behaves exactly as it did before the lock existed. It says so in its log and carries on.
        cascade::core::diagLogf("settings: the lock beside the settings file is %s; carrying on",
                                state == cascade::core::ConfigLock::State::Contended ? "held by another FoxSDR program" : "unavailable");
        return true;
    }
    sentence = refusal(lock_, options_.configPath);
    return false;
}

// ---------------------------------------------------------------------------------------------------
// 2. THE RESTORE: the window's constructor (app_window.cpp, AppWindow::AppWindow), minus the window.
//
// ORDER (each step's reason is the window's):
//   initialise     the receiver's own start-up first (the recording folder, the demo signal, the band
//                  plan, the plugin scan, the output device list), so a config restore has something to
//                  restore onto                                                             [:808]
//   writer bound   before anything can ask it to write                                       [:827]
//   load           missing file: defaults and "loaded"; a damaged one: defaults and "not loaded", the
//                  construction defaults KEPT and nothing applied                            [:837]
//   start-up state the file records what was showing at the last exit; the application starts on the
//                  bench whatever that was (core::startupState: every open flag cleared), and EVERYTHING
//                  below reads that, never the file as saved                                [:21200]
//   apply          the receiver's half, all of it (Engine::applyConfig)                      [:21210]
//   usage journal  AFTER the apply, so the crash count and the pending report are read from the file
//                  rather than from freshly defaulted members                                [:849]
//   damaged        a file that failed to load is KEPT ASIDE before anything can save over it  [:856]
//   first snapshot the engine hands its half over first - no pass has run yet - and that is the
//                  baseline of the debounce: what the file holds (or would)                  [:873-875]
//   bookmarks      under the same gate as the settings: a hermetic run never reads them      [:884]
//   status lines   with or without a settings file, so the first read says what the restore said [:890]
//
// WHAT THE WINDOW ALSO DOES HERE AND THIS DOES NOT: the plugin feed, the engine API session, the
// window's own half of the restore (view state, the diagnostics and update switches, the crash-upload
// memory). None of it is the engine's; the fields it owns ride back into the file untouched, because the
// engine publishes from the config as it LOADED it (Engine::publishConfig starts from loadedCfg_).
// ---------------------------------------------------------------------------------------------------
EngineService::Restored EngineService::restore() {
    Restored out;
    // THE CRASH-LOOP BREAKER OPENS BEFORE THE FIRST SCAN (inside initialise): the previous run's marker and the strike records live beside the
    // settings file, and a hermetic run (no file) keeps nothing. Safe mode refuses every plugin whatever the records say.
    engine_.setSafePlugins(options_.safePlugins);
    std::string streetMapsDir;
    {
        // (settingsDirOf: a settings file named without a directory is in the working directory, not nowhere - an empty folder is a hermetic run, and the
        // breaker would have kept nothing; deep review of engine/stage4, batch A, docs/engine-stage4.md 6.31. The marker and the store are named by the file.)
        std::string settingsDir = persistent() ? settingsDirOf(options_.configPath) : std::string();
        std::string settingsFile = persistent() ? settingsFileNameOf(options_.configPath) : std::string();
        // A PROGRAM THAT DOES NOT HOLD THE SETTINGS FILE'S LOCK KEEPS NO RECORD BESIDE IT (the window, best effort, started beside a program that has it: the lock is
        // another program's, and so is the marker that sits with it). The marker is read, at open, as what the DEAD run left and then zeroed: a second live process
        // would read the first one's slots as a crash's evidence (a strike for a plugin that is running fine) and wipe them (so the first one's own death would have no
        // blame). This run is not protected by the breaker then, and says so; the other program's protection is untouched. (Deep review of engine/stage4, batch A.)
        const cascade::core::ConfigLock::State lockState = lock_.state();
        if (persistent() && (lockState == cascade::core::ConfigLock::State::Contended || lockState == cascade::core::ConfigLock::State::Unavailable)) {
            cascade::core::diagLogf("plugins: the settings file is in use by another program, so this run keeps no crash-loop record beside it");
            settingsDir.clear();
            settingsFile.clear();
        }
        engine_.beginPluginContainment(settingsDir, settingsFile);
        streetMapsDir = settingsDir;
    }
    engine_.initialise();
    engine_.beginStreetMaps(streetMapsDir, !options_.ownPluginsAfterSetup);   // fetched on a later pass, only if a note asks (core/own_plugins.hpp)
    engine_.startHotplugWatch(true);   // R10: the OS device-change notice (a local notification, no network)
    // THE WRITER'S WORKER LAYS THE DISK'S CONSENT FIELDS OVER EVERY ORDINARY SAVE (brief 83, core/consent_file.hpp): no copy writes a data switch or an identifier from its memory.
    writer_.bind(cascade::core::consent::guardedWriter(writerRole_));

    if (persistent()) {
        // WHICH COPY THIS IS: the one that holds the settings lock, or a second copy (the lock is another program's, or could not be asked for). Decided before anything is loaded or written.
        {
            const cascade::core::ConfigLock::State lockState = lock_.state();
            const bool second = lockState == cascade::core::ConfigLock::State::Contended || lockState == cascade::core::ConfigLock::State::Unavailable;
            engine_.setConsentGuard(options_.configPath, !second);
            writerRole_->store(second ? 1 : 0);
        }
        cascade::core::AppConfig cfg;
        std::string err;
        cascade::core::ConfigStore::LoadReport report;
        // THE WAY OUT (review core-1 finding 2): a start-fresh file beside the settings sets them and their dated copies aside before anything is read.
        // Only the copy that holds the settings lock does it.
        if (!engine_.consentSecondCopy()) {
            const cascade::core::ConfigStore::FreshStart fresh = cascade::core::ConfigStore::takeFreshStartMarker(options_.configPath);
            if (fresh.markerFound) {
                cascade::core::diagWarnf("settings: the start-fresh file was found: %d settings file(s) set aside in %s%s, starting fresh", fresh.moved,
                                         fresh.folder.empty() ? "(nothing to set aside)" : fresh.folder.c_str(),
                                         fresh.failed ? " (some could not be moved, the file is left for the next start)" : "");
            }
        }
        const bool loaded = cascade::core::ConfigStore::load(options_.configPath, cfg, err, &report);
        if (loaded) { out.restoredFrom = noteRecovery(report); }
        if (loaded) {
            // A NEW PERSON, DECIDED HERE AND ONLY HERE (0.99.122), before anything of this run writes into the folder: the window that will ask writes that down
            // (core/setup_flow.hpp markNewProfile), so the setup's own question reads the same however late it is asked, and NOTHING IS REPORTED UNTIL THEY HAVE
            // BEEN ASKED: off and "not answered", which is the stored form that is never taken for "switched off by you". The setup's last page, or the switch in
            // Settings, is the answer.
            const bool nobodyHere = report.firstRun && !engine_.consentSecondCopy() && cascade::core::sys::firstRunNeeded(std::filesystem::path(settingsDirOf(options_.configPath)));
            if (nobodyHere && options_.asksNewProfile) {
                (void)cascade::core::setup::markNewProfile(std::filesystem::path(settingsDirOf(options_.configPath)));
                cfg.telemetryEnabled = false;
                cfg.telemetryChoiceUnread = true;
            }
            // THE START-UP STATE, then the receiver's half from it (the window's applyConfig, in its order).
            cascade::core::AppConfig startup = cascade::core::startupState(cfg);
            // A NEW PROFILE'S PLUGIN MENUS (core/plugin_menus.hpp) and the face Classic opens on are written down now: at the next start there is a settings file, and an unwritten choice would read as
            // an existing profile's. (The same question as out.newProfile below, asked before anything can write.)
            if (report.firstRun && !engine_.consentSecondCopy() && cascade::core::sys::firstRunNeeded(std::filesystem::path(settingsDirOf(options_.configPath)))) {
                startup.pluginMenus = cascade::core::pluginMenusWord(cascade::core::kPluginMenusForNewProfile);
                // AND CLASSIC OPENS ON THE RECEIVER, whenever it is first opened (0.99.122). Its own rule (gui/classic_first_start.hpp) asks whether the profile is new at
                // ITS start, and by then the new window has run the setup and written this file, where an unwritten face reads "patch". So a new profile writes it down.
                startup.mainView = "receiver";
            }
            engine_.setWebCertFolder(settingsDirOf(options_.configPath));   // engine lane E1: the web page's own HTTPS certificate is kept beside the settings
            engine_.applyConfig(startup);
            diagnosticsEnabled_ = cfg.diagnosticsEnabled && !engine_.consentSecondCopy();
            out.lastRunUnclean = !cfg.telemetryCleanExit;
            out.sourceKind = cfg.sourceKind;
            out.iqFilePath = cfg.iqFilePath;
            engine_.telemetryStartup(cfg, settingsDirOf(options_.configPath));
            out.loaded = true;
            // (A second copy writes nothing of the holder's and cannot tell whether the holder has saved: never a new profile.)
            out.newProfile = report.firstRun && !engine_.consentSecondCopy() && cascade::core::sys::firstRunNeeded(std::filesystem::path(settingsDirOf(options_.configPath)));
            out.readback = engine_.configReadback();
        } else {
            std::fprintf(stderr, "%s: %s\n", options_.label.c_str(), err.c_str());
            // KEPT ASIDE BEFORE ANYTHING CAN SAVE OVER IT (core/damaged_file.hpp). A file that could not even be LOOKED AT is not known to be
            // damaged: it is neither renamed nor written for the whole run.
            if (report.cannotLook) { leaveUnseenAlone(); } else { setAsideDamaged(); }
            // The stored Usage choice was not read: nothing is sent, and the new file must not say the person switched it off.
            engine_.telemetryChoiceNotRead();
            diagnosticsEnabled_ = false;   // (review core-1 finding 3) the hang-report folder follows the switch, and it cannot be read
            out.damaged = true;
            out.error = err;
            out.writesForbidden = writer_.writesForbidden();
        }
        // Baseline for the debounce: what the file holds (or would hold).
        engine_.publishConfig();
        const cascade::core::AppConfig first = engine_.configSnapshot();
        savedKey_ = comparable(first);
        pendingKey_ = savedKey_;
        lastRequested_ = first;
        engine_.loadBookmarks();
    } else if (options_.hermetic == ServiceHermetic::Headless) {
        // HERMETIC (the 7b skeleton's defaults, which a restored config replaces): the built-in signal
        // generator, chosen explicitly, MUTED - the receiver opens its audio sink on RUN whatever the
        // level, and a service has no business playing the demo tones at a sound card. (ServiceHermetic::Window leaves the engine as built -
        // volume 0.5, the generator as the list's first row - which is what the window's hermetic runs have always started from.)
        (void)engine_.applyCommand(cmd::makeNum(FOXAPI_OP_SET_VOLUME, 0.0));
        const cmd::QueuedCommand generator = cmd::makeText(FOXAPI_OP_SELECT_SOURCE, "siggen");
        const FoxCommandResult selected = engine_.applyCommand(generator.c, generator.longText);
        if (selected.status != FOXAPI_OK && selected.status != FOXAPI_NO_CHANGE) {
            out.error = "the signal generator could not be selected (status " +
                        std::to_string(static_cast<int>(selected.status)) + ")";
        }
    }
    engine_.publishStatusText();
    return out;
}

void EngineService::announce(const Restored& restored) {
    if (restored.loaded) {
        std::printf("config applied: mode=%s center=%.0f\n", cascade::gui::kModeNames[restored.readback.modeIndex], restored.readback.centreHz);
    } else {
        std::printf("config applied: defaults (%s)\n", restored.error.c_str());
    }
}

// THE SETTINGS FILE WAS MISSING AND A DATED COPY STOOD IN (0.99.118). The copy is put back under the live name AT ONCE, before anything can write:
// a later step that found no file would write a fresh one over what was just recovered. Said in one line, with file names and no path.
std::string EngineService::noteRecovery(const cascade::core::ConfigStore::LoadReport& report) {
    const std::string name = settingsFileNameOf(options_.configPath);
    if (report.recoveredFrom.empty()) {
        if (report.unreadableCopies > 0) {
            cascade::core::diagWarnf("settings: %s was missing and none of the %d dated copies beside it could be read: starting on defaults",
                                     name.c_str(), report.unreadableCopies);
        }
        return std::string();
    }
    std::string why;
    const bool second = engine_.consentSecondCopy();   // a copy without the lock writes nothing of the holder's
    const bool back = !second && cascade::core::ConfigStore::restoreFromCopy(options_.configPath, report.recoveredFrom, why);
    // (short: a log line is cut at core::DiagLog::kLineBytes, time and level included, and what was done is at the end)
    cascade::core::diagWarnf("settings: %s was missing; loaded the newest readable dated copy beside it, %s (%s; newer unreadable: %d)",
                             name.c_str(), settingsFileNameOf(report.recoveredFrom).c_str(), back ? "put back" : "not put back",
                             report.unreadableCopies);
    return back ? settingsFileNameOf(report.recoveredFrom) : std::string();   // a copy that was not put back is nothing the person can start fresh from
}

// THE FILE STAYS AS IT IS: this run's writer writes nothing, and the handled fault is counted. One place for both reasons.
void EngineService::keepUnwritten(const char* why) {
    writer_.forbidWrites(why);
    cascade::core::health::noteRecovered(cascade::core::health::Recovered::FileKept);
}

void EngineService::leaveUnseenAlone() {
    keepUnwritten("config: not saved - the settings file could not be looked at when this run started");
    cascade::core::diagWarnf("settings: the settings file could not be looked at, so nothing will be saved over it in this session");
    std::fprintf(stderr, "%s: the settings file could not be looked at, so nothing will be saved over it in this run\n", options_.label.c_str());
}

// A damaged settings file is kept, not overwritten (0.99.65): the window's setAsideDamagedFile, for the one
// file this program has. If the rename is refused (held by another program, a read-only folder) the file stays
// exactly as it is and this service's writer writes nothing for the rest of the run.
void EngineService::setAsideDamaged() {
    const cascade::core::SetAsideResult r = cascade::core::setDamagedFileAside(options_.configPath);
    const unsigned long long bytes = static_cast<unsigned long long>(r.bytes);
    switch (r.outcome) {
        case cascade::core::SetAsideResult::Outcome::NothingToKeep:
            return;  // a first run, an empty file, or a folder: nothing to lose, nothing said
        case cascade::core::SetAsideResult::Outcome::KeptAside:
            // WHICH FILE AND HOW BIG, and no path: a log line never names one.
            cascade::core::diagLogf(
                "settings: a damaged file (%llu bytes) was kept aside beside the live one; the next save writes a new file", bytes);
            return;
        case cascade::core::SetAsideResult::Outcome::CouldNotKeep:
            break;
    }
    keepUnwritten("config: not saved - the damaged settings file could not be kept aside");
    cascade::core::diagWarnf(
        "settings: a damaged file (%llu bytes) could not be kept aside, so nothing will be saved over it in this session", bytes);
    std::fprintf(stderr, "%s: the damaged settings file could not be kept aside, so nothing will be saved over it in this run\n",
                 options_.label.c_str());
}

// ---------------------------------------------------------------------------------------------------
// 2b. THE PROVISION (stage 7e): the window has no counterpart - its settings panels submit the same
// FOXAPI_OP_SERVER_CONFIG, one click at a time, while it runs. Here the command line says it all at once,
// so it is submitted once, after the restore (what the flags say replaces what the file said) and before
// the receiver starts (the configuration is settled - the password hashed, the listeners started or
// refused - before anything is receiving, and a refusal costs nothing but the run).
// ---------------------------------------------------------------------------------------------------
bool EngineService::provision(const ProvisionRequest& request, const Secret* password, std::string& error,
                              std::string& summary) {
    if (!request.any()) { return true; }
    const ProvisionOutcome outcome = provisionServers(engine_, request, password, kProvisionBound);
    if (!outcome.ok) {
        error = outcome.error;
        // A REFUSED PROVISION SAVES NOTHING: the file keeps what it held (the clean-exit marker included - this run
        // never started, so it did not end unclean either). The writer is told, as for a damaged file that could not
        // be kept aside; its sentence is what the stop then says.
        writer_.forbidWrites("the settings file was left as it was: the web/CAT provisioning was refused");
        return false;
    }
    summary = outcome.summary;
    return true;
}

// ---------------------------------------------------------------------------------------------------
// 3. THE START: the window's run() from the receiver's start to the control thread.
//
// ORDER:
//   receiver       interactive runs start receiving at once (a radio that opens with dead panels reads as
//                  broken); the window calls Engine::startReceiver, which is all the RUN command does
//                  beyond clearing a test fault                                              [:1225]
//   (heartbeat)    the window arms the update check and the usage heartbeat HERE, interactive runs
//                  only. A headless service arms NEITHER for now: a service on the desktop's install id
//                  would double-count one machine (the 0.65.0 note, app_window.cpp:1372-1378), and the
//                  heartbeat needs a "kind" on the Worker that has not been decided (survey O8). The
//                  start-up report of the PREVIOUS session is still sent, by the restore.   [:1371-1380]
//   diagnostics    the hang watchdog's report directory follows the stored switch             [:1393-1402]
//   first save     THE UNCLEAN-EXIT MARKER, FORCED TO DISK ONCE, HERE. telemetryCleanExit = false on
//                  disk is what tells the NEXT start that this run never shut down; it reaches the file
//                  only when the settings are saved, the save is debounced behind a CHANGE, and the
//                  debounce baseline was taken after the launch counter moved - so without this a run
//                  that died before anything changed would look, next start, like a clean exit [:1412-1427]
//   control thread the pass on its own thread, AFTER everything this thread does to the engine before
//                  the loop (the receiver, the first save), with the window's period and floor; the first
//                  pass made here so the first read is a real state                            [:1439-1458]
// ---------------------------------------------------------------------------------------------------
bool EngineService::start(std::string& why) {
    // WHICH WINDOW IS RUNNING, before anything is reported (the usage record and the radio journal say it as `window`).
    if (!options_.windowKind.empty()) { engine_.noteWindowKind(options_.windowKind); }
    // The test seam of FOXSDR_HOLD_AUDIO_LOCK (ServiceOptions::holdAudioLockMs), FIRST: before the receiver starts and before any pass, as the window's submit was
    // applied by the first pass it made before it started the thread.
    if (options_.holdAudioLockMs > 0) { (void)engine_.applyCommand(cmd::makeInt(FOXAPP_OP_TEST_HOLD_AUDIO_LOCK, options_.holdAudioLockMs)); }
    if (options_.receive) {
        const FoxCommandResult started = engine_.applyCommand(cmd::makeInt(FOXAPI_OP_RUN, 1));
        if (started.status != FOXAPI_OK || (started.flags & FOXAPI_RESULT_REFUSED) != 0u) {
            why = "the receiver could not be started (status " + std::to_string(static_cast<int>(started.status)) + ")";
            return false;
        }
    }

    // THE USAGE HEARTBEAT, for a host that asked (the window's interactive run): armed right after the receiver, before the diagnostics and the first save,
    // where run() arms it. configure() refuses an empty install id, so a run that opted out arms nothing.
    if (options_.heartbeat) { engine_.configureHeartbeat(); }

    const std::string reportDir = diagnosticsEnabled_ ? options_.diagnosticsDir : std::string();

    if (persistent()) { engine_.consentStartWrites(); }   // an identifier minted at the restore reaches the file now that the run is really starting (brief 83)
    if (persistent()) { saveNow(); }

    cascade::engine::ControlThreadOptions opt;
    opt.period = std::chrono::milliseconds(16);
    opt.floor = std::chrono::milliseconds(2);
    opt.stepped = options_.stepped;
    // THE SENTINEL'S HEARTBEAT (core/breadcrumb.hpp; deep review of engine/stage4, batch A, docs/engine-stage4.md 6.31): the watcher outside the process judges the
    // host's FRAME LOOP. When a window follows that is the window's, drawn by the thread that draws, and this control thread - which beats its own watchdog every
    // pass whatever the window is doing - must not stand in for it. A service no window follows (foxsdr-engine) has no frame loop but this pass, and the pass is
    // what the watcher should judge.
    opt.sentinelHeartbeat = !options_.frontEndFollows;
    opt.watchdogReportDir = reportDir;
    opt.startupBudget = true;   // the first passes are judged against the start-up budget (this watches the engine's control thread; each window watches its own: gui/app_window.cpp, slint/window_watch.cpp)
    opt.diagnosticsDir = options_.diagnosticsDir;   // where the interface's half moves the control watchdog to when it switches Diagnostics on (shell retirement R5)
    engine_.armControlWatchdog(opt);   // BEFORE the first pass, so a first pass that wedges is watched too, against the start-up budget
    if (!options_.stepped) { engine_.controlPass(); }   // a stepped run's first frame runs the pass's front part: that IS the first pass
    engine_.startControlThread(opt);
    // WHICH PASS THIS RUN HAS, in the log (the window's run() wrote it when it started the thread; tests/test_stop_ends_recordings.cpp reads it back to
    // prove the arrangement under test is the product's).
    cascade::core::diagLogf("engine pass: %s on its own thread (period %d ms, floor %d ms)",
                            options_.stepped ? "STEPPED by the frame" : "free-running", static_cast<int>(opt.period.count()),
                            static_cast<int>(opt.floor.count()));
    if (options_.keeperThread && persistent()) { startKeeper(); }
    return true;
}

// ---------------------------------------------------------------------------------------------------
// 4. THE KEEP: what the window's frame loop does about the settings, once a frame
// (pollConfigWriter, then maybeSaveConfig, app_window.cpp:1828-1837).
//
// The write is on the writer's worker (core::ConfigWriter: the 0.96.3 field report that put the window's
// config save off its thread is the same argument for a thread that must keep answering); this thread only
// reads the engine's PUBLISHED snapshot (Engine::configSnapshot is a copy behind a mutex, the engine's pass
// publishes it once a pass) and decides. It never calls Engine::publishConfig while the control thread
// runs: that is the pass's own call.
// ---------------------------------------------------------------------------------------------------
void EngineService::keep() {
    if (!persistent()) { return; }
    // With a keeper thread the thread keeps, and nobody else: the keeper's memory (the debounce, the back-off, the writer's poll) is its alone while it runs.
    if (keeper_.joinable()) { return; }
    keepOnce();
}

void EngineService::keepOnce() {
    pollWriter();
    const double now = nowS();
    if (lastLookS_ >= 0.0 && now - lastLookS_ < kLookEveryS) { return; }
    lastLookS_ = now;
    maybeSave(now);
}

// THE KEEPER THREAD (ServiceOptions::keeperThread): keepOnce a few times a second until it is told to stop. Started after the first save and the
// control thread, joined at the head of stop() - so everything stop() does with the writer and the keeper's memory (the final saves, the marker,
// the waits) is on one thread again - and by the destructor for a service that is never stopped.
void EngineService::startKeeper() {
    {
        std::lock_guard<std::mutex> lk(keeperMutex_);
        keeperStop_ = false;
    }
    keeper_ = std::thread([this] {
        // THE HEARTBEAT (core/thread_beats.hpp, 6.27): a look every kKeeperPeriod; a look that blocks (the settings folder on a
        // network share, a write that never starts) is named by the watchdog's poll after the Keeper kind's budget.
        cascade::core::beats::Registration beat(cascade::core::beats::kThreadKeeper);
        std::unique_lock<std::mutex> lk(keeperMutex_);
        while (!keeperStop_) {
            lk.unlock();
            beat.beat("look");
            keepOnce();
            lk.lock();
            keeperCv_.wait_for(lk, kKeeperPeriod, [this] { return keeperStop_; });
        }
    });
}

void EngineService::stopKeeper() {
    if (!keeper_.joinable()) { return; }
    {
        std::lock_guard<std::mutex> lk(keeperMutex_);
        keeperStop_ = true;
    }
    keeperCv_.notify_all();
    keeper_.join();
}

void EngineService::pollWriter() {
    if (!writer_.poll()) { return; }
    if (writer_.lastOk()) {
        // Only when fully drained: a write that just finished but has another coalesced behind it is not yet
        // the LAST requested content.
        if (!writer_.inFlight()) { savedKey_ = comparable(lastRequested_); }
        noteWrite(true, std::string());
    } else {
        std::fprintf(stderr, "%s: %s\n", options_.label.c_str(), writer_.lastError().c_str());
        noteWrite(false, writer_.lastError());
        // THE SETTINGS FILE COULD NOT BE WRITTEN (a read-only profile, a full disk, a file another program holds)
        // and the service carries on with what it has: counted, once a session - but only when the keeper's own retry has failed too (0.99.118: 13
        // reports at uptime 0-25 s were first failures that the next try, a few seconds later, cured). The writer has already tried the replace for
        // about a second (core/config.cpp), so a second refused SAVE in a row is a hold that is not letting go.
        if (failures_ >= 2) { cascade::core::health::noteRecovered(cascade::core::health::Recovered::CfgSave); }
    }
}

void EngineService::noteWrite(bool ok, const std::string& error) {
    if (ok) {
        failures_ = 0;
        failureFresh_ = false;
        retryAtS_ = 0.0;
        failureLogged_ = false;  // the next failure starts a new run
        return;
    }
    ++failures_;
    failureFresh_ = true;  // the next look gives it the clock
    if (!failureLogged_) {
        failureLogged_ = true;
        std::string cause = "the write failed";
        if (error.find("cannot create temp file") != std::string::npos) {
            cause = "the settings folder would not take a new file";
        } else if (error.find("atomic replace") != std::string::npos) {
            cause = "the settings file is held by another program or could not be replaced";
            // THE SYSTEM'S CODE (a number: which kind of hold it was) is kept in the line, which is what the issue report carries
            const std::size_t at = error.find("(code ");
            if (at != std::string::npos) {
                std::size_t end = at + 6;
                while (end < error.size() && error[end] >= '0' && error[end] <= '9') { ++end; }
                if (end > at + 6) { cause += ", code " + error.substr(at + 6, end - at - 6); }
            }
        } else if (error.find("write to temp file") != std::string::npos) {
            cause = "the write failed part way";
        } else if (error.find("cannot create directory") != std::string::npos) {
            cause = "the settings folder could not be made";
        }
        cascade::core::diagWarnf("config: the settings could not be saved (%s); trying again, with a longer wait each time", cause.c_str());
    }
}

bool EngineService::retryHeld(double nowS) {
    if (failureFresh_) {
        failureFresh_ = false;
        double wait = kConfigDebounceS;
        for (int i = 0; i < failures_ && wait < kConfigRetryCapS; ++i) { wait *= 2.0; }
        if (wait > kConfigRetryCapS) { wait = kConfigRetryCapS; }
        retryAtS_ = nowS + wait;
    }
    return nowS < retryAtS_;
}

void EngineService::maybeSave(double nowS) {
    // A DAMAGED SETTINGS FILE THAT COULD NOT BE KEPT ASIDE is never saved over: the writer was told so at
    // start-up, and there is nothing to ask for.
    if (writer_.writesForbidden()) { return; }
    const bool held = retryHeld(nowS);
    std::uint64_t edges = 0;
    const cascade::core::AppConfig cur = engine_.configSnapshot(&edges);
    const std::string curKey = comparable(cur);
    if (curKey == savedKey_) {
        lastChangeS_ = -1.0;  // clean again (e.g. change was undone)
        if (edges > edgeRequested_) { edgeRequested_ = edges; }
        return;
    }
    // RULE R, THE EDGE OF A DATA SWITCH IS SAVED AT ONCE (brief 80): a snapshot that carries a switch edge no save has carried yet (Usage reporting or Diagnostics clicked on or off)
    // is requested now, not after the debounce window - the file must not keep the earlier period's pending usage record, or an "enabled" flag, for the seconds between the click and
    // a periodic save (a crash in that gap would send them at the next start). A write that fails falls back to the debounce and the back-off below.
    if (edges > edgeRequested_ && !held) {
        edgeRequested_ = edges;
        requestSave(cur);
        lastChangeS_ = -1.0;
        return;
    }
    if (lastChangeS_ < 0.0 || curKey != pendingKey_) {
        // First difference, or the state moved again: restart the debounce window so a burst of changes
        // writes once, when it stops.
        pendingKey_ = curKey;
        lastChangeS_ = nowS;
        return;
    }
    if (!held && nowS - lastChangeS_ >= kConfigDebounceS) {
        // THE REQUEST NEVER BLOCKS (core/config_writer.hpp). lastChangeS_ resets optimistically: if the
        // write goes on to fail, savedKey_ stays stale (pollWriter advances it on success only), so the very
        // next look reads "different" again and starts a fresh debounce window.
        requestSave(cur);
        lastChangeS_ = -1.0;
    }
}

void EngineService::saveNow() {
    // A save that must be CURRENT (the first, the final): the engine hands over its half as it is now, not as
    // the last pass left it. Only ever called with the control thread not running (before it starts, after
    // the quiesce joined it).
    // A control thread that was LET GO (Engine::controlAbandoned) is inside a call that does not return and still owns the engine's state: the snapshot it last published is saved.
    if (!engine_.controlAbandoned()) { engine_.publishConfig(); }
    requestSave(engine_.configSnapshot());
}

void EngineService::requestSave(const cascade::core::AppConfig& cfg) {
    lastRequested_ = cfg;
    // A writer told not to write (a damaged file that could not be kept aside) drops the request: not counted
    // as a save, so the run's last line never claims one that was refused.
    if (!writer_.writesForbidden()) { saves_.fetch_add(1); }
    writer_.requestAsync(options_.configPath, cascade::core::ConfigStore::serialize(cfg));
}

// ---------------------------------------------------------------------------------------------------
// 5. THE STOP: the window's teardown (app_window.cpp, run() from "beginShutdown" to the drain,
// :2149-2301), statement for statement. This order has been broken before - the 0.99.84 merge lost whole
// statements from it and found them only by running tests - so each line says why it is where it is.
//
//   close wait off   NO SOUND CARD CLOSE IS WAITED FOR FROM HERE ON: each is handed to its own thread and
//                    left there, so a card whose close hangs cannot spend the budget the radios' destroy
//                    below is inside                                                          [:2161]
//   quiesce          the servers first of all, the control thread joined, the TRANSMITTER (a keyed radio
//                    cannot wait), the GPS reader and its last poll, both recordings finalised [:2170]
//   (window only)    the plugin report, the crash-report sweep's stop, the feature-request senders:
//                    the window's, none here                                                  [:2177-2202]
//   final save       unconditional: guarantees the file matches the final state even when the debounce
//                    never fired. BEFORE the pipeline stops, so the snapshot reads live state; and the
//                    clean-exit flag is deliberately still FALSE - a death during the pipeline join is a
//                    death                                                                    [:2203]
//   stop             the bookmark flush, the pipeline stopped and joined - where the bounded driver waits
//                    are spent and the 120 s CAT freeze happened                              [:2222]
//   release          THE PLUGINS COME DOWN HERE, BEFORE THE CLEAN-EXIT MARKER (master 0.99.60; a merge
//                    once put them after it and test_clean_exit_marker found out): a plugin's destroy()
//                    is third-party code that can wedge, and a marker written before it already said
//                    "clean". The patch's radios first, the plugins destroyed, the modules unmapped last
//                                                                                             [:2234]
//   marker           AFTER the last of the third-party code. It REWRITES THE SNAPSHOT THE FINAL SAVE JUST
//                    ASKED FOR with one field changed, rather than publishing again: a second snapshot
//                    would re-derive every value at a moment when the session is half torn down (the
//                    usage report's clock, the source's live state)                           [:2260-2272]
//   last save        THE LAST SAVE MUST BE GIVEN A REAL CHANCE TO LAND, OR BE SEEN NOT TO: the one place
//                    that WAITS, bounded (ConfigWriter::kSaveBound, charged in the shutdown budget) and
//                    abandoned, with a line in the log, past the bound; the deadline is taken BEFORE this
//                    wait so what it leaves is what the drain gets                            [:2284-2297]
//   drain            the two lists' last saves and the takes' files, against the SAME deadline [:2301]
// ---------------------------------------------------------------------------------------------------
void EngineService::stop() {
    if (stopped_) { return; }
    stopped_ = true;

    // The merges a click started on a worker (brief 83) land before the final saves are written.
    engine_.consentFlush();

    // THE KEEPER THREAD, if there is one, first of all: from here the writer and the keeper's memory are this thread's alone.
    stopKeeper();

    // ONE WHOLE PASS (ServiceOptions::finalPass), while the control thread still runs and nothing has been quiesced: what an interface submitted last
    // - the window's last half of the settings - is applied by it, and the final-state save below holds it. Bounded.
    if (options_.finalPass) { (void)engine_.runPassNow(kFinalPassBound); }

    cascade::source::SoundCardSource::setCloseWaitEnabled(false);

    // A bounded run that asked for the enforcement diagnostic and has no interface to hand over its plugin half (ServiceOptions::pluginStatusReport).
    if (options_.pluginStatusReport) { engine_.requestPluginStatusReport(); }

    engine_.shutdownQuiesce();

    // THE CONTROL THREAD WAS LET GO (Engine::stopControlThread, kControlAbandonWait): it is inside a call that does not return - 0.99.120 field report, 35 s inside the system's shell,
    // the quit 67 s in its join. What the pass still owns is skipped (the receiver's stop and the plugins' release; saveNow() saves the snapshot the engine last published instead of
    // publishing a fresh one); what needs nothing of it is done below as ever - the clean-exit marker (the person asked for this quit) and the save waited for within its bound - and
    // the process then ends (endAfterAbandon) instead of the drain.
    const bool abandoned = engine_.controlAbandoned();
    if (persistent()) { saveNow(); }

    // The deliberate wedge in the place the real one lives: the stretch around the receiver's stop, where the bounded driver waits are spent. A bounded
    // run's test seam only (ServiceOptions::shutdownStallMs); printed so a test can prove the process is inside it.
    if (options_.shutdownStallMs > 0) { wedge("shutdown-stall", "the teardown", options_.shutdownStallMs); }

    if (!abandoned) {
        phase(cascade::core::breadcrumb::Phase::ShutdownStoppingReceiver);
        engine_.shutdownStop();

        phase(cascade::core::breadcrumb::Phase::ShutdownUnloadingPlugins);
        engine_.shutdownRelease();
    }

    // The deliberate wedge in THIS stage - the one the plugins' own code runs in. A bounded run's test seam
    // only (ServiceOptions::unloadStallMs); printed so a test can prove the process is inside it before it
    // kills it.
    if (options_.unloadStallMs > 0) { wedge("unload-stall", "the plugin unload", options_.unloadStallMs); }

    phase(cascade::core::breadcrumb::Phase::ShutdownWritingMarker);
    engine_.markCleanExit();
    if (persistent()) {
        cascade::core::AppConfig marked = lastRequested_;
        marked.telemetryCleanExit = true;
        requestSave(marked);
    }

    const auto drainDeadline = std::chrono::steady_clock::now() + cascade::gui::ConfigWriter::kSaveBound;
    if (persistent()) {
        if (writer_.finishOrAbandon(cascade::gui::ConfigWriter::kSaveBound)) {
            if (writer_.lastOk()) {
                savedKey_ = comparable(lastRequested_);
            } else {
                std::fprintf(stderr, "%s: %s\n", options_.label.c_str(), writer_.lastError().c_str());
            }
        } else {
            cascade::core::diagLogf("config: final save abandoned - the disk did not answer within %lld ms",
                                    static_cast<long long>(cascade::gui::ConfigWriter::kSaveBound.count()));
        }
    }

    if (abandoned) {
        endAfterAbandon();
        return;
    }
    engine_.shutdownDrain(drainDeadline);
}

// THE PROCESS ENDS HERE when the control thread was let go (stop(), above): the teardown that needs it cannot run, the settings are saved and the marker written, and the
// Engine must not be destroyed under the thread. The sentinel's last phase is set so the run reads as a finished one (it was ended on purpose: the person asked to quit).
void EngineService::endAfterAbandon() {
    cascade::core::diagLogf("engine: the quit goes on without the control thread: settings saved, process ended");
    phase(cascade::core::breadcrumb::Phase::Finished);
    if (options_.abandonedEnd) {
        options_.abandonedEnd(0);
        return;
    }
    ShutdownGuard::endProcess(0);
}

}  // namespace cascade::engine
