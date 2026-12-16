// setup_flow.hpp - the first-run setup of 0.99.121 as a tested state machine (lane SM1). No window code: lane SW1 draws every screen from this model.
//
// THE OWNER'S DESIGN (11 Dec 2026): setup is its own window, shown BEFORE FoxSDR opens. Steps, in this order: Radio, Sound, Antennas, Location, Plugins, Look, Privacy; then
// FoxSDR opens already playing. THERE IS NO "SKIP SETUP" ANYWHERE. A step that fails must not trap the person: the way on appears only after the step was really tried and failed.
//
// WHAT THE MODEL OWNS
//   - the step order, what each step needs before "Next" is allowed, and Back (never loses an answer);
//   - the radio step's ways on (see RadioWay), driven by lane RK1's radio check through the RadioCheckPort interface below: this file never talks to a radio;
//   - the Sound step (a test tune, the outputs tried in turn), the Antennas step (core/setup_fit.hpp AntennaSet), the Location step, the Plugins step (core/setup_fit.hpp computeFit and
//     installPlugins), the Look step and the Privacy step;
//   - the answers, written beside the settings after EVERY change (SetupStore), so a setup closed half way starts again at the step it was on;
//   - who setup may run as (A6): never elevated, and only as the account that owns the desktop; otherwise it stops before writing a setting or a plugin.
//
// WHEN SETUP RUNS (setupNeed): once, on a NEW profile; never after an update; never forced on an existing profile; run again only by the person (the menu row). A profile is existing when
// it has a config.json (every 0.99.120 profile does) or the old marker `first-run-done`, and then setupNeed is NotNeeded - whatever else is in the folder. A new profile that closed setup
// half way (an in-progress answers file of origin "new-profile") is Resume. The old logic, core/sys_first_run.hpp firstRunNeeded(), is left as it was for its other callers.
//
// NOTHING IS SENT. No step, antenna, location, look or plugin choice goes into usage reports, fault reports or any request. Counting who reaches each screen is wanted but is NEW sent
// data: it would hook in at SetupFlow::enterStep() (the one place every screen is entered from) - and nothing is built there.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_SETUP_FLOW_HPP
#define CASCADE_CORE_SETUP_FLOW_HPP

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "core/i18n.hpp"
#include "core/own_plugins.hpp"
#include "core/setup_fit.hpp"

namespace cascade::core { struct AppConfig; }

namespace cascade::core::setup {

enum class Step : std::uint8_t { Radio, Sound, Antennas, Location, Plugins, Look, Privacy, Done };
inline constexpr int kStepCount = 7;                 // the seven the person sees; Done is the end
const char* stepName(Step s);                        // "radio", "sound", "antennas", "location", "plugins", "look", "privacy", "done"
bool stepFromName(const std::string& name, Step& out);

// ---- A6: who setup runs as -----------------------------------------------------------------------------------------------------------------------------------------
struct Identity {
    std::string accountId;       // the account's SID (Windows) or numeric user id: "" = could not be told
    std::string name;            // for the message only
    bool elevated = false;       // running with an administrator's full token
};
class IdentityPort {
public:
    virtual ~IdentityPort() = default;
    virtual Identity processIdentity() = 0;          // who this process is
    virtual Identity desktopOwner() = 0;             // who owns the desktop (Windows: the account of the shell process; Linux: the logged-in user)
};
enum class RunGuard : std::uint8_t { Ok, Elevated, OtherAccount, Unknown };
// Ok only when both identities are known, the process is NOT elevated and it is the account that owns the desktop. Elevated wins over OtherAccount (an administrator started by
// another account is both: the message names the first thing to fix).
RunGuard checkRunIdentity(IdentityPort& port);
const char* runGuardLine(RunGuard g);                // one plain sentence for the stop screen, through tr(); "" for Ok
// This machine's real identities (Windows: token of this process and of the shell process; reads only; touches no window).
IdentityPort& systemIdentityPort();

// ---- the radio step (lane RK1's check, through a port) ---------------------------------------------------------------------------------------------------------------
enum class RadioVerdict : std::uint8_t {
    NotChecked,
    Ready,                 // found, driver good, opens, hears a signal
    NoRadio,               // nothing FoxSDR knows is on USB
    DriverMissing,         // found, the driver is not installed (FoxSDR can install it)
    DriverInstallFailed,   // the automatic install was really tried and failed
    NeedsMakerSoftware,    // a radio FoxSDR cannot install for (SDRplay): says what and from where, rechecks by itself
    Busy,                  // another program holds the radio (never a driver fault)
    NoSignal,              // works, hears nothing above the floor after the second look (A1)
    OpenFailed,            // found, driver good, would not open for another reason
};
struct RadioCandidate {
    std::string id, name, driver;
    bool usable = false;
    RadioProfile profile;
};
struct RadioStatus {
    RadioVerdict verdict = RadioVerdict::NotChecked;
    std::string holder;                       // Busy: the program holding it, when the tree can tell
    std::vector<RadioCandidate> radios;       // A3: every radio found, each tested
    std::string selectedId;                   // the one FoxSDR uses first (the first usable one is pre-selected by the check)
};
class RadioCheckPort {
public:
    virtual ~RadioCheckPort() = default;
    virtual RadioStatus check() = 0;          // the four rows: on USB, driver, opens, receiving a signal
    virtual RadioStatus installDriver() = 0;  // the driver install FoxSDR can do, then a retest; the answer is the retest's
};
// What lets the person move on from the radio step.
enum class RadioWay : std::uint8_t {
    None,            // nothing yet: the step was not really tried and failed
    Next,            // the radio is ready
    CarryOnAnyway,   // works but hears nothing: shown at once (not a driver fault)
    WithoutRadio,    // "Open FoxSDR without a radio" / "I don't have a radio yet": after a real failure
};
// How the radio step ended.
enum class RadioOutcome : std::uint8_t { Unset, Working, WorkingNoSignal, None };

// ---- the answers ---------------------------------------------------------------------------------------------------------------------------------------------------
enum class Look : std::uint8_t { Simple, Standard, Classic };
const char* lookWord(Look l);                        // "simple", "standard", "classic"
bool lookFromWord(const std::string& w, Look& out);

enum class PluginChoice : std::uint8_t { Unset, InstallAll, Choose, None, Unavailable };

struct LocationAnswer {
    bool declined = false;                   // "I'd rather not say"
    std::string countryCode;                 // ISO 3166 alpha-2, "" = not chosen
    std::string town;                        // free text or the name of the picked place
    bool positionSet = false;
    double latDeg = 0.0, lonDeg = 0.0;
    bool operator==(const LocationAnswer&) const = default;
};
struct Place {
    std::string name;                        // "Manchester Airport"
    double latDeg = 0.0, lonDeg = 0.0;
};
// What place data the tree ships: the countries (core/countries.hpp: code, name, region) and the airports of core/airband_data (name, country, position). There is NO town list: the nearest
// town is free text, or the nearest AIRPORT of the country is picked and its position used. (Report: what a town list would need.)
std::vector<Place> placesForCountry(const std::string& countryCode);          // airports of the country, by name
// The nearest airport to a typed position, within the country.
bool nearestPlace(const std::string& countryCode, double latDeg, double lonDeg, Place& out);
bool validPosition(double latDeg, double lonDeg);

// The sentence the Location screen shows under the fields: the owner's own wording (approved 16 Dec 2026). Not to be changed without him.
inline constexpr const char* kLocationPrivacyDraft = FOX_TR_NOOP("FoxSDR keeps your position on your computer. Street maps come from OpenStreetMap, whose server sees your internet address and which area the map shows, down to about a street when you zoom right in. You can turn street maps off in Standard view, under Plugins.");

struct SetupOutcome {
    RadioOutcome radio = RadioOutcome::Unset;
    std::string radioId, radioName, radioDriver;
    bool askAboutRadioAtEveryStart = false;  // a refused driver install, a busy radio: FoxSDR asks again at every start
    std::string soundOutput;
    bool soundHeard = false;                 // the person said yes to the tune on that output: only then is it applied to the engine (a merely last-tried output is not a choice)
    std::vector<std::string> antennas;       // ids, card order
    LocationAnswer location;
    PluginChoice pluginChoice = PluginChoice::Unset;
    std::vector<std::string> pluginsInstalled, pluginsFailed;
    std::vector<std::string> pluginsNeedingLocation;   // A4: installed, and part of what they show needs the position: the Simple view asks for it when it is needed
    Look look = Look::Simple;
    bool usageReports = true;                // today's default (owner decision); the wizard shows it and lets the person turn it off
    // FALSE when the person already had this and did not change it (CurrentSettings): then nothing is written, applied or sent for it. A new person: all true.
    bool applyUsageReports = true;
    bool applyRadio = true;
    bool applyLook = true;
    bool locationNeededButMissing() const { return !pluginsNeedingLocation.empty() && !location.positionSet; }
};

// ---- what a person who updates already has --------------------------------------------------------------------------------------------------------------------------
// Read from their settings before the setup opens (setup_host.hpp: readCurrentSettings). Every step starts from it, and only what the person changes is written back.
struct CurrentSettings {
    std::string sourceKind;                  // config "sourceKind"; "" or "siggen": no saved radio
    std::string radioName;                   // what the Radio step calls the saved radio ("RTL-SDR"): never a serial number
    bool positionSet = false;
    double latDeg = 0.0, lonDeg = 0.0;
    Look look = Look::Standard;              // the face they see today: an update never moves them to Simple
    bool usageReports = true;                // their own choice, as saved
    std::vector<std::string> installedIds;   // plugins the plugin manifest records and the folder still holds
    std::vector<std::string> unmanagedFiles; // plugin files put there by hand
    bool hasRadio() const { return !sourceKind.empty() && sourceKind != "siggen"; }
    int installedCount() const { return static_cast<int>(installedIds.size() + unmanagedFiles.size()); }
};

// Writes the outcome into the settings the host owns, through the config's own fields: the receiver position (only when a position was given), the usage-reports switch and the source
// kind (the radio's driver word, when a radio worked). NOT the look: core/setup_look.hpp setLook() is the one writer of AppConfig::uiLook. Returns false and changes nothing when `cfg` is null.
bool applyOutcomeToConfig(const SetupOutcome& o, AppConfig* cfg);

// ---- the look: which program opens ---------------------------------------------------------------------------------------------------------------------------------
struct LaunchTarget {
    std::string program;         // "foxsdr-slint.exe" or "cascade.exe"
    bool lookHonoured = true;    // false: the chosen look cannot open in this install (no install answers so since 2026-12-15: the Store package now holds both programs)
};
LaunchTarget launchTargetFor(Look look, bool storePackage);

// ---- persistence -----------------------------------------------------------------------------------------------------------------------------------------------------
// Update: a profile that already has settings and has not been offered this setup yet: it is opened ONCE, filled in with what they have.
enum class SetupNeed : std::uint8_t { NotNeeded, Fresh, Resume, Update };
inline constexpr const char* kSetupFile = "first-run-setup.json";
// The offer was made (finished, skipped or closed): the setup never comes back by itself. An empty marker beside the settings.
inline constexpr const char* kSetupOfferedFile = "setup-offered";
bool markSetupOffered(const std::filesystem::path& settingsDir);
// The question the program asks at every start, before it opens its window.
SetupNeed setupNeed(const std::filesystem::path& settingsDir);
// THE SETUP HAS BEEN ON THIS PROFILE'S SCREEN (0.99.122): finished, skipped, "Not now" or closed early. The record a start writes for a new profile before anything is shown
// has no step and does not count; the setup itself writes its step as soon as its first radio check has run.
bool setupWasShown(const std::filesystem::path& settingsDir);
// WHOSE PROFILE THIS IS, DECIDED ONCE (0.99.122): the restore that finds nothing of a person's here writes this record before anything else of the run can write into the
// folder, so every later setupNeed() answers Resume - whatever settings file has appeared since. Writes nothing over a record that is there.
bool markNewProfile(const std::filesystem::path& settingsDir);
// FIRST SOUND IS OWED to a profile this version found new, until the search has been answered once (a station tuned, "no station", or the person's own hand).
// Kept in the setup's own record; a profile without it (anybody who had settings, or a record from 0.99.121) is never owed one.
bool firstSoundOwed(const std::filesystem::path& settingsDir);
bool markFirstSoundAnswered(const std::filesystem::path& settingsDir);

// ---- the flow ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Update: the one offer to a person who already has settings. Nothing at all is written until they finish.
enum class Origin : std::uint8_t { NewProfile, Rerun, Update };

class SetupFlow {
public:
    // `guard` is the A6 result for this process. Anything but Ok makes the flow blocked: it holds the stop sentence and writes NOTHING (no settings, no answers file, no plugins).
    SetupFlow(std::filesystem::path settingsDir, Origin origin, RunGuard guard = RunGuard::Ok);

    // Starts a flow the way the program would: NewProfile when setupNeed says Fresh or Resume (Resume loads the saved answers and the step), Rerun otherwise (prefilled from the last
    // done setup, at the Radio step). Returns false when setup is not needed and `origin` is NewProfile.
    static bool open(const std::filesystem::path& settingsDir, Origin origin, RunGuard guard, SetupFlow& out);

    // The settings an existing person already has: every step starts from them. Call once, after open().
    void startFrom(const CurrentSettings& now);
    const CurrentSettings* current() const { return current_ ? &*current_ : nullptr; }
    Origin origin() const { return origin_; }
    bool radioKept() const { return radioKept_; }     // the saved radio is kept as it is: no check runs
    void checkRadioAgain() { radioKept_ = false; }
    void keepRadio();
    void radioPicked() { radioPicked_ = true; }       // the person chose a radio from the list, or pressed "Use this radio"
    bool soundKept() const;                           // the output FoxSDR uses today is selected: nothing to confirm

    bool blocked() const { return guard_ != RunGuard::Ok; }
    std::string blockedLine() const;

    Step step() const { return step_; }
    bool finished() const { return step_ == Step::Done; }
    int stepNumber() const { return static_cast<int>(step_) + 1; }    // "Step 3 of 7"
    bool canNext() const;
    bool next();                              // false, nothing changes, when canNext is false (or the Radio step needs a way on: takeWayOn)
    bool back();                              // false at the first step; never loses an answer
    bool resumed() const { return resumed_; }

    // ---- Radio ----
    const RadioStatus& radioStatus() const { return radioStatus_; }
    RadioStatus runRadioCheck(RadioCheckPort& port);
    RadioStatus runDriverInstall(RadioCheckPort& port);   // only when the last verdict is DriverMissing or DriverInstallFailed (Try again); otherwise returns the status unchanged
    RadioWay radioWay() const;
    bool takeWayOn(RadioWay way);             // CarryOnAnyway or WithoutRadio, only when it is the way currently offered; moves on to Sound
    bool chooseRadio(const std::string& id);  // A3: only a usable radio
    RadioOutcome radioOutcome() const { return radioOutcome_; }
    int failedChecksInARow() const { return failedInARow_; }
    int driverInstallAttempts() const { return installAttempts_; }
    RadioProfile radioProfile() const;        // the chosen radio's, or no-radio

    // ---- Sound ----
    void setSoundOutputs(const std::vector<std::string>& names, int windowsDefault = 0);
    const std::vector<std::string>& soundOutputs() const { return outputs_; }
    int soundIndex() const { return soundIndex_; }
    bool soundHeard() const { return soundHeard_; }
    bool soundExhausted() const { return soundExhausted_; }
    bool chooseSoundOutput(int index);        // the person picks one by hand: it must be heard again
    bool soundYes();                          // "Yes, I can hear it"
    bool soundNo();                           // "No, I can't hear it": tries the next output by itself; false when there is none left (then Next is allowed)
    std::string soundOutput() const;

    // ---- Antennas ----
    const AntennaSet& antennas() const { return antennas_; }
    void toggleAntenna(Antenna a);
    int antennaCount() const { return static_cast<int>(antennas_.size()); }   // "2 antennas ticked"

    // ---- Location ----
    const LocationAnswer& location() const { return location_; }
    bool setCountry(const std::string& code);
    void setTown(const std::string& town);
    bool setPosition(double latDeg, double lonDeg);
    bool pickPlace(const Place& p);
    void declineLocation();                   // "I'd rather not say": nothing about the place is kept
    void clearLocation();

    // ---- Plugins ----
    // The data and the catalogue. `catalogueAvailable` false = the catalogue could not be fetched (no internet): the step says so in one line and goes on.
    void setPluginData(const SetupData* data, std::vector<PluginCatalogEntry> catalogue, bool catalogueAvailable = true);
    const FitResult& fit();
    PluginChoice pluginChoice() const { return pluginChoice_; }
    bool chooseInstallAll();
    bool chooseCustom();                      // "Let me choose": starts from the default ticks
    bool tickPlugin(const std::string& id, bool on);   // only in Choose; refuses held plugins, unknown ids
    const std::vector<std::string>& tickedPlugins() const { return ticked_; }
    bool chooseNoPlugins();
    // A plugin the person already has (CurrentSettings): shown as installed, never downloaded again.
    // Whether the plugins page may say "Street maps: included" (core/street_maps.hpp): they are there already, or finishing the setup will bring them.
    bool streetMapsIncluded() const;
    bool aircraftDecoderIncluded() const;   // the same for "Aircraft decoder: included" (core/own_plugins.hpp)
    bool ownPluginIncluded(const cascade::core::OwnPlugin& own) const;
    bool isInstalled(const std::string& id) const;
    // Installs what the choice names into `pluginsDir` through `port`. Setup goes on whatever happens: offline or failed installs end in one line.
    InstallReport installChosen(PluginInstallPort& port, const std::string& pluginsDir);
    bool pluginsInstalledDone() const { return installDone_; }
    const InstallReport& installReport() const { return installReport_; }

    // ---- Look ----
    Look look() const { return look_; }
    void chooseLook(Look l);

    // ---- Privacy ----
    bool usageReports() const { return usageReports_; }
    bool privacySeen() const { return privacySeen_; }
    void choosePrivacy(bool sendUsageReports);   // seeing the switch and pressing on is the choice; the default stays ON

    // ---- end ----
    // Allowed only from Privacy with canNext. Writes the done marker (core/sys_first_run.hpp kFirstRunMarker) and the final answers. Returns false when blocked or not allowed.
    bool finish();
    SetupOutcome outcome() const;

    // The answers file.
    std::filesystem::path answersPath() const { return settingsDir_ / kSetupFile; }
    bool saved() const { return lastSaveOk_; }
    // The place entry on its own (setup_host Mode::Place) uses the flow only to hold the country / town / position answers: nothing it does may touch the answers file (that would flip a half-done
    // setup to "not needed"). After this call save() writes nothing.
    void keepNothing() { persist_ = false; }

private:
    void enterStep(Step s);
    void save();
    bool load();
    bool nextAllowedForRadio() const;

    std::filesystem::path settingsDir_;
    Origin origin_;
    RunGuard guard_;
    Step step_ = Step::Radio;
    bool resumed_ = false;
    bool lastSaveOk_ = true;
    bool persist_ = true;
    std::optional<CurrentSettings> current_;
    bool radioKept_ = false;
    bool radioPicked_ = false;
    int keptOutput_ = -1;

    RadioStatus radioStatus_;
    RadioOutcome radioOutcome_ = RadioOutcome::Unset;
    std::string radioId_, radioName_, radioDriver_;
    int checksRun_ = 0, failedInARow_ = 0, installAttempts_ = 0;
    bool askRadioAgain_ = false;

    std::vector<std::string> outputs_;
    int soundIndex_ = 0;
    bool soundHeard_ = false, soundExhausted_ = false;
    std::string soundOutput_;

    AntennaSet antennas_;
    LocationAnswer location_;

    const SetupData* data_ = nullptr;
    std::vector<PluginCatalogEntry> catalogue_;
    bool catalogueAvailable_ = true;
    bool fitDirty_ = true;
    FitResult fit_;
    PluginChoice pluginChoice_ = PluginChoice::Unset;
    std::vector<std::string> ticked_;
    std::vector<std::string> installed_;     // what was there before this setup
    std::vector<std::string> notInstalled(std::vector<std::string> ids) const;
    bool installDone_ = false;
    bool ticksKept_ = false;                 // the list was left by Back: its ticks are shown again
    InstallReport installReport_;

    Look look_ = Look::Simple;
    bool usageReports_ = true;
    bool privacySeen_ = false;
};

}  // namespace cascade::core::setup

#endif  // CASCADE_CORE_SETUP_FLOW_HPP
