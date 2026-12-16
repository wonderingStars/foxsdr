// setup_radio_check.hpp - THE FIRST-RUN SETUP'S RADIO CHECK, as a model the setup window draws (0.99.121, lane RK1; the window is lane SW1's).
//
// WHY. Usage counts: of 1,009 new installs in 25 days, 388 never had a working radio on day one; 72 met "RTL-SDR wrong driver" (41 got past it) and 32 "SDRplay software
// missing" (23 got past it); 86 had no radio seen at all. The owner's design of 11 Dec 2026 (Testing/first-run-2026-12-11/FOXSDR-SETUP-MOCKUP.html, screens 2 to 8b): the first
// step checks the radio, installs the driver by itself where FoxSDR can, and tests again by itself. There is NO "Skip setup": the way on appears only after the step was really
// tried and failed.
//
// WHAT THIS IS. Four ROWS (Radio on USB, Driver, Radio opens, Receiving a signal), each waiting / testing / good / needs action / failed with one short text; a VERDICT (what the
// whole check says); and the BUTTONS offered for it. Everything it needs from the world is INJECTED (Hooks): the inventory (core/radio_setup.hpp), opening a radio, listening for any
// signal, the driver install, the clock, the flag. So every path runs in tests with no radio, no Windows prompt and no clock.
//
// HOW IT RUNS. step() does the work and may block (a driver install waits for a person's Windows prompt; an open takes seconds): call it from a worker thread, about every 100 ms.
// snapshot() and press() are the window's side and never wait for a hook. Nothing here opens a window, a radio, a network connection or a file by itself; the two file helpers at the
// foot (the "radio not ready" flag and the once-a-day mark) are plain functions the host calls.
//
// WHAT THE ELEVATION IS (design decision A6 of 11 Dec, replacing the brief's two-path point): setup ALWAYS runs as the ordinary user who will use FoxSDR; only the driver helper
// (`--install-winusb`, core/winusb_install.hpp) is elevated, through one Windows permission prompt (winusb::installWithPrompt). This model never asks who it runs as; lane SM1's
// identity check does that before any step.
//
// NOTHING IS SENT. No row, verdict, button, family or choice here goes into usage reports, fault reports or any request. (Where counting "who reaches the radio step" would
// hook in: the host's call into start() and the snapshot's verdict on leaving; it is not built.)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_SETUP_RADIO_CHECK_HPP
#define CASCADE_CORE_SETUP_RADIO_CHECK_HPP

#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "core/radio_setup.hpp"
#include "core/sys_first_run.hpp"
#include "core/winusb_install.hpp"

namespace cascade::core::setupcheck {

enum class Platform { Windows, Linux };

// --- the rows -----------------------------------------------------------------------
enum class RowId { OnUsb, Driver, Opens, Receives };
enum class RowState { Waiting, Testing, Good, NeedsAction, Failed };
struct Row {
    RowId id = RowId::OnUsb;
    RowState state = RowState::Waiting;
    std::string label;   // translated: "Radio on USB", "Driver", "Radio opens", "Receiving a signal"
    std::string text;    // translated, short; "" for a row with nothing to say yet
};

// --- what the check says -----------------------------------------------------------------
enum class Verdict {
    Checking,        // screen 2: runs by itself, nothing to press
    Ready,           // screen 5
    NoRadio,         // screen 8
    DriverNeeded,    // screen 3: FoxSDR installs it (RTL-SDR)
    Installing,      // the Windows prompt is up / the helper runs
    Retesting,       // screen 4: installed, testing again by itself
    InstallFailed,   // screen 6: shown only after a real attempt
    MakerSoftware,   // screen 7: the maker's software (or a driver FoxSDR may not install) is needed
    Busy,            // screen 8b: another program holds the radio; NEVER a driver install
    OpenFailed,      // found, driver good, the open said no: plain words
    NoSignal,        // screen 8a: works, hears nothing; the way on is shown at once
    CannotCheck,     // the bus could not be read
    LinuxStep        // Linux: a file or line to copy (FoxSDR installs nothing there by itself)
};
const char* verdictName(Verdict v);   // "ready", "no-radio", ... for tests and the log

enum class Button {
    None,
    Next,               // Ready
    InstallDriver,      // DriverNeeded
    TryAgain,           // InstallFailed: runs the install again
    OpenDownloadPage,   // MakerSoftware: the window opens Snapshot::url in the user's browser, then calls press()
    Copy,               // LinuxStep: the window copies Snapshot::copyText, then calls press()
    CheckAgain,
    DontHaveRadio,      // NoRadio: the way on, shown at once (nothing was plugged in, which is a fact and not a fault)
    OpenWithoutRadio,   // after a step really failed
    CarryOn,            // NoSignal: shown at once
    NotNow,             // the sheet's own (existing users are never forced)
    FixIt               // the sheet's question, before it starts
};
struct Offer {
    Button button = Button::None;
    std::string label;   // translated
};

enum class Exit {
    None,
    Done,             // Next, with a radio that is ready
    CarryOn,          // a radio that works and hears nothing: the way on
    NoRadioYet,       // "I don't have a radio yet"
    WithoutRadio,     // "Open FoxSDR without a radio" after a failed step: the "radio not ready" flag was set
    NotNow            // the sheet was closed
};

// --- radios --------------------------------------------------------------------------
// One radio the check found (USB, or listed by the program's own enumeration).
struct Candidate {
    int index = 0;                 // the position in Snapshot::radios
    std::string family;            // a radiosetup family word, "" for a radio the program lists that this table does not know
    std::string name;              // "RTL-SDR (RTL2832U)" or a known stick's own ("RTL-SDR Blog V4L (RTL2832U)"), never translated
    std::string model;             // the model's name where `name` may differ from it: what the chosen row is remembered by ("" = `name`)
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    std::string installTarget;     // the instance id the one-click driver install is aimed at ("" = none); never shown, never logged
    bool onUsb = true;             // false: only the program's own lists hold it (a network radio; an RX888, whose id is Cypress FX3's own)
    std::string unit;              // WHICH device this is: its instance id ("" = not known). It can hold a serial number: in memory only, never shown, logged or sent
    int place = 0;                 // how many radios of this family that can be opened come before it: used only where `unit` cannot name a row
    int twin = 0;                  // how many of this family and ids come before it: the last number of its radio id ("rtlsdr:0bda:2838:1")
};

enum class EntryStatus { Ready, NoSignal, NeedsFoxSdrDriver, NeedsMakerSoftware, NeedsStep, Busy, OpenFailed, NotListed };
struct RadioEntry {
    Candidate radio;
    EntryStatus status = EntryStatus::OpenFailed;
    std::string text;              // translated, one short line
    bool usable() const { return status == EntryStatus::Ready; }
};

// --- what the world answers (injected) -----------------------------------------------------
enum class OpenStatus { Opened, Busy, PermissionDenied, Failed };
struct OpenResult {
    OpenStatus status = OpenStatus::Failed;
    std::string holder;            // who holds it when the tree can tell ("VMware"), else ""
    std::string detail;            // what the open returned, in plain words, translated by the host; shown as it is
    double sampleRateHz = 0.0;     // the rate it opened at (for "2.4 million samples a second")
};
enum class Level { None, Weak, Strong };
struct ListenResult {
    bool gotSamples = false;       // samples arrived at all
    Level level = Level::None;     // the any-signal judge's answer (lane NS1's judge: ANY real signal above the floor, anywhere in the look)
    std::string detail;
    // NS1's third answer (0.99.121): the look could not be finished in time (the band was not fully looked at), so it is NEITHER "a signal" NOR "no signal". The check does not call it
    // "no signal": it says it could not tell and offers Check again (and the way on at once, as for a radio that hears nothing).
    bool undecided = false;
};

// What Linux reads (the host fills it; this model never touches /etc or /dev).
struct LinuxRadio {
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    std::string family;
    std::string name;
};
struct LinuxInventory {
    bool probed = false;
    std::vector<LinuxRadio> radios;
    bool rulesInstalled = false;   // /etc/udev/rules.d/99-foxsdr-sdr.rules exists and is this version's
    bool sdrplayApi = false;       // libsdrplay_api.so.3 found
    bool uhd = false;              // UHD's library found
};

struct Hooks {
    Platform platform = Platform::Windows;
    // Windows: what is plugged in and installed (radiosetup::collectInventory(), with the program's own lists folded in by gui/radio_setup_inventory.hpp). Required on Windows.
    std::function<radiosetup::Inventory()> inventory;
    // Linux. Required on Linux.
    std::function<LinuxInventory()> linuxInventory;
    // Open the radio at a safe rate and keep it open until release(). Required to get past "Radio opens".
    std::function<OpenResult(const Candidate&)> open;
    // Listen once: `look` is 0 for the first look and 1 for the second. EXPECTED SIGNATURE of lane NS1's judge once it lands (the merge joins them): the host wraps the judge as
    // ListenResult(const Candidate&, int look). Required to get past "Receiving a signal".
    std::function<ListenResult(const Candidate&, int look)> listen;
    std::function<void(const Candidate&)> release;   // optional: close what open() opened
    // The driver install for the instance id, WITH its one Windows prompt (winusb::installWithPrompt in the product; a stand-in in tests). May block for a person.
    std::function<winusb::Result(const std::string& instanceId)> installDriver;
    std::function<std::int64_t()> nowMs;             // a steady clock, milliseconds; required
    std::function<void(bool notReady)> persistNotReady;   // optional: sets or clears the "radio not ready" flag
    // False in a Microsoft Store (MSIX) copy: Microsoft documents that MSIX does not support drivers and that an app needing elevation is not accepted into the Store (REPORT-RK1.md, section 6), so
    // the driver step is then shown as a page and steps (the Zadig route), never as a button FoxSDR cannot honour. The host sets it from core/package_identity.hpp (packaged -> false).
    bool canInstallDriver = true;
};

// --- the snapshot the window draws --------------------------------------------------------------
struct Snapshot {
    Verdict verdict = Verdict::Checking;
    std::string title;             // the head: "Your radio needs a driver"
    std::string subtitle;
    std::vector<Row> rows;         // always four
    std::string panelTitle;        // the panel under the rows: "FoxSDR will install the driver for you"
    std::string panelText;
    std::string detail;            // one more small line when there is one (the maker's own steps; what the open returned)
    std::string undoLine;          // DriverNeeded only: what the install changes and how it is undone (A8), said BEFORE the install
    std::string waitingLine;       // "Waiting for the software to appear…" while it watches
    std::vector<Offer> offers;     // the primary first; at most three
    std::string url;               // OpenDownloadPage: https only
    std::string copyText;          // Copy
    std::vector<RadioEntry> radios;   // every radio found (A3), in the order found
    int selected = -1;             // the radio FoxSDR will use first: the first usable one unless the person chose another
    Exit exit = Exit::None;
    bool radioNotReady = false;    // the flag as this check last set it
    bool watching = false;         // it will recheck by itself
    unsigned generation = 0;       // bumps whenever anything above changed
    // SW1 (0.99.121): the window's two needs from the check. `settledRuns` counts the runs that ENDED in a verdict (a check, a failed install, a retest that gave up): the setup flow is told
    // once per count, never by guessing from `generation`. `installNote` is the one line about the last driver install aimed at a radio that is NOT the one the screen is about (the
    // several-radios list), "" when there is none; it is cleared when the next run starts.
    unsigned settledRuns = 0;
    std::string installNote;
    bool undecided = false;        // the radio works but the look could not be finished: the screen says "could not tell yet", never "nothing heard"
};

struct Evaluated;   // one radio as the check judged it (setup_radio_check.cpp)

class RadioCheck {
public:
    enum class Mode { Setup, Sheet };
    explicit RadioCheck(Hooks hooks, Mode mode = Mode::Setup);

    // Window side (any thread):
    void start();                      // begin: the verdict is Checking until step() has run
    void press(Button b);              // a button the snapshot offered; anything else is ignored
    void deviceChanged();              // a radio was plugged in or pulled out (sys::DeviceArrivalWatcher's onSettled calls this)
    bool selectRadio(int index);       // A3: choose another USABLE radio; false when it is not one
    // SW1: the several-radios list gives a radio that needs FoxSDR's driver its own button. Queues the install for Snapshot::radios[index] (only one whose status is NeedsFoxSdrDriver, with
    // an install target, in a copy that may install); false when it is not such a radio. A failure leaves the list as it was with `installNote` set: a broken second radio never turns a
    // good first one into "The driver could not be installed".
    bool installFor(int index);
    Snapshot snapshot() const;

    // Worker side:
    void step();                       // does what is due; may block in a hook

    // Timings (ms). Public so tests can say them.
    static constexpr std::int64_t kWatchIntervalMs = 2000;    // how often a waiting check reads the inventory again
    static constexpr std::int64_t kRetestPollMs = 500;        // after an install
    static constexpr std::int64_t kRetestWaitMs = 10000;      // how long Windows may take to show the new driver
    static constexpr int kLooks = 2;                          // "after the second look": nothing above the floor twice

private:
    enum class Phase { Idle, Run, Install, Retest, Watch, Finished };
    void runCheck();
    void runLinuxCheck();
    void finishRun(std::vector<Evaluated>& all, bool cannotCheck, bool vmwareHeld, const std::string& signature);
    void doInstall();
    void doRetest();
    void applyPress(Button b);
    void rebuildOffers();
    void setPhaseSnapshot(Verdict v);
    std::string signatureOf(const radiosetup::Inventory& inv) const;
    std::string signatureOf(const LinuxInventory& inv) const;


    mutable std::mutex m_;
    Hooks h_;
    Mode mode_;
    Phase phase_ = Phase::Idle;
    Snapshot snap_;
    std::vector<Button> pending_;
    bool changed_ = false;
    bool pageOpened_ = false;
    bool copied_ = false;
    int failedRechecks_ = 0;           // CheckAgain presses that did not get the check anywhere
    bool manualRecheck_ = false;
    std::string installTarget_;
    winusb::Result lastInstall_;
    bool installTried_ = false;
    std::int64_t retestUntil_ = 0;
    std::int64_t lastPoll_ = 0;
    std::string lastSignature_;
    int installForIndex_ = -1;         // installFor(): the radio asked for, taken by step()
    bool installForOther_ = false;     // the install running is for a radio the screen is not about
    int flagToSet_ = -1;             // 1: set the "radio not ready" flag, 0: clear it, -1: nothing; carried out by step() outside the lock
    std::string chosenKey_;            // the radio the person picked (A3), kept across rechecks
    std::string lastFocusKey_;
};

// --- the answer for every family (written down from the code and each maker's own page; see REPORT-RK1.md) ----------------------------
//
// ONE ROW PER VALUE of sys::RadioFamily and one per radiosetup family. A test walks both lists, so a family added to either without a row here fails.
enum class Fix {
    FoxSdrInstalls,     // FoxSDR installs the driver itself (today: the RTL-SDR's WinUSB, one prompt)
    MakerSoftware,      // the maker's installer: its software and service (SDRplay API, UHD)
    MakerOrZadig,       // a WinUSB driver the maker (or Zadig) supplies; FoxSDR installs nothing for it
    UdevRule,           // Linux: a udev rule, shown as a file and lines to copy
    NothingToInstall,   // no driver step FoxSDR can do: the test is "opens and gives samples"
    NotARadioCheck      // no radio on USB (no radio yet, an I/Q file, a sound card)
};
struct FamilyPlan {
    const char* family;        // a radiosetup family word; "" for a wizard family with no USB id
    const char* wizardName;    // sys::RadioFamily's name, or "" for a family the wizard does not list
    Fix windows;
    Fix linuxFix;
    bool verified;             // the page or file named in `source` was opened and says it
    const char* source;
    const char* needs;         // English, for the report: what it needs on Windows
};
const std::vector<FamilyPlan>& familyPlans();
const FamilyPlan* planForFamily(const std::string& family);
const FamilyPlan& planForWizardFamily(sys::RadioFamily f);

// --- Linux (A7): FoxSDR installs nothing by itself; it shows the exact file or line and a Copy button ---------------------------------------
struct LinuxStep {
    std::string what;       // translated, one sentence
    std::string copyText;   // exactly what to run, ready to paste
    std::string url;        // "" or an https page
};
// The step a radio needs on Linux, or an empty `what` when it needs none (an RTL-SDR's DVB-T kernel driver is detached by FoxSDR itself: installer/linux/README.md).
LinuxStep linuxStepFor(const LinuxRadio& r, const LinuxInventory& inv);
// The udev rule install, exactly as installer/linux/README.md gives it (the file content comes from udev::generateRulesText()).
std::string linuxUdevInstallText();

// --- undoing the driver (A8) ------------------------------------------------------------------------------------------------------------------------
// One plain line shown BEFORE the install, and the steps in Windows' own words for putting the old driver back. FoxSDR itself has no safe one-click undo (see the report).
std::string driverUndoLine();
std::string driverUndoSteps();

// --- the persisted flag and the sheet for existing users (A5) -----------------------------------------------------------------------------------------
inline constexpr const char* kNotReadyMarker = "radio-not-ready";   // in the settings folder, like sys::kFirstRunMarker
inline constexpr const char* kFixAskedFile = "radio-fix-asked";     // the day the sheet was last shown
bool radioNotReady(const std::filesystem::path& settingsDir);       // the function that reads it: true at every start until the radio works
bool setRadioNotReady(const std::filesystem::path& settingsDir, bool notReady);
std::int64_t lastFixAskedDay(const std::filesystem::path& settingsDir);   // -1 = never
bool markFixAsked(const std::filesystem::path& settingsDir, std::int64_t day);
inline std::int64_t dayNumber(std::int64_t unixSeconds) { return unixSeconds >= 0 ? unixSeconds / 86400 : -((-unixSeconds + 86399) / 86400); }   // UTC days since 1970-01-01

struct FixOfferInputs {
    std::string savedFamily;       // the family of the saved radio ("" = no saved radio; radiosetup::familyForDriver of its source kind)
    bool savedOnUsb = false;       // a finding of that family is on the bus
    bool savedUsable = false;      // ...and one of them is usable
    bool notReadyFlag = false;     // the last session ended with the flag set
    bool anyUsable = false;        // some radio on the bus is usable now
    bool setupRunning = false;     // the whole setup is running: the sheet is not its business
    std::int64_t lastAskedDay = -1;
    std::int64_t today = 0;
};
FixOfferInputs fixOfferInputsFrom(const radiosetup::Findings& f, const std::string& savedFamily, bool notReadyFlag, std::int64_t lastAskedDay, std::int64_t today);
// "Your radio is not working. Fix it now?": any profile, old or new, whose saved radio is on USB but not usable, or whose flag is set; at most once a day; never while a radio works.
bool shouldOfferFix(const FixOfferInputs& in);
std::string fixOfferQuestion();      // translated
std::string fixOfferYes();
std::string fixOfferNo();

}  // namespace cascade::core::setupcheck

#endif  // CASCADE_CORE_SETUP_RADIO_CHECK_HPP
