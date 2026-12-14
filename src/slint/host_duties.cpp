// The Slint host's housekeeping; see host_duties.hpp for what it is, what it mirrors and what it leaves out.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "host_duties.hpp"
#include "user_wait.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>

#include "core/app_commands.hpp"
#include "core/config_halves.hpp"
#include "core/config_lock.hpp"
#include "core/console_close.hpp"
#include "core/crash_handler.hpp"
#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/i18n.hpp"
#include "core/radio_message.hpp"
#include "core/utf8_text.hpp"
#include "core/package_identity.hpp"
#include "core/sentinel.hpp"
#include "core/telemetry.hpp"   // kHomepageUrl
#include "desk_logic.hpp"       // addressOk, and the system's opener off Windows

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#else
#include <unistd.h>
#endif

namespace foxsdr::slinthost {

namespace core = cascade::core;

namespace {

bool samePolicy(const core::UploadPolicyState& a, const core::UploadPolicyState& b) {
    return a.recent == b.recent && a.windowStart == b.windowStart && a.windowCount == b.windowCount && a.blockedUntil == b.blockedUntil;
}

// The phrase for the size of an offered installer, as the ImGui banner words it (drawUpdateBanner).
std::string sizeNote(std::uint64_t bytes) {
    return cascade::core::formatText(cascade::i18n::tr("%.1f MB, verified against its published checksum before anything runs"), static_cast<double>(bytes) / 1.0e6);
}

#if defined(_WIN32)
// THE DOWNLOADED INSTALLER, STARTED THE WAY THE FOXSDR WINDOW STARTS IT (app_window.cpp launchInstaller, gui/shell_open.*), and not
// through those: this program links none of the GUI library. ShellExecute rather than CreateProcess, because the installer asks for
// elevation through its manifest and only the shell shows that prompt; the call does not return until the prompt has been answered, so
// the caller runs it on a worker. The path is WIDENED THE WAY IT WAS NARROWED (core::downloadUpdate returns fs::path::string(), which
// MSVC narrows through the ANSI code page): a byte-for-byte copy into wchar_t made "Install now and restart" fail for every account
// whose profile folder is not plain ASCII (the 2026-09-24 fix, gui/shell_open.hpp installerPathWide). COM is initialised on the worker
// as the shell's extensions may need it. EMPTY path text, or a path that cannot be decoded, is "could not start", not a launch of nothing.
bool shellOpenInstaller(const std::string& path) {
    std::wstring wide;
    try {
        wide = std::filesystem::path(path).wstring();
    } catch (...) {
        return false;
    }
    if (wide.empty()) { return false; }
    // F1 (security review R1, 0.99.114): re-hash the file through a handle that stays open - nobody can replace it - until the shell has started it; a file that is not the
    // one core::downloadUpdate verified is "could not start" (core/updater.hpp InstallerHold).
    core::InstallerHold hold;
    std::string holdError;
    if (!core::holdVerifiedInstaller(path, hold, holdError)) { return false; }
    const HRESULT com = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    // The worker exits after this call; finish any asynchronous shell activation first.
    sei.fMask = SEE_MASK_NOASYNC;
    sei.lpVerb = L"open";
    sei.lpFile = wide.c_str();
    sei.nShow = SW_SHOWNORMAL;
    const bool started = ::ShellExecuteExW(&sei) != FALSE;
    if (SUCCEEDED(com)) { ::CoUninitialize(); }
    return started;
}

// An address handed to the shell, as the Updates section's own key does (system_publish.cpp openUrl). openAddress has already held it to https; a byte
// outside printable ASCII is refused, so widening byte for byte cannot change what is opened.
bool shellOpenAddress(const std::string& url) {
    for (const char c : url) {
        if (static_cast<unsigned char>(c) > 0x7e) { return false; }
    }
    const std::wstring wide(url.begin(), url.end());
    return foxsdr::slintwait::openWithShell(wide);
}
#endif

}  // namespace

// ---- who this program is ----------------------------------------------------------------------------------------------------
std::string programLine(const std::string& version) {
    return std::string("program: ") + kProgramId + " (" + kProgramExe + " " + version + ")";
}

// ---- the bounded run --------------------------------------------------------------------------------------------------------
std::string BoundedRun::exitLine(int exitCode) const {
    return std::string("foxsdr-slint: bounded run: ") + std::to_string(ticks_) + " of " + std::to_string(frames_) + " ticks, exit " +
           std::to_string(exitCode);
}

// ---- the settings file's lock -----------------------------------------------------------------------------------------------
// The shape core/config_lock.cpp's holder writes and its reader accepts: "role=<name> pid=<n>\n", the role a short run of [a-z-].
unsigned long holderPid(const std::string& text) {
    const std::size_t roleAt = text.find("role=");
    const std::size_t pidAt = text.find(" pid=");
    if (roleAt != 0 || pidAt == std::string::npos || pidAt < 5) { return 0; }
    const std::string role = text.substr(5, pidAt - 5);
    if (role.empty() || role.size() > 32) { return 0; }
    for (const char c : role) {
        if (!((c >= 'a' && c <= 'z') || c == '-')) { return 0; }
    }
    char* end = nullptr;
    return std::strtoul(text.c_str() + pidAt + 5, &end, 10);
}

unsigned long currentProcessId() {
#if defined(_WIN32)
    return static_cast<unsigned long>(::GetCurrentProcessId());
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

LockReport lockReportFor(bool asked, bool accepted, const std::string& refusal, const std::string& holderText, unsigned long ownPid) {
    LockReport r;
    if (!asked) { return r; }
    if (!accepted) {
        r.state = LockState::Refused;
        r.sentence = refusal;
        return r;
    }
    const unsigned long pid = holderPid(holderText);
    if (pid == 0) {
        r.state = LockState::Unknown;
    } else {
        r.state = pid == ownPid ? LockState::Held : LockState::Elsewhere;
    }
    return r;
}

std::string lockLine(const LockReport& report) {
    switch (report.state) {
        case LockState::NotTaken: return "not taken (a bounded run, or a run with no settings file)";
        case LockState::Held: return "held by this window";
        case LockState::Elsewhere: return "held by another FoxSDR program; this window carries on without it";
        case LockState::Unknown: return "asked for; who holds it could not be read";
        case LockState::Refused: return "refused: " + report.sentence;
    }
    return std::string();
}

std::string readLockHolder(const std::string& configPath) {
    if (configPath.empty()) { return std::string(); }
    std::ifstream in(std::filesystem::path(core::ConfigLock::lockPathFor(configPath)), std::ios::binary);
    if (!in) { return std::string(); }
    char buf[128] = {0};
    in.read(buf, sizeof(buf) - 1);
    return std::string(buf, static_cast<std::size_t>(in.gcount()));
}

// ---- the About text ---------------------------------------------------------------------------------------------------------
std::string aboutText(const AboutFacts& f) {
    std::string t = "The Slint window over the FoxSDR engine.\n";
    t += "Version: " + f.version + "\n";
    t += std::string("Program: ") + kProgramId + " (" + kProgramExe + ")\n";
    t += "Settings file: " + (f.configPath.empty() ? std::string("none: this run keeps no settings file") : f.configPath) + "\n";
    t += "Diagnostics folder: " + (f.diagnosticsDir.empty() ? std::string("none: this run does not write diagnostics") : f.diagnosticsDir) + "\n";
    t += "Settings lock: " + lockLine(f.lock);
    return t;
}

// ---- the decisions ----------------------------------------------------------------------------------------------------------
UpdatePlan updatePlanFor(bool bounded, bool manifestSeam, bool packaged, bool userEnabled, bool storeSeam) {
    if (bounded && !manifestSeam && !(storeSeam && packaged)) { return UpdatePlan::Hermetic; }
    switch (core::updateCheckDisposition(packaged, userEnabled)) {
        case core::UpdateCheckDisposition::OffByChoice: return UpdatePlan::OffByChoice;
        // The Store is asked in a real session, and in a bounded run only through its canned answer.
        case core::UpdateCheckDisposition::AskStore: return (!bounded || storeSeam) ? UpdatePlan::StoreAsk : UpdatePlan::StoreDeferred;
        case core::UpdateCheckDisposition::Run: break;
    }
    return UpdatePlan::Run;
}

const char* updatePlanLine(UpdatePlan plan) {
    switch (plan) {
        case UpdatePlan::Run: return "update: asking foxsdr.com whether a newer FoxSDR exists";
        case UpdatePlan::OffByChoice: return "update: asking nobody (the Updates tick is off)";
        case UpdatePlan::StoreDeferred:
            return "update: this copy came from the Microsoft Store and this is a bounded run, so nobody is asked (foxsdr.com never is)";
        case UpdatePlan::StoreAsk: return "update: this copy came from the Microsoft Store; asking the Store (foxsdr.com never is)";
        case UpdatePlan::Hermetic: return "update: not asking (a bounded run stays hermetic)";
    }
    return "";
}

SweepPlan sweepPlanFor(bool diagnosticsEnabled, const std::string& diagnosticsDir) {
    if (!diagnosticsEnabled) { return SweepPlan::OffBySwitch; }
    if (diagnosticsDir.empty()) { return SweepPlan::NoFolder; }
    return SweepPlan::Armed;
}

const char* sweepPlanLine(SweepPlan plan) {
    switch (plan) {
        case SweepPlan::Armed: return "crash upload: armed (it starts when the engine has published its first facts)";
        case SweepPlan::OffBySwitch: return "crash upload: off (the Diagnostics switch is off)";
        case SweepPlan::NoFolder: return "crash upload: off (this run may not write diagnostics)";
    }
    return "";
}

// ---- the update card --------------------------------------------------------------------------------------------------------
// THE MICROSOFT STORE COPY'S BANNER (drawStoreUpdateBanner): the words are the classic window's. Red for a package marked mandatory in Partner Center, amber otherwise.
// The key asks again after a cancel or a failure: Windows' own dialog is the confirmation, so there is no second one here.
UpdateCardModel storeCardFor(const UpdateView& v) {
    UpdateCardModel c;
    if (!v.enabled || v.dismissed) { return c; }
    if (!v.storeOffered && !v.storeInstallPending && !v.storeInstallDone) { return c; }
    c.shown = true;
    c.critical = v.storeMandatory;
    c.headline = v.storeMandatory ? std::string(cascade::i18n::tr("Important FoxSDR update available from the Microsoft Store"))
                                  : std::string(cascade::i18n::tr("FoxSDR update available from the Microsoft Store"));
    bool offerKey = v.storeOffered && !v.storeInstallPending;
    if (v.storeInstallPending) {
        c.note = std::string(cascade::i18n::tr("Waiting for Windows...")) + "\n" +
                 cascade::i18n::tr("Windows shows its own dialogs for the download and the install - answer them to carry on.");
    } else if (v.storeInstallDone) {
        switch (v.storeOutcome.result) {
            case core::StoreInstallResult::Installed:
                c.note = cascade::i18n::tr("Windows reports the update installed. If FoxSDR is still open, close it and open it again to run the new version.");
                offerKey = false;
                break;
            case core::StoreInstallResult::Cancelled: c.note = cascade::i18n::tr("You cancelled the update, so nothing was changed."); break;
            case core::StoreInstallResult::NothingToInstall:
                c.note = cascade::i18n::tr("The Microsoft Store has no update to install now.");
                offerKey = false;
                break;
            case core::StoreInstallResult::Failed: {
                std::string reason = v.storeOutcome.reasonKey != nullptr ? std::string(cascade::i18n::tr(v.storeOutcome.reasonKey)) : std::string();
                if (!v.storeOutcome.detail.empty()) { reason += reason.empty() ? v.storeOutcome.detail : " (" + v.storeOutcome.detail + ")"; }
                c.error = core::formatText(cascade::i18n::tr("could not install: %s"), reason.c_str());
                break;
            }
        }
    }
    if (offerKey) {
        // Why the last press did nothing (refusedWhileKeyed). With the key offered nothing else writes v.error: a failed check shows no card.
        if (c.error.empty()) { c.error = v.error; }
        c.primary = cascade::i18n::tr("Install from the Microsoft Store");
        const std::string hint = cascade::i18n::tr("Windows will ask you to confirm, and FoxSDR may close while the update installs.");
        c.note = c.note.empty() ? hint : c.note + "\n" + hint;
    }
    return c;
}

// ---- the team message card ----------------------------------------------------------------------------------------------------
TeamMessageModel teamMessageFor(bool enabled, bool packaged, const std::vector<core::TeamMessage>& messages, const std::vector<std::string>& seen,
                                const std::string& language) {
    TeamMessageModel m;
    if (!enabled || packaged) { return m; }
    for (const core::TeamMessage& t : messages) {
        if (std::find(seen.begin(), seen.end(), t.id) != seen.end()) { continue; }
        if (!m.shown) {
            m.shown = true;
            m.id = t.id;
            m.date = t.date;
            m.lines = core::teamMessageLines(t, language);   // the catalogue in use's own translation, else the English (core/updater.hpp): the one rule both windows share
            m.important = t.important;
        } else {
            ++m.more;
        }
    }
    return m;
}

std::vector<std::string> seenAfterCheck(const std::vector<std::string>& seen, const std::vector<core::TeamMessage>& messages) {
    std::vector<std::string> kept;
    for (const std::string& id : seen) {
        for (const core::TeamMessage& m : messages) {
            if (m.id == id) { kept.push_back(id); break; }
        }
    }
    return kept;
}

RadioMessageModel radioMessageFor(bool enabled, bool packaged, const std::vector<core::RadioMessage>& messages, const std::vector<core::KnownRadio>& radios,
                                  const std::vector<std::string>& seen) {
    RadioMessageModel m;
    const core::RadioMessagePopup p = core::radioMessagePopupFor(enabled, packaged, messages, radios, seen);
    if (!p.shown) { return m; }
    m.shown = true;
    m.id = p.id;
    m.date = p.date;
    m.text = p.text;
    // "For your radio: NESDR Smart v5, serial ending 1B2C" - the model and the last four characters, nothing else about it
    m.radio = core::formatText(cascade::i18n::tr("For your radio: %s, serial ending %s"), p.model.c_str(), p.serialTail.c_str());
    return m;
}

std::vector<std::string> seenAfterCheck(const std::vector<std::string>& seen, const std::vector<core::TeamMessage>& messages,
                                        const std::vector<core::RadioMessage>& radioMessages) {
    std::vector<std::string> kept = seenAfterCheck(seen, messages);
    for (const std::string& id : seen) {
        if (std::find(kept.begin(), kept.end(), id) != kept.end()) { continue; }
        for (const core::RadioMessage& m : radioMessages) {
            if (m.id == id) { kept.push_back(id); break; }
        }
    }
    // keep the order the list had (oldest first)
    std::vector<std::string> ordered;
    for (const std::string& id : seen) {
        if (std::find(kept.begin(), kept.end(), id) != kept.end() && std::find(ordered.begin(), ordered.end(), id) == ordered.end()) { ordered.push_back(id); }
    }
    return ordered;
}

std::vector<std::string> seenWith(std::vector<std::string> seen, const std::string& id) {
    if (std::find(seen.begin(), seen.end(), id) == seen.end()) { seen.push_back(id); }
    while (seen.size() > core::AppConfig::kMaxMessagesSeen) { seen.erase(seen.begin()); }
    return seen;
}

UpdateCardModel updateCardFor(const UpdateView& v) {
    UpdateCardModel c;
    // HIDDEN, as drawUpdateBanner hides it: the Updates tick is off, "Not now" was pressed, a Store copy (its own banner), or nothing
    // newer is offered. A failed CHECK is never shown either: the user did not ask.
    //
    // THE KILL SWITCH (field-early-warning, docs 6.63): a release the service has WITHDRAWN is never offered (`newer` is false for it, and
    // `offerWithdrawn` is checked here too so a stale copy of the answer cannot talk this card into offering one), and a RUNNING copy that was
    // withdrawn is told so, in the warning tone, with the way out: the update when a good build is offered, foxsdr.com when none is yet. The
    // sentences are plain English on purpose, as in drawUpdateBanner: a safety notice must not wait for the catalogues to be translated.
    const bool offered = v.info.newer && !v.info.offerWithdrawn;
    const bool recall = v.info.runningWithdrawn;
    if (v.packaged) { return storeCardFor(v); }
    if (!v.enabled || v.dismissed || (!offered && !recall)) { return c; }
    c.shown = true;
    c.withdrawn = recall;
    std::string advice;
    if (recall) {
        advice = offered ? cascade::core::formatText("We recommend updating to FoxSDR %s.", v.info.version.c_str())
                         : std::string("A fixed version is not ready. foxsdr.com has it when it is.");
        c.headline = cascade::core::formatText("FoxSDR %s has been withdrawn: the FoxSDR team found a problem with it.", v.runningVersion.c_str());
        if (!offered) {
            // Nothing to download: the sentence and "Not now" (the card's own key), no primary. The Updates section carries Open foxsdr.com.
            c.note = advice;
            c.error = v.error;
            return c;
        }
    }
    c.critical = v.info.critical;
    // Amber for an ordinary update, red for one that fixes a build which could not do its job: the server's `critical` flag.
    if (!recall) c.headline = v.info.critical ? cascade::core::formatText(cascade::i18n::tr("Important update: FoxSDR %s"), v.info.version.c_str()) : cascade::core::formatText(cascade::i18n::tr("%s is available"), ("FoxSDR " + v.info.version).c_str());
    // WHAT IT FIXES, in the author's words, for every release between the one running and the one offered: a version, then its lines.
    for (const core::ReleaseNote& n : v.info.notes) {
        c.notes.push_back(n.version + (n.critical ? std::string(cascade::i18n::tr("  (important)")) : std::string()));
        for (const std::string& line : n.notes) { c.notes.push_back(line); }
    }
    if (!v.installerHere) {
        c.note = cascade::i18n::tr("Download the update from foxsdr.com.");
        c.primary = cascade::i18n::tr("Open foxsdr.com");
    } else {
        switch (v.stage) {
            case UpdateStage::Idle:
                c.primary = cascade::i18n::tr("Download update");
                if (v.info.sizeBytes > 0) { c.note = sizeNote(v.info.sizeBytes); }
                break;
            case UpdateStage::Downloading:
                c.primary = cascade::i18n::tr("Downloading...");
                c.progress = std::clamp(v.progress, 0.f, 1.f);
                break;
            case UpdateStage::Ready:
                // Downloaded AND verified. Running it closes this window, which the key says outright: an installer cannot replace a
                // binary that is still running.
                c.primary = cascade::i18n::tr("Install now and restart");
                c.note = cascade::i18n::tr("Downloaded and verified.");
                break;
            case UpdateStage::Installing: c.primary = cascade::i18n::tr("Starting the installer..."); break;
            case UpdateStage::SetupRunning:
                c.primary = cascade::i18n::tr("Show the setup window");
                c.note = cascade::i18n::tr("The FoxSDR update setup is already running.");
                if (v.setupShowFailed) { c.note += std::string("\n") + cascade::i18n::tr("Windows did not bring it to the front. Click it on the taskbar."); }
                break;
        }
    }
    if (recall) { c.note = c.note.empty() ? advice : advice + "\n" + c.note; }
    c.error = v.error;
    return c;
}

// ---- the duties -------------------------------------------------------------------------------------------------------------
HostDuties::HostDuties(DutyWorld& world, std::function<void()> requestClose)
    : w_(world), requestClose_(std::move(requestClose)),
      setupWatch_([this] { return w_.updateSetupRunning(); }, [this](const std::vector<unsigned long>& pids) { return w_.updateSetupShow(pids); }) {}

void HostDuties::start(const DutyStart& s) {
    cfg_ = s;
    const bool bounded = s.frames >= 0;

    // WHO THIS IS, in the log first (the ring is what a report carries) and on stderr.
    const std::string program = programLine(s.version);
    w_.say(program);
    w_.diag(program);
    w_.say("settings: " + (s.configPath.empty() ? std::string("no settings file (a hermetic run)") : s.configPath));
    w_.say("diagnostics: " + (s.diagnosticsDir.empty() ? std::string("no folder (this run may not write diagnostics)") : s.diagnosticsDir));
    w_.say("lock: " + lockLine(s.lock));

    // THE WINDOW'S HALF OF THE SETTINGS, from the table, not from a file (app_window.cpp ~652-690: only when there is a settings file and the
    // engine loaded it; a hermetic run keeps the member defaults, which are AppConfig's).
    iface_ = core::AppConfig{};
    ifaceServed_ = false;
    if (!s.configPath.empty() && s.configLoaded) {
        std::string document;
        if (!w_.fact("fact.config.interface", document) || document.empty()) {
            w_.say("settings: the engine did not serve the interface's half of them; the defaults stand and nothing is handed back");
        } else {
            core::AppConfig parsed;
            std::string error;
            if (core::parseInterfaceHalf(document, parsed, error)) {
                iface_ = parsed;
                ifaceServed_ = true;
            } else {
                w_.say("settings: the interface's half of them could not be read (" + error + "); the defaults stand and nothing is handed back");
            }
        }
    }
    {
        std::string holder;
        secondCopy_ = w_.fact("fact.consent.holder", holder) && holder == "0";
        (void)w_.fact("fact.consent.generation", consentGeneration_);
        if (secondCopy_) { w_.say("settings: another FoxSDR program holds the settings lock; this copy keeps usage reporting and diagnostics off for its whole run"); }
    }
    // The crash-upload limiter's memory, VALIDATED rather than trusted (diagnosticsStartup): it is user-editable text on disk, and the one
    // thing it controls is how much this machine may send.
    crashState_ = core::decodePolicyState(iface_.crashUploadRecent, iface_.crashUploadWindowStart, iface_.crashUploadWindowCount,
                                          iface_.crashUploadBlockedUntil);
    crashAtStart_ = crashState_;

    // The last run's marker was false: the ImGui window opens its "did not close normally" offer here. This window says so in the log, and raises the
    // offer as a sheet (gaps1_publish: offerDiagnostics, from main.cpp).
    if (s.lastRunUnclean) {
        w_.say(std::string("the last run did not end normally") +
               (iface_.diagnosticsEnabled ? "; the offer to send a report is raised" : ""));
    }

    // THE USER'S DIAGNOSTICS CHOICES, applied the way run() applies them (applyDiagnosticsEnabled): boot armed capture from the stored
    // switch with the minidump off ("a dump is process memory and is never armed on a guess"); this adds the user's minidump choice.
    w_.applyDiagnosticsSwitches(iface_.diagnosticsEnabled, iface_.diagnosticsMinidump);

    // WHICH STEPS OF AN UPDATE HAPPEN (0.99.118, core/health_events.hpp UpdateStep; counted only behind both switches): the first is that nobody will be told
    // of a newer version, because the tick is off. A copy without the settings lock keeps everything off and says nothing.
    if (!secondCopy_ && !iface_.updateCheckEnabled) { core::health::noteUpdateStep(core::health::UpdateStep::Off); }

    // THE UPDATE CHECK, once (app_window.cpp ~1405).
    const bool canned = w_.manifestSeam();
    const UpdatePlan plan = updatePlanFor(bounded, canned, w_.inPackage(), iface_.updateCheckEnabled && !secondCopy_, w_.storeSeam());
    // (With the canned answer set, "asking foxsdr.com" would be a lie: the answer is a file and foxsdr.com is not asked.)
    w_.say(plan == UpdatePlan::Run && canned ? "update: reading the canned answer of FOXSDR_FAKE_UPDATE_MANIFEST; foxsdr.com is not asked"
                                             : updatePlanLine(plan));
    if (plan == UpdatePlan::Run) { startUpdateCheck(); }
    if (plan == UpdatePlan::StoreAsk) { startStoreCheck(); }

    // THE CRASH SWEEP, armed here and started by the first poll that can say whose install id it carries (app_window.cpp ~1444).
    const SweepPlan sweep = sweepPlanFor(iface_.diagnosticsEnabled && !secondCopy_, s.diagnosticsDir);
    w_.say(sweepPlanLine(sweep));
    sweepArmed_ = sweep == SweepPlan::Armed;

    w_.diag(bounded ? "event loop starting (bounded)" : "event loop starting (interactive)");
    w_.phase(core::breadcrumb::Phase::CreatingWindow);
}

void HostDuties::windowUp() { w_.phase(core::breadcrumb::Phase::AwaitingFirstFrame); }

void HostDuties::poll(const TickInput& in) {
    // THE HEARTBEAT of the sentinel's page: the host's frame loop is its ONE writer (core/breadcrumb.hpp). What else is going on is mirrored
    // from the state each tick, and about every five seconds one non-blocking look at whether the watcher is still there.
    w_.beat();
    w_.radioOpening(in.deviceOpening);
    if (ticks_ % kSentinelPollEveryTicks == 0) { w_.sentinelPoll(); }
    ++ticks_;

    // THE CONSOLE'S CLOSE REQUEST (Ctrl+C, Ctrl+Break, its window closing): boot installed the handler for a real session, and it only ASKS
    // for the close; it is the frame loop that ends. Once.
    if (!closeAsked_ && w_.consoleCloseRequested()) {
        closeAsked_ = true;
        w_.say("the console asked for the close (Ctrl+C, Ctrl+Break or its window closing); closing");
        requestClose_();
    }

    // The two senders: a worker that has finished is collected, and a terminal state's cooldown ends (nothing here blocks).
    w_.sendersPoll(w_.nowEpoch());

    if (ticks_ % kConsentFollowEveryTicks == 0) { followConsent(); }
    if (sweepArmed_ && !sweepRunning_) { trySweepStart(); }
    pollUpdate();
    // A radio found since the popup was last worked out (plugged in after the start-up scan) may be the one a message is for.
    if (core::radiomessage::generation() != radioGen_) { refreshCard(); }
    // THE LANGUAGE CHANGED while the program runs (the settings page applies it between ticks): the team message card is worked out again in the catalogue now in use, so it
    // follows without a restart. The id, and so Seen, does not change with it.
    if (cascade::i18n::current() != teamLanguage_) { refreshCard(); }
    // A saved half the coalescing gap held back goes now that the gap has passed (saveInterfaceHalf).
    if (halfHeld_ && ticks_ - halfSentTick_ >= kInterfaceSendGapTicks) { (void)sendHeldHalf(); }
}

// TWO RUNNING COPIES (brief 83): the engine that holds the settings lock follows a switch another copy turned OFF or ON (the disk is the truth), and says so through fact.consent.generation. This window
// then does what its own click would have done: the Diagnostics switch moves the capture, the log, the sentinel and the sweep (diagnosticsChanged), the update-check switch moves the check
// (updateSettingChanged). Nothing is sent back: the engine already holds the same values.
void HostDuties::followConsent() {
    std::string generation;
    if (!w_.fact("fact.consent.generation", generation) || generation == consentGeneration_) { return; }
    consentGeneration_ = generation;
    std::string document;
    if (!w_.fact("fact.config.interface", document) || document.empty()) { return; }
    core::AppConfig parsed;
    std::string error;
    if (!core::parseInterfaceHalf(document, parsed, error)) { return; }
    const bool diagMoved = parsed.diagnosticsEnabled != iface_.diagnosticsEnabled;
    const bool updateMoved = parsed.updateCheckEnabled != iface_.updateCheckEnabled;
    iface_.diagnosticsEnabled = parsed.diagnosticsEnabled;
    iface_.updateCheckEnabled = parsed.updateCheckEnabled;
    if (diagMoved) { diagnosticsChanged(); }
    if (updateMoved) { updateSettingChanged(); }
}

void HostDuties::trySweepStart() {
    // THE SAME anonymous id the usage report uses, and empty when usage reporting is off - because then it does not exist. A crash report
    // must not be what mints an identifier the user switched off (PRIVACY.md). Both come from the engine as facts, and a fact answers NOTHING
    // before the engine's first publish, which would read as "reporting is off" and start the sweep with an empty id for the whole run: an
    // unanswered switch is "not yet", never "off", and the next poll asks again.
    std::string enabled;
    if (!w_.fact("fact.telemetry.enabled", enabled) || enabled.empty()) { return; }
    std::string installId;
    (void)w_.fact("fact.telemetry.installId", installId);

    core::SweepParams p;
    p.crashDir = cfg_.diagnosticsDir;
    p.url = w_.crashEndpoint();
    p.installId = installId;
    p.enabled = true;
    p.state = crashState_;
    w_.sweepStart(p);
    sweepRunning_ = true;
    w_.say("crash upload: the sweep of the reports folder has started");
}

void HostDuties::startUpdateCheck() {
    if (updateAsked_) { return; }
    updateAsked_ = true;
    updatePending_ = true;
    updateError_.clear();
    // Stable ("") unless the person chose every release (0.99.88).
    w_.updateCheckStart(cfg_.version, core::updateChannelParam(iface_.updateChannel));
}

void HostDuties::startStoreCheck() {
    if (updateAsked_) { return; }
    updateAsked_ = true;
    updatePending_ = true;
    updateError_.clear();
    store_ = core::StoreUpdateCheck{};
    storeInstallDone_ = false;
    w_.diag(core::storeUpdateAskLine());
    w_.storeCheckStart();
}

void HostDuties::startStoreInstall() {
    if (storeInstallPending_ || !store_.ok || store_.updates <= 0) { return; }
    if (refusedWhileKeyed()) { return; }
    core::health::noteUpdateStep(core::health::UpdateStep::Install);
    updateError_.clear();
    storeInstallPending_ = true;
    storeInstallDone_ = false;
    storeOutcome_ = core::StoreInstallOutcome{};
    w_.diag("store update: install requested from the banner");
    w_.storeInstallStart();
    refreshCard();
}

// The Store's answers, on the same terms as foxsdr.com's: a failure goes to the error the Updates section shows, never to a banner.
void HostDuties::pollStore() {
    core::StoreUpdateCheck checked;
    if (w_.storeCheckPoll(checked)) {
        updatePending_ = false;
        if (checked.ok) {
            store_ = checked;
        } else {
            store_ = core::StoreUpdateCheck{};
            updateError_ = checked.error;
        }
        w_.say(checked.ok ? (checked.updates > 0 ? "update: the Microsoft Store has an update for this copy" : "update: the Microsoft Store has no update for this copy")
                          : "update: the Microsoft Store check failed (" + checked.error + "); nothing is shown");
        refreshCard();
    }
    core::StoreInstallOutcome installed;
    if (w_.storeInstallPoll(installed)) {
        storeInstallPending_ = false;
        storeInstallDone_ = true;
        storeOutcome_ = installed;
        refreshCard();
    }
}

void HostDuties::pollUpdate() {
    if (w_.inPackage()) { pollStore(); return; }
    if (updatePending_ && stage_ != UpdateStage::Downloading) {
        core::UpdateCheckOutcome checked;
        if (w_.updateCheckPoll(checked)) {
            updatePending_ = false;
            updateAnswered_ = checked.ok;     // featureAllowed(): a failed check is no answer
            if (checked.ok) {
                update_ = checked.info;
                {
                    // THE SEEN LIST FORGETS WHAT THE SERVICE NO LONGER CARRIES (0.99.79); saved at once.
                    const std::vector<std::string> kept = seenAfterCheck(iface_.messagesSeen, update_.messages, update_.radioMessages);
                    if (kept.size() != iface_.messagesSeen.size()) {
                        core::AppConfig half = iface_;
                        half.messagesSeen = kept;
                        (void)saveInterfaceHalf(half);
                    }
                }
                w_.say(update_.newer ? "update: FoxSDR " + update_.version + " is available"
                                     : "update: this is the newest version (the service offers " + update_.version + ")");
                // OUR OWN SETUP MAY STILL BE OPEN (core/update_setup.hpp): the one the person started last time, behind this window. Looked for only when there is an update
                // to offer and the card will say so - a copy the setup itself has just started is up to date and leaves it alone.
                // NOT WHILE THIS WINDOW IS STARTING ONE (a check asked again at that moment): the setup then found is its own, and the window is about to close for it.
                if (stage_ != UpdateStage::Installing && update_.newer && !update_.offerWithdrawn && cfg_.installerHere && iface_.updateCheckEnabled && !updateDismissed_) {
                    (void)claimRunningSetup();
                } else if (stage_ == UpdateStage::SetupRunning) {
                    leaveRunningSetup();
                }
            } else {
                // A failed check is NOT shown: the user did not ask, and a program that interrupts listening to say it could not reach a
                // server is worse than one that quietly tries again next launch.
                updateError_ = checked.error;
                w_.say("update: the check failed (" + checked.error + "); nothing is shown");
            }
            refreshCard();
        }
    }
    if (stage_ == UpdateStage::Downloading) {
        DownloadOutcome done;
        if (w_.downloadPoll(done)) {
            updatePending_ = false;
            if (done.ok) {
                readyPath_ = done.path;
                stage_ = UpdateStage::Ready;
                w_.say("update: downloaded and verified");
            } else {
                // A download failure IS shown: the user pressed a key and is waiting for it. PluginRepo's words, verbatim, which for a digest
                // mismatch name both digests - the one case where the detail matters more than the tidiness.
                stage_ = UpdateStage::Idle;
                updateError_ = done.error;
                w_.say("update: the download failed: " + done.error);
            }
        } else {
            progress_ = w_.downloadProgress();
        }
        refreshCard();
    }
    if (stage_ == UpdateStage::Installing) {
        bool started = false;
        if (w_.installerPoll(started)) {
            if (started) {
                w_.say("update: the installer was started; this window closes for it");
                if (!closeAsked_) {
                    closeAsked_ = true;
                    requestClose_();
                }
            } else {
                stage_ = UpdateStage::Ready;
                updateError_ = "could not start the installer at " + readyPath_;
                w_.say("update: " + updateError_);
                refreshCard();
            }
        }
    }
    if (stage_ == UpdateStage::SetupRunning && setupWatch_.poll(w_.nowEpoch())) {
        w_.say("update: the setup has closed");
        leaveRunningSetup();
    }
}

UpdateStage HostDuties::stageWithoutSetup() const { return readyPath_.empty() ? UpdateStage::Idle : UpdateStage::Ready; }

bool HostDuties::claimRunningSetup() {
    if (!setupWatch_.claim(w_.nowEpoch())) {
        if (stage_ == UpdateStage::SetupRunning) { leaveRunningSetup(); }
        return false;
    }
    const std::string line = setupWatch_.showFailed() ? "update: the FoxSDR update setup is already running; its window could not be brought to the front"
                                                      : "update: the FoxSDR update setup is already running; its window was brought to the front";
    w_.say(line);
    w_.diag(line);
    stage_ = UpdateStage::SetupRunning;
    updateError_.clear();
    refreshCard();
    return true;
}

void HostDuties::leaveRunningSetup() {
    setupWatch_.clear();
    stage_ = stageWithoutSetup();
    refreshCard();
}

void HostDuties::startDownload() {
    if (updatePending_ || !update_.newer || update_.offerWithdrawn) { return; }   // a withdrawn release is never downloaded
    if (claimRunningSetup()) { return; }   // it is the setup that is wanted, and a download over the .exe it runs from would fail
    core::health::noteUpdateStep(core::health::UpdateStep::Download);
    updatePending_ = true;
    stage_ = UpdateStage::Downloading;
    progress_ = 0.f;
    updateError_.clear();
    w_.say("update: downloading " + update_.version);
    w_.downloadStart(update_);
    refreshCard();
}

bool HostDuties::refusedWhileKeyed() {
    // AN UPDATE IS NEVER INSTALLED OVER A TRANSMISSION (lane E14, 2026-11-30). The key stays offered: it works once the radio is un-keyed.
    if (!w_.transmitting()) { return false; }
    updateError_ = cascade::i18n::tr("stop transmitting before installing the update");
    w_.say("update: not installed while transmitting");
    refreshCard();
    return true;
}

void HostDuties::startInstaller() {
    if (refusedWhileKeyed()) { return; }
    if (readyPath_.empty()) { return; }
    core::health::noteUpdateStep(core::health::UpdateStep::Install);   // the press, whether or not a setup is found already open
    if (claimRunningSetup()) { return; }   // never a second setup beside the first
    stage_ = UpdateStage::Installing;
    updateError_.clear();
    w_.say("update: starting the installer");
    w_.installerStart(readyPath_);
    refreshCard();
}

void HostDuties::updatePrimaryClicked() {
    if (!card_.shown) { return; }
    if (w_.inPackage()) {
        if (!card_.primary.empty()) { startStoreInstall(); }
        return;
    }
    if (!cfg_.installerHere) {
        // NO INSTALLER ON THIS PLATFORM: the key says "Open foxsdr.com" and it does that, as the classic window's does (gui/app_window_updates.cpp). Until
        // 0.99.118 the press only wrote a log line. A bounded run opens nothing (SystemPublisher::openUrl's rule). The diagnostics line carries no address.
        if (card_.primary.empty()) { return; }   // a withdrawn copy with nothing to offer shows no key
        core::health::noteUpdateStep(core::health::UpdateStep::Download);   // here this key is how the update is downloaded
        const std::string address = core::kHomepageUrl;
        if (cfg_.frames >= 0) {
            w_.say("update: bounded run - not opening " + address);
        } else if (w_.openAddress(address)) {
            w_.say("update: opened " + address + " in the system's browser; the download is there");
            w_.diag("update: the download page was handed to the system's browser");
        } else {
            w_.say("update: " + address + " could not be opened on this computer; the download is there");
            w_.diag("update: the download page could not be handed to the system's browser");
        }
        return;
    }
    if (stage_ == UpdateStage::Idle) {
        startDownload();
    } else if (stage_ == UpdateStage::Ready) {
        startInstaller();
    } else if (stage_ == UpdateStage::SetupRunning) {
        // "Show the setup window": looked for again and brought forward. If it has just closed, the card goes back to what it offered before, and this press starts nothing.
        (void)claimRunningSetup();
    }
    // Downloading and Installing have no key to press: the bar and the launch answer on their own.
}

bool HostDuties::offerOnCard() {
    if (!card_.shown) { return false; }
    return w_.inPackage() ? store_.ok && store_.updates > 0 : update_.newer && !update_.offerWithdrawn;
}

void HostDuties::updateDismissed() {
    if (offerOnCard()) { core::health::noteUpdateStep(core::health::UpdateStep::NotNow); }   // not for a withdrawn notice with nothing to offer
    updateDismissed_ = true;     // "Not now" hides it until the next launch
    refreshCard();
}

void HostDuties::refreshCard() {
    UpdateView v;
    v.enabled = iface_.updateCheckEnabled;
    v.dismissed = updateDismissed_;
    v.packaged = w_.inPackage();
    v.installerHere = cfg_.installerHere;
    v.runningVersion = cfg_.version;
    v.info = update_;
    v.stage = stage_;
    v.progress = progress_;
    v.error = updateError_;
    v.storeOffered = store_.ok && store_.updates > 0;
    v.storeMandatory = store_.mandatory;
    v.storeInstallPending = storeInstallPending_;
    v.storeInstallDone = storeInstallDone_;
    v.storeOutcome = storeOutcome_;
    v.setupShowFailed = setupWatch_.showFailed();
    UpdateCardModel next = updateCardFor(v);
    if (!(next == card_)) {
        card_ = std::move(next);
        cardChanged_ = true;
        if (offerOnCard()) { core::health::noteUpdateStep(core::health::UpdateStep::Shown); }   // once a session (the ledger's rule)
    }
    teamLanguage_ = cascade::i18n::current();
    TeamMessageModel team = teamMessageFor(iface_.updateCheckEnabled, v.packaged, update_.messages, iface_.messagesSeen, teamLanguage_);
    if (!(team == team_)) {
        team_ = std::move(team);
        teamChanged_ = true;
    }
    radioGen_ = core::radiomessage::generation();
    RadioMessageModel rm = radioMessageFor(iface_.updateCheckEnabled, v.packaged, update_.radioMessages, core::radiomessage::knownRadios(), iface_.messagesSeen);
    if (!(rm == radioMsg_)) {
        radioMsg_ = std::move(rm);
        radioMsgChanged_ = true;
    }
}

bool HostDuties::takeRadioMessageChange() {
    const bool changed = radioMsgChanged_;
    radioMsgChanged_ = false;
    return changed;
}

void HostDuties::radioMessageSeen() {
    if (!radioMsg_.shown) { return; }
    // REMEMBERED, AND SAVED AT ONCE, as the team message's Seen is.
    core::AppConfig half = iface_;
    half.messagesSeen = seenWith(iface_.messagesSeen, radioMsg_.id);
    (void)saveInterfaceHalf(half);
    refreshCard();
}

bool HostDuties::takeTeamChange() {
    const bool changed = teamChanged_;
    teamChanged_ = false;
    return changed;
}

void HostDuties::teamMessageSeen() {
    if (!team_.shown) { return; }
    // REMEMBERED, AND SAVED AT ONCE: "it doesn't show up again" has to survive a quit or a crash that comes straight after the press.
    core::AppConfig half = iface_;
    half.messagesSeen = seenWith(iface_.messagesSeen, team_.id);
    (void)saveInterfaceHalf(half);
    refreshCard();
}

bool HostDuties::takeCardChange() {
    const bool changed = cardChanged_;
    cardChanged_ = false;
    return changed;
}

void HostDuties::finish() {
    // 1. THE SENTINEL'S FIRST SHUTDOWN STEP: the event loop has ended (run(): presentGrace.release(), then setPhase(ShutdownBegun)).
    w_.phase(core::breadcrumb::Phase::ShutdownBegun);

    // 2. THE CRASH-REPORT SWEEP STOPPED, and its memory kept - BEFORE the settings are handed over, so the dedup and the rate limit reach the
    // file, and before anything else on this path, so a transfer in flight is cancelled rather than waited out (crashUploadFinish). This
    // is the line that makes "a hanging endpoint does not delay shutdown" true; it is measured against the real binary in
    // tests/test_crash_upload.cpp.
    stopSweep();
    // 3. THE TWO SENDERS CANCELLED: a feature request or a problem report sent moments before the close must not delay it either. Nothing
    // is kept of their outcome - there is no sweep and nothing to retry (core/feature_request.hpp).
    w_.sendersCancel();
    // 3b. A download in flight is told to stop now (a flag; ~AppWindow sets it at the end): the transfer polls it between chunks.
    w_.downloadCancel();

    // 4. THE LAST HALF OF THE SETTINGS to the engine, BEFORE its final-state save, which saves what the engine holds.
    handBackSettings();

    w_.diag("event loop ended after " + std::to_string(ticks_) + " ticks; shutting down");
}

void HostDuties::handBackSettings() {
    // ONLY A HALF THE ENGINE SERVED, and only when the sweep moved its memory. A half built from defaults would put the defaults over the
    // engine's copy of every window rectangle and switch; this window changes nothing else of the half, so what it hands back is what it was
    // handed with the crash-upload limiter's memory brought up to date.
    if (!ifaceServed_ || (samePolicy(crashState_, crashAtStart_) && !halfHeld_)) { return; }
    core::AppConfig half = iface_;
    half.crashUploadRecent = core::encodePolicyRecent(crashState_);
    half.crashUploadWindowStart = crashState_.windowStart;
    half.crashUploadWindowCount = crashState_.windowCount;
    half.crashUploadBlockedUntil = crashState_.blockedUntil;
    if (!w_.submitInterfaceHalf(core::serializeInterfaceHalf(half))) {
        const std::string line = "config: the last half of the settings was not taken by the engine; the file keeps the half the engine last had";
        w_.say(line);
        w_.diag(line);
    } else {
        halfHeld_ = false;
    }
}

// ---- the SYSTEM bank's door ---------------------------------------------------------------------------------------------------
bool HostDuties::sendHeldHalf() {
    halfSentTick_ = ticks_;   // (the clock of the attempt: a refused one is not retried every tick)
    if (!w_.submitInterfaceHalf(core::serializeInterfaceHalf(iface_))) {
        if (!halfSendWarned_) {
            halfSendWarned_ = true;
            const std::string line = "config: the interface's half of the settings was not taken by the engine; asking again later";
            w_.say(line);
            w_.diag(line);
        }
        return false;
    }
    halfHeld_ = false;
    return true;
}

void HostDuties::stopSweep() {
    if (!sweepRunning_) { return; }
    const core::SweepOutcome out = w_.sweepStop();
    sweepRunning_ = false;
    crashState_ = out.state;
    if (out.considered > 0) {
        w_.diag("crash upload: " + std::to_string(out.considered) + " considered, " + std::to_string(out.sent) + " sent, " +
                std::to_string(out.duplicate) + " duplicate, " + std::to_string(out.limited) + " held, " + std::to_string(out.failed) +
                " failed, " + std::to_string(out.abandoned) + " abandoned, " + std::to_string(out.refused) + " refused");
        for (const std::string& note : out.notes) { w_.diag("crash upload: " + note); }
    }
}

bool HostDuties::saveInterfaceHalf(const core::AppConfig& half) {
    const bool diagnosticsFlipped = half.diagnosticsEnabled != iface_.diagnosticsEnabled;
    iface_ = half;
    if (!ifaceServed_) {
        // Kept for the window, never handed over: see the declaration.
        if (!halfSendWarned_) {
            halfSendWarned_ = true;
            w_.say("settings: the engine did not serve the interface's half of them, so a change made now is kept for this run and not saved");
        }
        return false;
    }
    halfHeld_ = true;
    if (!diagnosticsFlipped && ticks_ - halfSentTick_ < kInterfaceSendGapTicks) { return false; }   // poll() sends it when the gap has passed
    return sendHeldHalf();
}

void HostDuties::diagnosticsChanged() {
    w_.applyDiagnosticsSwitches(iface_.diagnosticsEnabled, iface_.diagnosticsMinidump);
    w_.diag(std::string("diagnostics: recording ") + (iface_.diagnosticsEnabled ? "on" : "off") + ", memory dump " + (iface_.diagnosticsMinidump ? "on" : "off"));
    // THE CRASH-REPORT SWEEP FOLLOWS THE SWITCH IN THE RUNNING PROGRAM (owner's rule of 2026-11-24; report 61 found it armed once at launch and never disarmed): switched OFF, the
    // transfer in flight is stopped and none starts again; switched ON, the sweep is armed again (the next poll starts it, once the engine has published its facts) with no restart.
    if (!iface_.diagnosticsEnabled) {
        sweepArmed_ = false;
        stopSweep();
        w_.say(sweepPlanLine(SweepPlan::OffBySwitch));
    } else if (!sweepArmed_ && !sweepRunning_ && !secondCopy_) {
        const SweepPlan plan = sweepPlanFor(iface_.diagnosticsEnabled, cfg_.diagnosticsDir);
        sweepArmed_ = plan == SweepPlan::Armed;
        w_.say(sweepPlanLine(plan));
    }
}

void HostDuties::updateSettingChanged() {
    if (!iface_.updateCheckEnabled || secondCopy_) {
        if (!secondCopy_) { core::health::noteUpdateStep(core::health::UpdateStep::Off); }
        // Off means off immediately: the answer is discarded, and none is asked for again this launch.
        updateAnswered_ = false;
        update_ = core::UpdateInfo{};
        store_ = core::StoreUpdateCheck{};
        updateError_.clear();
        refreshCard();
        return;
    }
    // A check already IN FLIGHT is left alone: it is about to deliver the very answer a re-tick or a channel change is asking for.
    if (updatePending_) { return; }
    updateAnswered_ = false;
    update_ = core::UpdateInfo{};
    store_ = core::StoreUpdateCheck{};
    updateError_.clear();
    updateAsked_ = false;
    const UpdatePlan plan = updatePlanFor(cfg_.frames >= 0, w_.manifestSeam(), w_.inPackage(), iface_.updateCheckEnabled, w_.storeSeam());
    w_.say(updatePlanLine(plan));
    if (plan == UpdatePlan::Run) { startUpdateCheck(); }
    if (plan == UpdatePlan::StoreAsk) { startStoreCheck(); }
    refreshCard();
}

bool HostDuties::featureAllowed(std::string_view word) const {
    // OFF UNLESS THE WEBSITE SAID OTHERWISE (host_duties.hpp). The tick and the second-copy rule are asked again here: an answer already on its way when the tick went off still
    // arrives, and must not allow anything.
    if (!updateAnswered_ || !iface_.updateCheckEnabled || secondCopy_) { return false; }
    return !core::featureSwitchedOff(update_, word);
}

void HostDuties::updateShowAgain() {
    updateDismissed_ = false;
    refreshCard();
}

UpdateStatus HostDuties::updateStatus() const {
    UpdateStatus s;
    s.enabled = iface_.updateCheckEnabled;
    s.packaged = w_.inPackage();
    s.started = updateAsked_;
    s.pending = updatePending_;
    s.newer = update_.newer && !update_.offerWithdrawn;
    s.critical = update_.critical;
    s.dismissed = updateDismissed_;
    s.runningWithdrawn = update_.runningWithdrawn;
    s.newVersion = update_.version;
    s.error = updateError_;
    s.storeOffered = store_.ok && store_.updates > 0;
    s.storeMandatory = store_.mandatory;
    s.storeInstalling = storeInstallPending_;
    for (const core::TeamMessage& m : update_.messages) {
        if (std::find(iface_.messagesSeen.begin(), iface_.messagesSeen.end(), m.id) == iface_.messagesSeen.end()) { ++s.unseenMessages; }
    }
    return s;
}

void HostDuties::closed() {
    // The host has stopped the service: the engine's three shutdown steps are set; these are the window's (closeWindow, the end of run()).
    w_.phase(core::breadcrumb::Phase::ShutdownClosingWindow);
    w_.phase(core::breadcrumb::Phase::Finished);
    // ~AppWindow's: a check stalled in WinHTTP is let go of after a short grace instead of waited for.
    w_.updateCheckReap();
}

AboutFacts HostDuties::about() const {
    AboutFacts f;
    f.version = cfg_.version;
    f.configPath = cfg_.configPath;
    f.diagnosticsDir = cfg_.diagnosticsDir;
    f.lock = cfg_.lock;
    return f;
}

// ---- the real world ---------------------------------------------------------------------------------------------------------
LiveWorld::LiveWorld(const FoxEngineApi* api, FoxSession* session) : api_(api), session_(session) {
#if defined(_WIN32)
    launcher_ = &shellOpenInstaller;
    opener_ = &shellOpenAddress;
#else
    // Nothing to start on a platform with no installer; the card never offers it.
    launcher_ = [](const std::string&) { return false; };
    opener_ = [](const std::string& url) {
        std::string why;
        const bool opened = foxsdr::slintdesk::openAddress(url, &why);
        if (!opened) { core::diagLogf("update: %s", why.c_str()); }   // fixed sentences ("no xdg-open on this system..."), no address
        return opened;
    };
#endif
}

bool LiveWorld::openAddress(const std::string& url) {
    return foxsdr::slintdesk::addressOk(url) && opener_ && opener_(url);
}

LiveWorld::~LiveWorld() {
    // A std::async future's destructor waits for its worker, and this flag is what makes that wait short: the download polls it between
    // chunks and deletes its ".part" file on the way out.
    cancel_.store(true, std::memory_order_relaxed);
}

bool LiveWorld::fact(const char* key, std::string& value) {
    value.clear();
    if (api_ == nullptr || session_ == nullptr || !FOXAPI_HAS(api_, get_setting)) { return false; }
    char buf[512];
    int32_t n = api_->get_setting(session_, key, buf, sizeof(buf));
    if (n >= static_cast<int32_t>(sizeof(buf))) {
        // The value is longer than the buffer (the interface's half is several kilobytes): asked again with room for the whole of it.
        value.resize(static_cast<std::size_t>(n) + 1u);
        n = api_->get_setting(session_, key, value.data(), value.size());
        value.resize(n >= 0 ? std::min(static_cast<std::size_t>(n), value.size() - 1u) : 0u);
    } else if (n >= 0) {
        value.assign(buf, static_cast<std::size_t>(n));
    }
    return n >= 0;
}

bool LiveWorld::transmitting() {
    if (api_ == nullptr || session_ == nullptr || !FOXAPI_HAS(api_, read_state)) { return false; }
    FoxReceiverState st{};
    st.structSize = sizeof(st);
    return api_->read_state(session_, &st) == FOXAPI_OK && (st.flags & FOXAPI_RX_TX_KEYED) != 0u;
}

bool LiveWorld::submitInterfaceHalf(const std::string& document) {
    if (api_ == nullptr || session_ == nullptr || !FOXAPI_HAS(api_, submit) || !FOXAPI_HAS(api_, submit_text)) { return false; }
    // FOXAPP_OP_INTERFACE_CONFIG: the document is long text beside the command (flushInterfaceHalf, app_window.cpp ~2349).
    const core::cmd::QueuedCommand q = core::cmd::makeText(FOXAPP_OP_INTERFACE_CONFIG, document);
    FoxSubmitResult sr{};
    sr.structSize = sizeof(sr);
    const int32_t n = q.longText.empty() ? api_->submit(session_, &q.c, 1, &sr)
                                         : api_->submit_text(session_, &q.c, q.longText.data(), static_cast<uint32_t>(q.longText.size()), &sr);
    return !(n < 0 || (sr.status != FOXAPI_OK && sr.status != FOXAPI_NO_CHANGE));
}

std::uint64_t LiveWorld::nowEpoch() { return static_cast<std::uint64_t>(std::time(nullptr)); }

std::string LiveWorld::crashEndpoint() { return core::crashUploadEndpoint(); }
void LiveWorld::sweepStart(const core::SweepParams& params) { crash_.start(params); }

core::SweepOutcome LiveWorld::sweepStop() {
    // Cancels first, then joins: the cancel closes the live request handle, so a transfer blocked on a server that never answers returns
    // at once instead of sitting out its receive timeout.
    crash_.stop();
    return crash_.outcome();
}

bool LiveWorld::inPackage() { return core::runningInPackage(); }
bool LiveWorld::manifestSeam() { return core::updateManifestFakeSet(); }

void LiveWorld::updateCheckStart(const std::string& version, const std::string& channel) {
    const std::string endpoint = core::updateEndpoint();
    // NOTHING OF `this` IS CAPTURED: the outcome comes back by value, which is what lets the check be abandoned at the close instead of
    // waited for (core::UpdateCheckTask).
    check_.start([endpoint, version, channel]() {
        core::UpdateCheckOutcome o;
        o.ok = core::checkForUpdate(endpoint, version, channel, o.info, o.error);
        return o;
    });
}

bool LiveWorld::updateCheckPoll(core::UpdateCheckOutcome& outcome) { return check_.poll(outcome); }
void LiveWorld::updateCheckReap() { (void)check_.reap(); (void)storeCheck_.reap(); (void)storeInstall_.reap(); }

void LiveWorld::downloadStart(const core::UpdateInfo& info) {
    // Cleared on entry, as the plugin installer clears its own: a cancel left over from an abandoned attempt must not kill this one, and
    // the bar starts at zero rather than where the last try stopped.
    progress_.store(0.f, std::memory_order_relaxed);
    cancel_.store(false, std::memory_order_relaxed);
    download_ = std::async(std::launch::async, [this, info]() { return core::downloadUpdate(info, resultPath_, resultError_, &progress_, &cancel_); });
}

bool LiveWorld::downloadPoll(DownloadOutcome& outcome) {
    if (!download_.valid() || download_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { return false; }
    const bool ok = download_.get();
    outcome.ok = ok;
    outcome.path = ok ? resultPath_ : std::string();
    outcome.error = ok ? std::string() : resultError_;
    return true;
}

std::vector<unsigned long> LiveWorld::updateSetupRunning() { return core::runningUpdateSetupsForWindow(); }
bool LiveWorld::updateSetupShow(const std::vector<unsigned long>& pids) { return core::bringUpdateSetupForward(pids); }

float LiveWorld::downloadProgress() { return progress_.load(std::memory_order_relaxed); }
void LiveWorld::downloadCancel() { cancel_.store(true, std::memory_order_relaxed); }

void LiveWorld::installerStart(const std::string& path) {
    InstallerLauncher launch = launcher_;
    installer_ = std::async(std::launch::async, [launch, path]() -> bool { return launch ? launch(path) : false; });
}

bool LiveWorld::installerPoll(bool& started) {
    if (!installer_.valid() || installer_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { return false; }
    started = installer_.get();
    // An installer that could not be started is COUNTED, anonymously (core/health_events.hpp): the user pressed the key and nothing ran.
    if (!started) { core::health::noteUpdateRunFailed(); }
    return true;
}

bool LiveWorld::storeSeam() { return core::storeUpdateFake() != core::StoreUpdateFake::Off; }

void LiveWorld::storeCheckStart() {
    void* const owner = ownerWindow_ ? ownerWindow_() : nullptr;   // a handle is a number: nothing of `this` crosses to the worker
    storeCheck_.start([owner]() { return core::checkStoreForUpdates(owner); });
}
bool LiveWorld::storeCheckPoll(core::StoreUpdateCheck& out) { return storeCheck_.poll(out); }

void LiveWorld::storeInstallStart() {
    void* const owner = ownerWindow_ ? ownerWindow_() : nullptr;
    storeInstall_.start([owner]() { return core::requestStoreUpdateInstall(owner); });
}
bool LiveWorld::storeInstallPoll(core::StoreInstallOutcome& out) { return storeInstall_.poll(out); }

void LiveWorld::sendersPoll(std::uint64_t nowEpoch) {
    feature_.poll(nowEpoch);
    problem_.poll(nowEpoch);
}

void LiveWorld::sendersCancel() {
    feature_.cancel();
    problem_.cancel();
}

void LiveWorld::phase(core::breadcrumb::Phase phase) { core::breadcrumb::setPhase(phase); }
void LiveWorld::beat() { core::breadcrumb::beat(); }
void LiveWorld::radioOpening(bool on) { core::breadcrumb::setActivity(core::breadcrumb::kOpeningRadio, on); }
void LiveWorld::sentinelPoll() { core::sentinelPoll(); }
bool LiveWorld::consoleCloseRequested() { return core::consoleCloseRequested(); }
// THE DIAGNOSTICS SWITCH, IN THE RUNNING PROGRAM (brief 83, review 4 D3): the crash capture, the diagnostic log file and the sentinel (the watcher that writes a report when the program dies) all follow it,
// as the Classic window's click does (AppWindow::applyDiagnosticsEnabled). Until now this window's click moved only the capture, so a copy switched OFF mid-session went on writing foxsdr.log and its
// sentinel went on writing a report if the program then died. A copy without the settings lock keeps diagnostics off whatever is asked of it.
void LiveWorld::applyDiagnosticsSwitches(bool enabled, bool minidump) {
    std::string holder;
    const bool second = fact("fact.consent.holder", holder) && holder == "0";
    const bool on = enabled && !second;
    diagnosticsOn_ = on;
    if (diagnosticsFollower_) { diagnosticsFollower_(on); }
    core::setCrashCaptureEnabled(on, minidump);
    if (!diagnosticsDir_.empty()) {
        core::DiagLog::instance().configure(core::diagLogDir(), on);
        (void)core::sentinelSetEnabled(on);   // (a no-op until boot configured one: a run that may not write has none)
    }
}

void LiveWorld::say(const std::string& line) { std::fprintf(stderr, "foxsdr-slint: %s\n", line.c_str()); }
void LiveWorld::diag(const std::string& line) { core::diagLogf("%s", line.c_str()); }

}  // namespace foxsdr::slinthost
