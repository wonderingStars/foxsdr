// setup_host.hpp - THE FIRST-RUN SETUP WINDOW'S BRAIN (0.99.121, lane SW1). No window code: the Slint window (src/slint/setup_win_publish.cpp) draws a SetupView and sends actions back.
//
// WHAT THIS JOINS. lane SM1's SetupFlow (the steps, what each needs, the answers, the files) and lane RK1's RadioCheck (the four rows, the verdicts, the buttons). The flow decides
// what may happen; the check says what the radio did; this class holds both, tells the flow what the check settled on (RadioCheckAdapter), and turns the two into ONE plain picture
// (SetupView) per screen. It decides no rule of its own: every button on a screen is one the model offered, and every press goes to the model that owns it.
//
// THREADS. step() is the worker's turn (it may block in a hook: the driver install waits for a person's Windows prompt, an open takes seconds); everything else is the window thread's.
// The plugin installs run on a thread of their own and are handed to the flow, finished, through a replay port, so the flow is only ever touched by the window thread.
//
// NOTHING IS SENT. No screen, button, choice or count leaves this process. Counting who reaches each screen would hook in at SetupHost::show() (the one place a screen is entered from);
// nothing is built there.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_SETUP_HOST_HPP
#define CASCADE_CORE_SETUP_HOST_HPP

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "core/setup_flow.hpp"
#include "core/setup_radio_check.hpp"

namespace cascade::core::setup {

// ---- the sound step's port: the test tune on a named output ------------------------------------------------------------------------------------------------------------
class SoundPort {
public:
    struct Outputs {
        std::vector<std::string> names;
        int windowsDefault = 0;
        std::vector<int> iface;     // one for each name: kSoundOld, kSoundNew or kSoundOther; empty = not known (nothing is paired)
        int mapper = -1;            // the old interface's stand-in for "whatever Windows' default is now" (the Sound Mapper), -1 = none
    };
    static constexpr int kSoundOther = 0;
    static constexpr int kSoundOld = 1;   // Windows MME: names cut at 31 letters
    static constexpr int kSoundNew = 2;   // Windows WASAPI: whole names
    virtual ~SoundPort() = default;
    virtual Outputs outputs() = 0;
    virtual void playTune(int index) = 0;     // starts the short test tune on that output, replacing one that is playing
    virtual void stopTune() = 0;
};
// THE SETUP'S ROWS (0.99.122): one for each real output, with its whole name. Windows lists an output twice, once through the old sound interface (name cut at 31 letters) and
// once through the newer one. The two are one row when the cut name fits exactly one whole name (the lists carry no device identity).
struct SoundRow {
    std::string title;   // the whole name, what the person reads
    std::string apply;   // the name the finish looks for in the engine's list
    int play = 0;        // the port's index for the tune
};
struct SoundRows {
    std::vector<SoundRow> rows;
    int windowsDefault = -1;   // the row tagged "Windows default"
};
SoundRows soundRowsFor(const SoundPort::Outputs& outputs);
// The silent sink every test uses (and any run that must make no sound): it records what it was asked and plays nothing.
class SilentSoundPort : public SoundPort {
public:
    explicit SilentSoundPort(std::vector<std::string> names = {}, int windowsDefault = 0) { out_.names = std::move(names); out_.windowsDefault = windowsDefault; }
    Outputs outputs() override { ++listed; return out_; }
    void playTune(int index) override { played.push_back(index); playing = true; }
    void stopTune() override { ++stops; playing = false; }
    Outputs out_;
    std::vector<int> played;
    int stops = 0;
    int listed = 0;
    bool playing = false;
};
// (The real one, over PortAudio, lives with the program's window: src/slint/setup_win_sound.cpp.)

// ---- the radio check, as the flow's port --------------------------------------------------------------------------------------------------------------------------------
// RK1's thirteen verdicts, as SM1's eight: Ready, NoRadio, DriverNeeded->DriverMissing, InstallFailed->DriverInstallFailed, MakerSoftware->NeedsMakerSoftware, Busy, NoSignal,
// OpenFailed; CannotCheck (the bus could not be read) -> OpenFailed; LinuxStep -> NeedsMakerSoftware. The three that are not an answer yet (Checking, Installing, Retesting) have
// none: NotChecked.
RadioVerdict mapVerdict(setupcheck::Verdict v);
// The config's source kind of a radio family ("rtlsdr", "airspy", ...; a SoapySDR family's is "soapy"; "" when the family is not one).
std::string driverWordForFamily(const std::string& family);
// "<family>:<vid>:<pid>:<n>": the same radio is the same id on the next run (n counts the radios of that kind before it).
std::vector<std::string> radioIdsFor(const std::vector<setupcheck::RadioEntry>& radios);
RadioStatus statusFromSnapshot(const setupcheck::Snapshot& s);

// The flow asks "what did the check say?"; the answer is the check's last SETTLED snapshot (the host hands it over when settledRuns moved).
class RadioCheckAdapter : public RadioCheckPort {
public:
    void settle(const setupcheck::Snapshot& s) { last_ = s; }
    RadioStatus check() override { return statusFromSnapshot(last_); }
    RadioStatus installDriver() override { return statusFromSnapshot(last_); }
private:
    setupcheck::Snapshot last_;
};

// ---- what the window draws ---------------------------------------------------------------------------------------------------------------------------------------------
enum class Screen : std::uint8_t {
    Welcome,        // 1
    Blocked,        // A6: setup runs as the ordinary user, never elevated: one stop screen
    Radio,          // 2 to 8b: the four rows and the panel
    Radios,         // 8c: more than one radio
    Sound,          // 9
    Antennas,       // 10
    Location,       // 11
    PluginsAsk,     // 12
    PluginsChoose,  // 13
    PluginsInstall, // 14
    Look,           // 15
    Privacy,        // 16
    Done,           // 17
    FixAsk          // A5: "Your radio is not working. Fix it now?"
};
const char* screenName(Screen s);

struct ViewRow { int state = 0; std::string label, text; };      // 0 waiting, 1 testing, 2 good, 3 needs action, 4 failed (RowState)
struct ViewButton {
    std::string id;           // the act() word
    std::string label;
    int kind = 0;             // 0 primary, 1 secondary, 2 link
    bool enabled = true;
};
struct ViewItem {
    std::string id;           // what act() is given back
    std::string title, sub, tag;
    std::string group;        // plugins: the group heading this row sits under ("" none)
    std::string state;        // a status line at the right (radios: "Ready"; installs: "Installed")
    int icon = 0;             // a small drawing, see setup_win_publish
    int tone = 0;             // 0 plain, 1 good, 2 warn, 3 bad
    bool selected = false;    // the radio / output / look the person has chosen
    bool ticked = false;      // a box (antennas, plugins)
    bool enabled = true;
    bool dim = false;
    std::string actionId;     // a button of its own on the row ("" none): "Install driver" on a radio that needs it
    std::string actionLabel;
};
struct ViewPanel {
    bool shown = false;
    int tone = 0;             // 0 plain, 1 amber, 2 red
    int icon = 0;
    std::string title, text;
};
struct SetupView {
    Screen screen = Screen::Welcome;
    int stepNumber = 0;       // 0: no "Step n of 7" (welcome, done, the stop screen, the sheet)
    int stepCount = kStepCount;
    std::string stepName;
    std::string stepLine;     // "Step 2 of 7: Sound" ("" when stepNumber is 0)
    std::string backLabel;
    std::string windowTitle;
    std::string title, subtitle;
    std::vector<ViewRow> rows;
    ViewPanel panel;
    std::vector<std::string> notes;       // small muted lines under the panel
    std::vector<ViewItem> items;
    std::vector<ViewButton> buttons;      // the footer's right side, the primary last
    bool canBack = false;
    std::string footNote;                 // "2 antennas ticked", "10 of 13 ticked"
    bool busy = false;                    // something is running: a spinner, nothing to press
    double progress = -1.0;               // 0..1 for the installs, -1 none
    // Location
    std::vector<std::string> countries;   // names, through tr()
    int countryIndex = -1;
    int countryShowAt = -1;         // the list opens here: the chosen country, else the one Windows is set to (shown, not chosen)
    std::string town;
    std::string privacyLine;
    // Privacy
    bool usageReports = true;
    // Plugins ask
    int pluginCount = 0;
    std::string setupLine;                // "RTL-SDR with telescopic rods and a long wire"
    std::string legalLine;
    std::string includedLine;             // the plugins page: the plugins that come by themselves, one line each ("Street maps: included"), never a tick box
    unsigned generation = 0;              // bumps when the picture may have changed
};

// ---- the ports of one setup -----------------------------------------------------------------------------------------------------------------------------------------------
struct FinishPorts {
    std::string configPath;                                   // config.json of this profile ("" = a hermetic run: nothing is saved)
    bool storePackage = false;
    // SV1's one writer of the saved Simple view choice, told Simple (on) and Standard (off); the Classic choice leaves it as it was (windowmode::setMode, the one rule). Returns false when it could not be saved. Store 2 of setLook().
    std::function<bool(Look)> saveViewChoice;
    // Store 1 of setLook(): AppConfig::uiLook through the running engine's interface half (setupwin::liveLookPorts). Empty: the file.
    std::function<bool(Look)> saveUiLook;
    // The existing hand-over's remembered window choice (core/window_handover.hpp). Defaults to handover::writeChoice.
    std::function<bool(const std::string& configPath, bool legacy)> saveWindowChoice;
    // The running program's way to apply the outcome (the position, the usage-reports switch, the radio) through the engine's own commands: the engine already holds the settings, and
    // a file written beside it would be overwritten by its next save. When set, it is used INSTEAD of writing config.json (returns true when it applied). A hermetic test, or a run
    // with no engine, leaves it empty and the outcome goes into the file.
    std::function<bool(const SetupOutcome&)> applyToEngine;
    // Place mode's way to keep the position: the running engine's SET_POSITION in the program. Empty: the file (a run with no engine).
    std::function<bool(double latDeg, double lonDeg)> setPosition;
};
struct HostPorts {
    std::filesystem::path settingsDir;                        // the folder holding config.json
    Origin origin = Origin::NewProfile;
    RunGuard guard = RunGuard::Ok;
    setupcheck::Hooks radioHooks;                             // inventory, open, listen, install: the real ones, or a test's
    std::shared_ptr<SoundPort> sound;
    std::shared_ptr<PluginInstallPort> plugins;
    std::string pluginsDir;
    const SetupData* data = nullptr;
    std::vector<PluginCatalogEntry> catalogue;
    bool catalogueAvailable = true;
    // When set, the catalogue is NOT read at the start: the host asks for it (on the worker thread, in runCatalogueLoad) only when the Plugins step is reached, so nothing is fetched before the
    // person gets there. `catalogue` / `catalogueAvailable` above are then ignored. false: the store could not be reached (the Plugins step says so and goes on).
    std::function<bool(std::vector<PluginCatalogEntry>& out)> loadCatalogue;
    FinishPorts finish;
    std::function<bool(const std::string& url)> openUrl;     // the maker's page, in the person's browser
    std::function<void(const std::string& text)> copyText;   // the Linux step's lines
    // What an existing person already has (Origin::Update, and "run setup again" from the menu). Empty: a new person.
    std::optional<CurrentSettings> current;
    std::int64_t today = 0;                                   // FixAsk: the day number (setupcheck::dayNumber) the question is marked with
};

// What the end did (recorded, never started here: the program does the start).
struct FinishResult {
    bool done = false;
    bool configSaved = false;
    bool faceSaved = false;
    Look look = Look::Simple;
    bool classic = false;                    // the Legacy window will open
    bool lookHonoured = true;
    std::string program;                     // the program that opens next
    bool playing = false;                    // a radio passed: FoxSDR opens already playing
    std::string note;                        // one line for the Done screen when something could not be kept
};
// The end, with its ports: loads the profile's config, applies the outcome (applyOutcomeToConfig), saves it, then keeps the look's choice: Simple and Standard through SV1's writer, Classic
// through the hand-over's remembered window choice. Nothing is started. `outcome` is flow.outcome().
FinishResult applyFinish(const SetupOutcome& outcome, const FinishPorts& ports);

// ---- what an existing person has ----------------------------------------------------------------------------------------------------------------------------------------
// Reads it from the settings file, the window-choice file and the plugin folder. READS ONLY. `simpleViewOn` answers from the config's view3d text whether the Simple view is the
// saved face; `handedFromClassic` is true when the Classic window started this one. False when there is no settings path.
bool readCurrentSettings(const std::string& configPath, const std::string& pluginsDir, const std::function<bool(const std::string& view3d)>& simpleViewOn, bool handedFromClassic,
                         CurrentSettings& out);

// A new person's finished setup with the Classic look: the new window hands over before it opens (setup_win_run.cpp runAtStart).
inline bool newPersonGoesToClassic(bool finished, Look look) { return finished && look == Look::Classic; }

// After the first-time setup: is a radio left in use that the station search should take? Finished with a working radio, or closed before the end with one selected.
inline bool setupLeavesARadioPlaying(bool firstTimeSetup, bool finished, bool playing, bool leftSelected) { return firstTimeSetup && ((finished && playing) || leftSelected); }

// ---- the host --------------------------------------------------------------------------------------------------------------------------------------------------------------------
class SetupHost {
public:
    enum class Mode : std::uint8_t { Setup, Sheet, Place };
    // Setup: the whole flow (new profile, resume or rerun). Sheet: the existing user's "Fix it now?" question, then the Radio step alone.
    // Place: the country-and-town entry ALONE (SV1's place card, any face that needs a position): no steps before or after it; "Save" keeps the position and closes, "Not now" closes.
    SetupHost(HostPorts ports, Mode mode = Mode::Setup);
    ~SetupHost();
    SetupHost(const SetupHost&) = delete;
    SetupHost& operator=(const SetupHost&) = delete;

    // false: Setup mode and setup is not needed for a NewProfile (an existing profile).
    bool valid() const { return valid_; }
    Mode mode() const { return mode_; }

    void step();                          // the worker's turn: the radio check's step(). Never call it from the window thread.
    void runCatalogueLoad();              // the worker's turn too: reads the plugin catalogue once, when the Plugins step asked for it (HostPorts::loadCatalogue)
    void deviceChanged();                 // a radio was plugged in or pulled out (any thread): the waiting check tests it by itself
    void poll();                          // the window thread's turn: tells the flow what the check settled on, finishes installs. Cheap.
    SetupView view();
    // A button or a choice. ids: see act() in setup_host.cpp (documented there). Returns false when it was refused.
    bool act(const std::string& id, int arg = 0, const std::string& text = std::string());
    // The name the finish applies for the output the person said yes to (the row's title is the whole name; the engine's list may carry the cut one).
    std::string soundApplyName(const std::string& title);

    // The window was closed (or the program is closing it): records that the offer was made to an existing person. Changes nothing else.
    void noteClosed();
    // The radio check opened a radio for someone who has a saved one (or had none), and they did not choose another: the program puts their source back.
    bool radioToRestore() const;
    bool finished() const { return closed_; }                 // the window should close
    const FinishResult& result() const { return result_; }
    bool openedFoxSdr() const { return openFoxSdr_; }          // the person chose to open FoxSDR (or the sheet ended)
    SetupFlow& flow() { return flow_; }
    setupcheck::RadioCheck& check() { return *cur(); }
    Screen screen() const;
    bool sheetFixPressed() const { return sheetFix_; }
    // The radio the check last settled on and the person would use ("" when none is usable): the id of setup's own naming (radioIdsFor). The program re-selects it when setup ends early.
    std::string chosenRadioId() const;
    const CurrentSettings* current() const { return flow_.current(); }

private:
    void startCheck();
    void feedFlow();
    void syncStep();
    void startPluginInstall();
    bool tryWayOn(RadioWay way);
    ViewButton button(const std::string& id, const std::string& label, int kind, bool enabled = true) const;
    void buildRadio(SetupView& v);
    void buildRadios(SetupView& v);
    void buildPlugins(SetupView& v);
    bool radiosListed() const;
    std::vector<std::string> chosenPluginIds();

    HostPorts p_;
    Mode mode_;
    bool valid_ = false;
    SetupFlow flow_;
    // The check is replaced when the Radio step is entered again; the worker may be inside the old one, so it is held by a shared pointer under a lock and the worker keeps its own copy.
    std::shared_ptr<setupcheck::RadioCheck> cur() const;
    mutable std::mutex cm_;
    std::shared_ptr<setupcheck::RadioCheck> check_;
    std::atomic<int> catState_{0};        // 0 not asked, 1 asked (the worker will read it), 2 reading, 3 read
    std::vector<PluginCatalogEntry> loaded_;
    bool loadedOk_ = false;
    bool catalogueApplied_ = false;
    bool checkRan_ = false;               // the radio check was started in this run
    bool preselected_ = false;            // the saved radio's family was selected in the check's list
    bool soundTried_ = false;             // "Play a test sound" was pressed for the output in use
    SoundRows soundRows_;          // the rows the flow counts (setSoundOutputs got their titles)
    bool soundMoved_ = false;       // "No" moved the tune on: the page says where to
    void playRow(int row);
    std::atomic<int> notReady_{-1};       // an existing person's "radio not ready" flag, held until they finish (-1: none)
    std::function<void(bool)> persistNotReady_;
    void dropCheck();
    void buildWelcome(SetupView& v);
    void buildKeptRadio(SetupView& v);
    void addKeepChoice(std::vector<ViewButton>& bs, const setupcheck::Snapshot& s);
    bool offering() const { return flow_.current() != nullptr && flow_.origin() == Origin::Update; }
    RadioCheckAdapter adapter_;
    unsigned fedRuns_ = 0;
    bool installPending_ = false;
    bool welcome_ = false;
    bool lookPicked_ = false;                                  // the Look page was pressed in this run
    void keepLookOnClose();
    bool sheetAsk_ = false;
    bool sheetFix_ = false;
    bool closed_ = false;
    bool openFoxSdr_ = false;
    Step lastStep_ = Step::Radio;
    bool stepSeen_ = false;
    int windowsDefault_ = -1;
    FinishResult result_;
    unsigned gen_ = 0;
    std::string copyPending_;

    // plugin installs on a worker, replayed into the flow
    struct InstallProgress {
        std::string id, name;
        int state = 0;   // 0 waiting, 1 running, 2 installed, 3 failed
    };
    std::mutex im_;
    std::thread installThread_;
    std::vector<InstallProgress> progress_;
    std::map<std::string, InstallResult> results_;
    std::atomic<bool> installRunning_{false};
    std::atomic<bool> installFinished_{false};
    bool installStarted_ = false;
};

// ---- the existing-user sheet (A5) ----------------------------------------------------------------------------------------------------------------------------------------------
// What the program decides at every start of an EXISTING profile, from facts it read: whether to ask "Your radio is not working. Fix it now?" - by RK1's rules (shouldOfferFix: at
// most once a day, never while a radio works). A profile that still needs the whole setup (setupNeed) is not an existing profile and never gets the sheet.
bool fixSheetDue(const std::filesystem::path& settingsDir, const setupcheck::FixOfferInputs& in);

}  // namespace cascade::core::setup

#endif  // CASCADE_CORE_SETUP_HOST_HPP
