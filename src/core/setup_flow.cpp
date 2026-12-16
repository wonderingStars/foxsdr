// setup_flow.cpp - see setup_flow.hpp. No window code, no radio, no network: every outside thing arrives through a port.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_flow.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <system_error>

#include <nlohmann/json.hpp>

#include "core/airband_data.hpp"
#include "core/config.hpp"
#include "core/countries.hpp"
#include "core/own_plugins.hpp"
#include "core/street_maps.hpp"
#include "core/sys_first_run.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#else
#include <pwd.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using nlohmann::json;
using cascade::i18n::tr;

namespace cascade::core::setup {
namespace {

// ---- the words (through tr(); tools/i18n_keys.py reads FOX_TR_NOOP) -----------------------------------------------------------------------------------------------------
constexpr const char* kStopElevated = FOX_TR_NOOP("Setup was started with administrator rights. Close it and open FoxSDR again from the Start menu, as yourself. Nothing was changed.");
constexpr const char* kStopOtherAccount = FOX_TR_NOOP("Setup was started by a different Windows account from the one you are signed in as. Close it and open FoxSDR again from the Start menu. Nothing was changed.");
constexpr const char* kStopUnknown = FOX_TR_NOOP("FoxSDR could not tell which Windows account it is running as, so it has not changed anything. Close it and open FoxSDR again from the Start menu.");

constexpr const char* kStepNames[] = {"radio", "sound", "antennas", "location", "plugins", "look", "privacy", "done"};

// A finished or in-progress answers file is read leniently: a field that is missing or the wrong type keeps its default.
template <class T>
T jget(const json& j, const char* key, T def) {
    if (!j.is_object()) { return def; }
    const auto it = j.find(key);
    if (it == j.end()) { return def; }
    try { return it->get<T>(); } catch (...) { return def; }
}

bool readFile(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) { return false; }
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

// The answers file is written whole to a temporary name and renamed over the old one, so a power cut leaves the old file or the new one, never half of one.
bool writeAtomic(const fs::path& path, const std::string& text) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) { return false; }
        f << text;
        f.flush();
        if (!f) { f.close(); fs::remove(tmp, ec); return false; }
    }
    fs::rename(tmp, path, ec);
    if (ec) { fs::remove(tmp, ec); return false; }
    return true;
}

bool readAnswers(const fs::path& dir, json& out) {
    std::string text;
    if (!readFile(dir / kSetupFile, text)) { return false; }
    try {
        out = json::parse(text);
    } catch (...) {
        return false;
    }
    return out.is_object();
}

const char* kStatusDone = "done";
const char* kStatusInProgress = "in-progress";

const char* originWord(Origin o) {
    if (o == Origin::Update) { return "update"; }
    return o == Origin::Rerun ? "rerun" : "new-profile";
}

const char* verdictWord(RadioVerdict v) {
    switch (v) {
        case RadioVerdict::Ready: return "ready";
        case RadioVerdict::NoRadio: return "no-radio";
        case RadioVerdict::DriverMissing: return "driver-missing";
        case RadioVerdict::DriverInstallFailed: return "driver-install-failed";
        case RadioVerdict::NeedsMakerSoftware: return "needs-maker-software";
        case RadioVerdict::Busy: return "busy";
        case RadioVerdict::NoSignal: return "no-signal";
        case RadioVerdict::OpenFailed: return "open-failed";
        case RadioVerdict::NotChecked: break;
    }
    return "not-checked";
}

const char* outcomeWord(RadioOutcome o) {
    switch (o) {
        case RadioOutcome::Working: return "working";
        case RadioOutcome::WorkingNoSignal: return "working-no-signal";
        case RadioOutcome::None: return "none";
        case RadioOutcome::Unset: break;
    }
    return "unset";
}
RadioOutcome outcomeFromWord(const std::string& w) {
    if (w == "working") { return RadioOutcome::Working; }
    if (w == "working-no-signal") { return RadioOutcome::WorkingNoSignal; }
    if (w == "none") { return RadioOutcome::None; }
    return RadioOutcome::Unset;
}

const char* choiceWord(PluginChoice c) {
    switch (c) {
        case PluginChoice::InstallAll: return "install-all";
        case PluginChoice::Choose: return "choose";
        case PluginChoice::None: return "none";
        case PluginChoice::Unavailable: return "unavailable";
        case PluginChoice::Unset: break;
    }
    return "unset";
}
PluginChoice choiceFromWord(const std::string& w) {
    if (w == "install-all") { return PluginChoice::InstallAll; }
    if (w == "choose") { return PluginChoice::Choose; }
    if (w == "none") { return PluginChoice::None; }
    if (w == "unavailable") { return PluginChoice::Unavailable; }
    return PluginChoice::Unset;
}

}  // namespace

// ---- steps -----------------------------------------------------------------------------------------------------------------------------------------------------------
const char* stepName(Step s) {
    const std::size_t i = static_cast<std::size_t>(s);
    return i < std::size(kStepNames) ? kStepNames[i] : "radio";
}
bool stepFromName(const std::string& name, Step& out) {
    for (std::size_t i = 0; i < std::size(kStepNames); ++i) {
        if (name == kStepNames[i]) { out = static_cast<Step>(i); return true; }
    }
    return false;
}

const char* lookWord(Look l) {
    switch (l) {
        case Look::Simple: return "simple";
        case Look::Standard: return "standard";
        case Look::Classic: return "classic";
    }
    return "simple";
}
bool lookFromWord(const std::string& w, Look& out) {
    if (w == "simple") { out = Look::Simple; return true; }
    if (w == "standard") { out = Look::Standard; return true; }
    if (w == "classic") { out = Look::Classic; return true; }
    return false;
}

LaunchTarget launchTargetFor(Look look, bool storePackage) {
    LaunchTarget t;
    if (look == Look::Classic) { t.program = "cascade.exe"; return t; }
    // 2026-12-15, lane ST1: the Store package holds foxsdr-slint.exe beside cascade.exe (installer/msix/build-msix.ps1), so a package answers as an install does and every look is honoured.
    // `storePackage` stays in the signature (callers pass it, and a future package without the new program would branch on it here); `lookHonoured` stays false-able for the same reason.
    (void)storePackage;
    t.program = "foxsdr-slint.exe";
    return t;
}

// ---- A6: who setup runs as ---------------------------------------------------------------------------------------------------------------------------------------------
RunGuard checkRunIdentity(IdentityPort& port) {
    const Identity proc = port.processIdentity();
    if (proc.accountId.empty()) { return RunGuard::Unknown; }
    if (proc.elevated) { return RunGuard::Elevated; }        // wins over OtherAccount: the first thing to fix
    const Identity desk = port.desktopOwner();
    if (desk.accountId.empty()) { return RunGuard::Unknown; }
    if (desk.accountId != proc.accountId) { return RunGuard::OtherAccount; }
    return RunGuard::Ok;
}

const char* runGuardLine(RunGuard g) {
    switch (g) {
        case RunGuard::Elevated: return tr(kStopElevated);
        case RunGuard::OtherAccount: return tr(kStopOtherAccount);
        case RunGuard::Unknown: return tr(kStopUnknown);
        case RunGuard::Ok: break;
    }
    return "";
}

#ifdef _WIN32
namespace {
// A token's user: the SID as text and the account name. Read only.
bool tokenUser(HANDLE token, Identity& out) {
    DWORD need = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &need);
    if (need == 0) { return false; }
    std::vector<unsigned char> buf(need);
    if (!GetTokenInformation(token, TokenUser, buf.data(), need, &need)) { return false; }
    const TOKEN_USER* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
    LPSTR sidText = nullptr;
    if (!ConvertSidToStringSidA(tu->User.Sid, &sidText) || !sidText) { return false; }
    out.accountId = sidText;
    LocalFree(sidText);
    char name[256] = {};
    char domain[256] = {};
    DWORD nameLen = sizeof(name), domLen = sizeof(domain);
    SID_NAME_USE use = SidTypeUnknown;
    if (LookupAccountSidA(nullptr, tu->User.Sid, name, &nameLen, domain, &domLen, &use)) { out.name = name; }
    return true;
}
// Elevated means a split token that was raised (UAC "Run as administrator"). With UAC off nothing is split and the account's rights are what they always are: that is not
// "elevated" here, because the person's daily FoxSDR has the same rights and the same plugin folder.
bool tokenIsRaised(HANDLE token) {
    TOKEN_ELEVATION_TYPE type = TokenElevationTypeDefault;
    DWORD got = 0;
    if (!GetTokenInformation(token, TokenElevationType, &type, sizeof(type), &got)) { return false; }
    return type == TokenElevationTypeFull;
}
class WindowsIdentity final : public IdentityPort {
public:
    Identity processIdentity() override {
        Identity id;
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) { return id; }
        if (tokenUser(tok, id)) { id.elevated = tokenIsRaised(tok); }
        CloseHandle(tok);
        return id;
    }
    Identity desktopOwner() override {
        Identity id;
        const HWND shell = GetShellWindow();      // the desktop's own window handle; nothing is sent to it, shown or activated
        if (!shell) { return id; }
        DWORD pid = 0;
        GetWindowThreadProcessId(shell, &pid);
        if (pid == 0) { return id; }
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!proc) { return id; }
        HANDLE tok = nullptr;
        if (OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
            tokenUser(tok, id);
            CloseHandle(tok);
        }
        CloseHandle(proc);
        return id;
    }
};
}  // namespace
#else
namespace {
class PosixIdentity final : public IdentityPort {
public:
    Identity processIdentity() override {
        Identity id;
        id.accountId = std::to_string(static_cast<long>(getuid()));
        if (const passwd* pw = getpwuid(getuid())) { id.name = pw->pw_name; }
        id.elevated = geteuid() == 0;
        return id;
    }
    Identity desktopOwner() override {
        Identity id;
        id.accountId = std::to_string(static_cast<long>(getuid()));   // no desktop session to ask here: the logged-in user is the one who started this
        return id;
    }
};
}  // namespace
#endif

IdentityPort& systemIdentityPort() {
#ifdef _WIN32
    static WindowsIdentity port;
#else
    static PosixIdentity port;
#endif
    return port;
}

// ---- places -----------------------------------------------------------------------------------------------------------------------------------------------------------
bool validPosition(double latDeg, double lonDeg) {
    return std::isfinite(latDeg) && std::isfinite(lonDeg) && latDeg >= -90.0 && latDeg <= 90.0 && lonDeg >= -180.0 && lonDeg <= 180.0;
}

std::vector<Place> placesForCountry(const std::string& countryCode) {
    std::vector<Place> out;
    if (!findCountry(countryCode)) { return out; }
    for (const Airport& a : airbandTable()) {
        if (a.country != countryCode || a.name.empty()) { continue; }
        out.push_back(Place{a.name, a.latDeg, a.lonDeg});
    }
    std::stable_sort(out.begin(), out.end(), [](const Place& a, const Place& b) { return a.name < b.name; });
    return out;
}

bool nearestPlace(const std::string& countryCode, double latDeg, double lonDeg, Place& out) {
    if (!findCountry(countryCode) || !validPosition(latDeg, lonDeg)) { return false; }
    const Airport* best = nullptr;
    double bestKm = 0.0;
    for (const Airport& a : airbandTable()) {
        if (a.country != countryCode || a.name.empty()) { continue; }
        const double km = airbandDistanceKm(latDeg, lonDeg, a.latDeg, a.lonDeg);
        if (!best || km < bestKm) { best = &a; bestKm = km; }
    }
    if (!best) { return false; }
    out = Place{best->name, best->latDeg, best->lonDeg};
    return true;
}

bool applyOutcomeToConfig(const SetupOutcome& o, AppConfig* cfg) {
    if (!cfg) { return false; }
    if (o.location.positionSet && validPosition(o.location.latDeg, o.location.lonDeg)) {
        cfg->rxPositionSet = true;
        cfg->rxLatDeg = o.location.latDeg;
        cfg->rxLonDeg = o.location.lonDeg;
    }
    if (o.applyUsageReports) {   // a person who switched reports off and changed nothing keeps them off
        cfg->telemetryEnabled = o.usageReports;
        cfg->telemetryChoiceUnread = false;   // asked and answered
    }
    // the look (AppConfig::uiLook) is NOT written here: setLook() (core/setup_look.hpp) is the one writer of it, with the other two stores of the look
    if (o.applyRadio && (o.radio == RadioOutcome::Working || o.radio == RadioOutcome::WorkingNoSignal) && !o.radioDriver.empty()) { cfg->sourceKind = o.radioDriver; }
    return true;
}

// ---- setupNeed --------------------------------------------------------------------------------------------------------------------------------------------------------
bool markSetupOffered(const fs::path& dir) {
    std::error_code ec;
    if (fs::exists(dir / kSetupOfferedFile, ec)) { return true; }
    return writeAtomic(dir / kSetupOfferedFile, "1\n");
}

bool markNewProfile(const fs::path& dir) {
    std::error_code ec;
    if (fs::exists(dir / kSetupFile, ec)) { return true; }
    fs::create_directories(dir, ec);
    // No "step": nothing has been shown yet, so SetupFlow::open() starts at the first page rather than "resuming".
    return writeAtomic(dir / kSetupFile, "{\"version\":1,\"status\":\"in-progress\",\"origin\":\"new-profile\",\"firstSound\":\"owed\"}\n");
}

bool firstSoundOwed(const fs::path& dir) {
    json j;
    return readAnswers(dir, j) && jget<std::string>(j, "firstSound", "") == "owed";
}

bool markFirstSoundAnswered(const fs::path& dir) {
    json j;
    if (!readAnswers(dir, j) || jget<std::string>(j, "firstSound", "") != "owed") { return false; }
    j["firstSound"] = "answered";
    return writeAtomic(dir / kSetupFile, j.dump(2, ' ', false, json::error_handler_t::replace));
}

bool setupWasShown(const fs::path& dir) {
    std::error_code ec;
    if (fs::exists(dir / kSetupOfferedFile, ec)) { return true; }
    json j;
    return readAnswers(dir, j) && (j.contains("step") || jget<std::string>(j, "status", "") == kStatusDone);
}

SetupNeed setupNeed(const fs::path& dir) {
    std::error_code ec;
    if (fs::exists(dir / kSetupOfferedFile, ec)) { return SetupNeed::NotNeeded; }          // offered once: never again by itself
    const bool hasSettings = fs::exists(dir / "config.json", ec) || fs::exists(dir / sys::kFirstRunMarker, ec);
    json j;
    if (readAnswers(dir, j)) {
        const std::string status = jget<std::string>(j, "status", "");
        const std::string origin = jget<std::string>(j, "origin", "");
        if (status == kStatusDone) { return SetupNeed::NotNeeded; }
        if (origin == "rerun") { return SetupNeed::NotNeeded; }                           // run again by the person: never forced
        if (origin == "new-profile") { return SetupNeed::Resume; }                         // closed half way
    }
    return hasSettings ? SetupNeed::Update : SetupNeed::Fresh;                              // an existing profile is offered it once (0.99.121 never did)
}

// ---- the flow ----------------------------------------------------------------------------------------------------------------------------------------------------------
SetupFlow::SetupFlow(fs::path settingsDir, Origin origin, RunGuard guard) : settingsDir_(std::move(settingsDir)), origin_(origin), guard_(guard) {}

std::string SetupFlow::blockedLine() const { return runGuardLine(guard_); }

bool SetupFlow::open(const fs::path& dir, Origin origin, RunGuard guard, SetupFlow& out) {
    const SetupNeed need = setupNeed(dir);
    if (origin == Origin::NewProfile && need != SetupNeed::Fresh && need != SetupNeed::Resume) { return false; }
    if (origin == Origin::Update && need != SetupNeed::Update) { return false; }
    SetupFlow f(dir, origin, guard);
    if (guard == RunGuard::Ok) {
        json had;
        if (origin == Origin::NewProfile && need == SetupNeed::Resume && readAnswers(dir, had) && had.contains("step")) {
            f.load();
            f.resumed_ = true;
        } else if (origin == Origin::Rerun) {
            if (f.load()) { f.step_ = Step::Radio; f.resumed_ = false; f.radioOutcome_ = RadioOutcome::Unset; f.radioStatus_ = RadioStatus{}; f.installDone_ = false; f.installReport_ = InstallReport{}; f.pluginChoice_ = PluginChoice::Unset; f.ticked_.clear(); }
            f.origin_ = Origin::Rerun;
        } else if (origin == Origin::Update) {
            f.persist_ = false;   // nothing at all is written until they finish: leaving it half way changes nothing
        }
    }
    out = std::move(f);
    return true;
}

bool SetupFlow::nextAllowedForRadio() const { return radioWay() == RadioWay::Next; }

bool SetupFlow::canNext() const {
    if (blocked()) { return false; }
    switch (step_) {
        case Step::Radio: return nextAllowedForRadio();
        case Step::Sound: return soundHeard_ || soundExhausted_ || soundKept();
        case Step::Antennas: return current_ || !antennas_.empty();   // an existing person may not know: nothing ticked is an answer
        case Step::Location: return current_ || location_.declined || (!location_.countryCode.empty() && (!location_.town.empty() || location_.positionSet));
        case Step::Plugins:
            if (pluginChoice_ == PluginChoice::Unavailable || pluginChoice_ == PluginChoice::None) { return true; }
            if (pluginChoice_ == PluginChoice::InstallAll || pluginChoice_ == PluginChoice::Choose) { return installDone_; }
            return false;
        case Step::Look: return true;                       // Simple is pre-selected: the pre-selection is an answer
        case Step::Privacy: return privacySeen_;
        case Step::Done: return false;
    }
    return false;
}

bool SetupFlow::next() {
    if (!canNext() || step_ == Step::Privacy) { return false; }   // the last step ends with finish(), not next()
    if (step_ == Step::Radio && radioKept_ && current_) {
        radioOutcome_ = RadioOutcome::Working;
        radioId_.clear();
        radioName_ = current_->radioName;
        radioDriver_ = current_->sourceKind;
        fitDirty_ = true;
    }
    if (step_ == Step::Radio && radioOutcome_ != RadioOutcome::Working) { radioOutcome_ = RadioOutcome::Working; }
    enterStep(static_cast<Step>(static_cast<int>(step_) + 1));
    return true;
}

bool SetupFlow::back() {
    if (blocked() || step_ == Step::Radio || step_ == Step::Done) { return false; }
    // THE PLUGIN LIST IS A PAGE OF ITS OWN (0.99.122): Back from it is the plugins page, and the ticks stay for the next "Let me choose".
    if (step_ == Step::Plugins && pluginChoice_ == PluginChoice::Choose && !installDone_) {
        pluginChoice_ = PluginChoice::Unset;
        ticksKept_ = true;
        save();
        return true;
    }
    enterStep(static_cast<Step>(static_cast<int>(step_) - 1));
    return true;
}

// Every screen is entered here. COUNTING who reaches each screen would hook in at this point; nothing is counted or sent.
void SetupFlow::enterStep(Step s) {
    step_ = s;
    save();
}

// ---- Radio ----
RadioStatus SetupFlow::runRadioCheck(RadioCheckPort& port) {
    if (blocked() || step_ != Step::Radio) { return radioStatus_; }
    RadioStatus s = port.check();
    ++checksRun_;
    radioStatus_ = s;
    const bool failed = s.verdict != RadioVerdict::Ready && s.verdict != RadioVerdict::NoSignal;
    failedInARow_ = failed ? failedInARow_ + 1 : 0;
    if (s.verdict == RadioVerdict::Ready) { askRadioAgain_ = false; }
    if (s.verdict == RadioVerdict::Ready || s.verdict == RadioVerdict::NoSignal) {
        // the pre-selected radio is the one the check named, else the first usable one
        radioId_.clear();
        radioName_.clear();
        radioDriver_.clear();
        const RadioCandidate* pick = nullptr;
        for (const RadioCandidate& c : s.radios) { if (c.usable && c.id == s.selectedId) { pick = &c; break; } }
        if (!pick) { for (const RadioCandidate& c : s.radios) { if (c.usable) { pick = &c; break; } } }
        if (pick) { radioStatus_.selectedId = pick->id; radioId_ = pick->id; radioName_ = pick->name; radioDriver_ = pick->driver; }
    }
    fitDirty_ = true;
    save();
    return radioStatus_;
}

RadioStatus SetupFlow::runDriverInstall(RadioCheckPort& port) {
    if (blocked() || step_ != Step::Radio) { return radioStatus_; }
    // Only for a radio that is there but lacks its driver (or whose install failed: "Try again"). A missing radio and a busy radio never get a driver install.
    if (radioStatus_.verdict != RadioVerdict::DriverMissing && radioStatus_.verdict != RadioVerdict::DriverInstallFailed) { return radioStatus_; }
    RadioStatus s = port.installDriver();
    ++installAttempts_;
    radioStatus_ = s;
    const bool failed = s.verdict != RadioVerdict::Ready && s.verdict != RadioVerdict::NoSignal;
    failedInARow_ = failed ? failedInARow_ + 1 : 0;
    if (s.verdict == RadioVerdict::Ready || s.verdict == RadioVerdict::NoSignal) {
        askRadioAgain_ = false;
        radioId_.clear();
        radioName_.clear();
        radioDriver_.clear();
        const RadioCandidate* pick = nullptr;
        for (const RadioCandidate& c : s.radios) { if (c.usable && c.id == s.selectedId) { pick = &c; break; } }
        if (!pick) { for (const RadioCandidate& c : s.radios) { if (c.usable) { pick = &c; break; } } }
        if (pick) { radioStatus_.selectedId = pick->id; radioId_ = pick->id; radioName_ = pick->name; radioDriver_ = pick->driver; }
    } else if (s.verdict == RadioVerdict::DriverInstallFailed) {
        askRadioAgain_ = true;   // a refused install: FoxSDR asks again at every start
    }
    fitDirty_ = true;
    save();
    return radioStatus_;
}

RadioWay SetupFlow::radioWay() const {
    if (blocked() || step_ != Step::Radio) { return RadioWay::None; }
    if (radioKept_) { return RadioWay::Next; }   // the radio they have is kept: nothing to check
    // A saved, finished radio step stays open after a resume or a Back with no new check: the answer was Working.
    if (radioStatus_.verdict == RadioVerdict::NotChecked && radioOutcome_ == RadioOutcome::Working) { return RadioWay::Next; }
    switch (radioStatus_.verdict) {
        case RadioVerdict::Ready: return RadioWay::Next;
        case RadioVerdict::NoSignal: return RadioWay::CarryOnAnyway;
        case RadioVerdict::NoRadio: return checksRun_ >= 1 ? RadioWay::WithoutRadio : RadioWay::None;
        case RadioVerdict::DriverInstallFailed: return installAttempts_ >= 1 ? RadioWay::WithoutRadio : RadioWay::None;
        case RadioVerdict::NeedsMakerSoftware:
        case RadioVerdict::Busy:
        case RadioVerdict::OpenFailed: return failedInARow_ >= 2 ? RadioWay::WithoutRadio : RadioWay::None;
        case RadioVerdict::DriverMissing:   // never by checking: only after the install was tried and failed
        case RadioVerdict::NotChecked: break;
    }
    return RadioWay::None;
}

// ---- an existing person ------------------------------------------------------------------------------------------------------------------------------------------------
void SetupFlow::startFrom(const CurrentSettings& now) {
    if (blocked()) { return; }
    current_ = now;
    look_ = now.look;
    usageReports_ = now.usageReports;
    soundHeard_ = false;                    // a sound output is applied only when they say yes to it in THIS run
    soundOutput_.clear();
    soundExhausted_ = false;
    if (now.positionSet) { location_.positionSet = false; location_.latDeg = location_.lonDeg = 0.0; }   // their saved place stands unless they pick one now
    radioKept_ = now.hasRadio();
    radioPicked_ = false;
    fitDirty_ = true;
}

void SetupFlow::keepRadio() {
    if (blocked() || !current_ || !current_->hasRadio()) { return; }
    radioKept_ = true;
    radioPicked_ = false;
}

bool SetupFlow::soundKept() const { return current_ && keptOutput_ >= 0 && soundIndex_ == keptOutput_; }

bool SetupFlow::takeWayOn(RadioWay way) {
    if (blocked() || way == RadioWay::None || way == RadioWay::Next) { return false; }
    if (radioWay() != way) { return false; }
    if (way == RadioWay::CarryOnAnyway) {
        radioOutcome_ = RadioOutcome::WorkingNoSignal;
    } else {
        radioOutcome_ = RadioOutcome::None;
        radioId_.clear();
        radioName_.clear();
        radioDriver_.clear();
        // a radio that could not be used now is asked about again at every start: a refused driver, a busy radio, one that would not open
        const RadioVerdict v = radioStatus_.verdict;
        askRadioAgain_ = v == RadioVerdict::DriverInstallFailed || v == RadioVerdict::Busy || v == RadioVerdict::OpenFailed || v == RadioVerdict::NeedsMakerSoftware;
    }
    fitDirty_ = true;
    enterStep(Step::Sound);
    return true;
}

bool SetupFlow::chooseRadio(const std::string& id) {
    if (blocked() || step_ != Step::Radio) { return false; }
    for (const RadioCandidate& c : radioStatus_.radios) {
        if (c.id == id && c.usable) {
            radioStatus_.selectedId = id;
            radioId_ = c.id;
            radioName_ = c.name;
            radioDriver_ = c.driver;
            fitDirty_ = true;
            save();
            return true;
        }
    }
    return false;
}

RadioProfile SetupFlow::radioProfile() const {
    if (radioKept_ && current_) {
        RadioProfile p = radioProfileForDriver(current_->sourceKind);
        p.present = true;
        return p;
    }
    if (radioOutcome_ == RadioOutcome::None) { return noRadioProfile(); }
    for (const RadioCandidate& c : radioStatus_.radios) { if (c.id == radioId_ && c.usable) { return c.profile; } }
    if (!radioDriver_.empty()) { return radioProfileForDriver(radioDriver_); }   // after a resume the saved driver word gives the range back
    return noRadioProfile();
}

// ---- Sound ----
void SetupFlow::setSoundOutputs(const std::vector<std::string>& names, int windowsDefault) {
    if (blocked()) { return; }
    outputs_ = names;
    if (outputs_.empty()) {
        soundIndex_ = 0;
        soundExhausted_ = true;      // no sound device at all: not a trap
        soundHeard_ = false;
        return;
    }
    // an output heard in an earlier visit stays heard when it is still there
    if (soundHeard_ && !soundOutput_.empty()) {
        const auto it = std::find(outputs_.begin(), outputs_.end(), soundOutput_);
        if (it != outputs_.end()) { soundIndex_ = static_cast<int>(it - outputs_.begin()); soundExhausted_ = false; return; }
    }
    soundHeard_ = false;
    soundExhausted_ = false;
    soundIndex_ = (windowsDefault >= 0 && windowsDefault < static_cast<int>(outputs_.size())) ? windowsDefault : 0;
    keptOutput_ = current_ ? soundIndex_ : -1;   // FoxSDR keeps no chosen output: what a person hears today is the Windows default
}

bool SetupFlow::chooseSoundOutput(int index) {
    if (blocked() || index < 0 || index >= static_cast<int>(outputs_.size())) { return false; }
    soundIndex_ = index;
    soundHeard_ = false;
    soundExhausted_ = false;
    save();
    return true;
}

bool SetupFlow::soundYes() {
    if (blocked() || outputs_.empty() || soundIndex_ < 0 || soundIndex_ >= static_cast<int>(outputs_.size())) { return false; }
    soundHeard_ = true;
    soundExhausted_ = false;
    soundOutput_ = outputs_[static_cast<std::size_t>(soundIndex_)];
    save();
    return true;
}

bool SetupFlow::soundNo() {
    if (blocked() || outputs_.empty()) { return false; }
    soundHeard_ = false;
    if (soundIndex_ + 1 < static_cast<int>(outputs_.size())) {
        ++soundIndex_;
        save();
        return true;
    }
    soundExhausted_ = true;          // every output was tried: Next is allowed, nobody is trapped
    save();
    return false;
}

std::string SetupFlow::soundOutput() const {
    if (soundHeard_ && !soundOutput_.empty()) { return soundOutput_; }
    if (!outputs_.empty() && soundIndex_ >= 0 && soundIndex_ < static_cast<int>(outputs_.size())) { return outputs_[static_cast<std::size_t>(soundIndex_)]; }
    return soundOutput_;
}

// ---- Antennas ----
void SetupFlow::toggleAntenna(Antenna a) {
    if (blocked()) { return; }
    antennas_.toggle(a);
    fitDirty_ = true;
    installDone_ = false;
    save();
}

// ---- Location ----
bool SetupFlow::setCountry(const std::string& code) {
    if (blocked() || !findCountry(code)) { return false; }
    if (location_.countryCode != code) {
        location_.town.clear();             // a town or position belongs to a country
        location_.positionSet = false;
        location_.latDeg = location_.lonDeg = 0.0;
    }
    location_.declined = false;
    location_.countryCode = code;
    save();
    return true;
}

void SetupFlow::setTown(const std::string& town) {
    if (blocked()) { return; }
    location_.declined = false;
    location_.town = town;
    save();
}

bool SetupFlow::setPosition(double latDeg, double lonDeg) {
    if (blocked() || !validPosition(latDeg, lonDeg)) { return false; }
    location_.declined = false;
    location_.positionSet = true;
    location_.latDeg = latDeg;
    location_.lonDeg = lonDeg;
    save();
    return true;
}

bool SetupFlow::pickPlace(const Place& p) {
    if (blocked() || !validPosition(p.latDeg, p.lonDeg)) { return false; }
    location_.declined = false;
    location_.town = p.name;
    location_.positionSet = true;
    location_.latDeg = p.latDeg;
    location_.lonDeg = p.lonDeg;
    save();
    return true;
}

void SetupFlow::declineLocation() {
    if (blocked()) { return; }
    location_ = LocationAnswer{};
    location_.declined = true;          // nothing about the place is kept
    save();
}

void SetupFlow::clearLocation() {
    if (blocked()) { return; }
    location_ = LocationAnswer{};
    save();
}

// ---- Plugins ----
void SetupFlow::setPluginData(const SetupData* data, std::vector<PluginCatalogEntry> catalogue, bool catalogueAvailable) {
    if (blocked()) { return; }
    data_ = data;
    catalogue_ = std::move(catalogue);
    catalogueAvailable_ = catalogueAvailable;
    fitDirty_ = true;
    installed_.clear();
    if (current_) {
        installed_ = current_->installedIds;
        // a plugin put in the folder by hand is there all the same: the catalogue entry whose file has its name
        for (const PluginCatalogEntry& e : catalogue_) {
            const PluginPlatform* pl = e.thisPlatform();
            if (pl && std::find(current_->unmanagedFiles.begin(), current_->unmanagedFiles.end(), pl->file) != current_->unmanagedFiles.end()) { installed_.push_back(e.id); }
        }
    }
    if (!catalogueAvailable_ || !data_) { pluginChoice_ = PluginChoice::Unavailable; }
    else if (pluginChoice_ == PluginChoice::Unavailable) { pluginChoice_ = PluginChoice::Unset; }
}

bool SetupFlow::isInstalled(const std::string& id) const { return std::find(installed_.begin(), installed_.end(), id) != installed_.end(); }

std::vector<std::string> SetupFlow::notInstalled(std::vector<std::string> ids) const {
    ids.erase(std::remove_if(ids.begin(), ids.end(), [this](const std::string& id) { return isInstalled(id); }), ids.end());
    return ids;
}

bool SetupFlow::streetMapsIncluded() const { return ownPluginIncluded(kStreetMapsPlugin); }
bool SetupFlow::aircraftDecoderIncluded() const { return ownPluginIncluded(kAircraftPlugin); }

bool SetupFlow::ownPluginIncluded(const OwnPlugin& own) const {
    if (isInstalled(own.id)) { return true; }
    if (ownPluginSettled(settingsDir_, own)) { return false; }   // they had it and took it out: it is not coming back
    if (!catalogueAvailable_) { return true; }                   // no store to ask now; the program fetches it at a later start
    for (const PluginCatalogEntry& e : catalogue_) {
        if (e.id == own.id) { return e.thisPlatform() != nullptr; }
    }
    return false;
}

const FitResult& SetupFlow::fit() {
    if (fitDirty_) {
        fit_ = data_ ? computeFit(*data_, radioProfile(), antennas_, catalogue_) : FitResult{};
        // The plugins that come by themselves are nobody's to tick (core/own_plugins.hpp): not a row, not counted, not part of "Install all".
        fit_.rows.erase(std::remove_if(fit_.rows.begin(), fit_.rows.end(),
                                       [](const FitRow& r) { return std::any_of(std::begin(kOwnPlugins), std::end(kOwnPlugins), [&r](const OwnPlugin& own) { return r.id == own.id; }); }),
                        fit_.rows.end());
        fitDirty_ = false;
    }
    return fit_;
}

bool SetupFlow::chooseInstallAll() {
    if (blocked() || !data_ || !catalogueAvailable_) { return false; }
    pluginChoice_ = PluginChoice::InstallAll;
    installDone_ = false;
    ticksKept_ = false;
    ticked_ = notInstalled(fit().installAllIds());
    save();
    return true;
}

bool SetupFlow::chooseCustom() {
    if (blocked() || !data_ || !catalogueAvailable_) { return false; }
    pluginChoice_ = PluginChoice::Choose;
    installDone_ = false;
    if (!ticksKept_) { ticked_ = notInstalled(fit().installAllIds()); }   // the default ticks: Works and not experimental
    ticksKept_ = false;
    save();
    return true;
}

bool SetupFlow::tickPlugin(const std::string& id, bool on) {
    if (blocked() || pluginChoice_ != PluginChoice::Choose || isHeldFromSetup(id) || isInstalled(id) || !fit().find(id)) { return false; }
    const auto it = std::find(ticked_.begin(), ticked_.end(), id);
    if (on && it == ticked_.end()) { ticked_.push_back(id); }
    if (!on && it != ticked_.end()) { ticked_.erase(it); }
    installDone_ = false;
    save();
    return true;
}

bool SetupFlow::chooseNoPlugins() {
    if (blocked()) { return false; }
    if (pluginChoice_ == PluginChoice::Unavailable) { return true; }   // no catalogue: there is nothing to choose, setup goes on
    pluginChoice_ = PluginChoice::None;
    ticked_.clear();
    ticksKept_ = false;
    installDone_ = true;
    installReport_ = InstallReport{};
    save();
    return true;
}

InstallReport SetupFlow::installChosen(PluginInstallPort& port, const std::string& pluginsDir) {
    InstallReport rep;
    if (blocked()) { return rep; }
    if (pluginChoice_ == PluginChoice::None || pluginChoice_ == PluginChoice::Unavailable || pluginChoice_ == PluginChoice::Unset) { return rep; }
    const std::vector<std::string> ids = notInstalled(pluginChoice_ == PluginChoice::InstallAll ? fit().installAllIds() : ticked_);
    rep = installPlugins(port, catalogue_, ids, pluginsDir);
    installReport_ = rep;
    installDone_ = true;                  // whatever happened, setup goes on
    save();
    return rep;
}

// ---- Look, Privacy ----
void SetupFlow::chooseLook(Look l) {
    if (blocked()) { return; }
    look_ = l;
    save();
}

void SetupFlow::choosePrivacy(bool sendUsageReports) {
    if (blocked()) { return; }
    usageReports_ = sendUsageReports;
    privacySeen_ = true;
    save();
}

// ---- end ----
bool SetupFlow::finish() {
    if (blocked() || step_ != Step::Privacy || !canNext()) { return false; }
    persist_ = origin_ == Origin::Update ? true : persist_;
    // The marker first: every older reader sees "done" even if the answers file does not make it.
    if (!sys::markFirstRunDone(settingsDir_)) { return false; }
    step_ = Step::Done;
    save();                      // status "done"
    (void)markSetupOffered(settingsDir_);
    requestStreetMaps(settingsDir_, isInstalled(kStreetMapsId));   // finished, so they come with it (core/street_maps.hpp); skipped or closed asks for nothing
    return lastSaveOk_;
}

SetupOutcome SetupFlow::outcome() const {
    SetupOutcome o;
    o.radio = radioOutcome_;
    o.radioId = radioId_;
    o.radioName = radioName_;
    o.radioDriver = radioDriver_;
    o.askAboutRadioAtEveryStart = askRadioAgain_;
    o.soundOutput = soundOutput();
    o.soundHeard = soundHeard_;
    o.antennas = antennas_.ids();
    o.location = location_;
    o.pluginChoice = pluginChoice_;
    o.pluginsInstalled = installReport_.installed;
    o.pluginsFailed = installReport_.failed;
    // A4: the plugins that are installed (or, with no install report, the ones that would be) and need the position
    if (data_) {
        const FitResult now = computeFit(*data_, radioProfile(), antennas_, catalogue_);
        for (const std::string& id : installReport_.installed) {
            for (const FitRow& r : now.rows) { if (r.id == id && r.needsLocation) { o.pluginsNeedingLocation.push_back(id); } }
        }
    }
    o.look = look_;
    o.usageReports = usageReports_;
    if (current_) {
        o.applyUsageReports = usageReports_ != current_->usageReports;
        o.applyLook = look_ != current_->look;
        // the radio changes only when they chose one: from the list, with "Use this radio", or because there was none saved
        o.applyRadio = !radioKept_ && (!current_->hasRadio() || radioPicked_ || radioDriver_ != current_->sourceKind);
        if (current_->positionSet) { o.pluginsNeedingLocation.clear(); }
    }
    return o;
}

// ---- persistence ----------------------------------------------------------------------------------------------------------------------------------------------------------
void SetupFlow::save() {
    if (blocked() || !persist_) { return; }
    json j;
    j["version"] = 1;
    j["status"] = step_ == Step::Done ? kStatusDone : kStatusInProgress;
    j["origin"] = originWord(origin_);
    j["step"] = stepName(step_);
    j["radio"] = {{"outcome", outcomeWord(radioOutcome_)}, {"verdict", verdictWord(radioStatus_.verdict)}, {"id", radioId_}, {"name", radioName_}, {"driver", radioDriver_},
                  {"askAgain", askRadioAgain_}, {"checksRun", checksRun_}, {"failedInARow", failedInARow_}, {"installAttempts", installAttempts_}};
    j["sound"] = {{"output", soundOutput_}, {"heard", soundHeard_}, {"exhausted", soundExhausted_}};
    j["antennas"] = antennas_.ids();
    j["location"] = {{"declined", location_.declined}, {"country", location_.countryCode}, {"town", location_.town}, {"positionSet", location_.positionSet},
                     {"lat", location_.latDeg}, {"lon", location_.lonDeg}};
    j["plugins"] = {{"choice", choiceWord(pluginChoice_)}, {"ticked", ticked_}, {"installDone", installDone_}, {"installed", installReport_.installed}, {"failed", installReport_.failed}};
    j["look"] = lookWord(look_);
    j["privacy"] = {{"usageReports", usageReports_}, {"seen", privacySeen_}};
    json had;   // the first-sound note is not the flow's: it is carried over as it is
    if (readAnswers(settingsDir_, had) && had.contains("firstSound")) { j["firstSound"] = had["firstSound"]; }
    lastSaveOk_ = writeAtomic(answersPath(), j.dump(2, ' ', false, json::error_handler_t::replace));   // like every dump() in this tree: a stray byte in a typed town becomes U+FFFD, never an exception
}

bool SetupFlow::load() {
    json j;
    if (!readAnswers(settingsDir_, j)) { return false; }
    Step s = Step::Radio;
    if (stepFromName(jget<std::string>(j, "step", "radio"), s) && s != Step::Done) { step_ = s; }
    const json r = j.contains("radio") ? j["radio"] : json::object();
    radioOutcome_ = outcomeFromWord(jget<std::string>(r, "outcome", ""));
    radioId_ = jget<std::string>(r, "id", "");
    radioName_ = jget<std::string>(r, "name", "");
    radioDriver_ = jget<std::string>(r, "driver", "");
    askRadioAgain_ = jget<bool>(r, "askAgain", false);
    checksRun_ = jget<int>(r, "checksRun", 0);
    failedInARow_ = jget<int>(r, "failedInARow", 0);
    installAttempts_ = jget<int>(r, "installAttempts", 0);
    const json so = j.contains("sound") ? j["sound"] : json::object();
    soundOutput_ = jget<std::string>(so, "output", "");
    soundHeard_ = jget<bool>(so, "heard", false);
    soundExhausted_ = jget<bool>(so, "exhausted", false);
    antennas_ = AntennaSet::fromIds(jget<std::vector<std::string>>(j, "antennas", {}));
    const json lo = j.contains("location") ? j["location"] : json::object();
    location_.declined = jget<bool>(lo, "declined", false);
    location_.countryCode = jget<std::string>(lo, "country", "");
    location_.town = jget<std::string>(lo, "town", "");
    location_.positionSet = jget<bool>(lo, "positionSet", false);
    location_.latDeg = jget<double>(lo, "lat", 0.0);
    location_.lonDeg = jget<double>(lo, "lon", 0.0);
    if (location_.positionSet && !validPosition(location_.latDeg, location_.lonDeg)) { location_.positionSet = false; location_.latDeg = location_.lonDeg = 0.0; }
    if (!location_.countryCode.empty() && !findCountry(location_.countryCode)) { location_.countryCode.clear(); }
    const json pl = j.contains("plugins") ? j["plugins"] : json::object();
    pluginChoice_ = choiceFromWord(jget<std::string>(pl, "choice", ""));
    ticked_ = jget<std::vector<std::string>>(pl, "ticked", {});
    installDone_ = jget<bool>(pl, "installDone", false);
    installReport_.installed = jget<std::vector<std::string>>(pl, "installed", {});
    installReport_.failed = jget<std::vector<std::string>>(pl, "failed", {});
    Look lk = Look::Simple;
    if (lookFromWord(jget<std::string>(j, "look", ""), lk)) { look_ = lk; }
    const json pv = j.contains("privacy") ? j["privacy"] : json::object();
    usageReports_ = jget<bool>(pv, "usageReports", true);
    privacySeen_ = jget<bool>(pv, "seen", false);
    // A step that needs a fresh check (the radio) is not trusted on a resume: when the saved radio outcome says nothing worked, the person is shown the Radio step again.
    if (step_ > Step::Radio && radioOutcome_ == RadioOutcome::Unset) { step_ = Step::Radio; }
    fitDirty_ = true;
    return true;
}

}  // namespace cascade::core::setup
