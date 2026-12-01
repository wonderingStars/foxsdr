// vehicle_logic.hpp - VEHICLE MODE, the rules (CV1c). No Slint, no engine: the notice and its tick, what is kept on this computer, the receive watchdog, the night
// tint of the map picture and the "start with Windows" command. The view is ui/vehicle.slint, the wiring vehicle_publish.cpp, the registry vehicle_win.cpp.
//
// THE NOTICE (owner's fixed wording, 2026-11-27; used exactly). Vehicle mode cannot be entered until it has been ticked. The acceptance is kept in ONE file of
// its own, vehicle.json beside the settings file: the two English texts that were accepted, the date and the FoxSDR version. Nothing reads that file but this
// unit: it is in no report, no usage record and no log line (tests/test_slint_host_vehicle.cpp and tests/test_vehicle_private.cpp hold both). It is asked again
// when either text changes. The ENGLISH text is what is compared, so changing the interface language does not ask again.
//
// THE WATCHDOG restarts receive after a FAULT, with no question and no limit on tries (a vehicle is unattended). A receiver that was stopped without a fault
// while its radio is still there was stopped by somebody, and is left stopped.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "core/i18n.hpp"   // FOX_TR_NOOP: the owner's words are keys of the language catalogues (they are lettered through tr())

namespace foxsdr::slintvehicle {

// ---- the notice ---------------------------------------------------------------------------------------------------------------------
inline constexpr const char* kNotice =
    FOX_TR_NOOP("FoxSDR is not a certified navigation, collision-avoidance or distress-alerting system. Use it only beside the vessel's or aircraft's approved equipment, never instead of it.");
inline constexpr const char* kNoticeLine = FOX_TR_NOOP("Not a certified system: use beside approved equipment.");
inline constexpr const char* kNoticeTick = FOX_TR_NOOP("I understand.");

struct Acceptance {
    std::string notice;    // the English notice as it read when it was ticked
    std::string line;      // ...and the English one-line form
    std::string date;      // YYYY-MM-DD, this computer's date
    std::string version;   // the FoxSDR version that showed it
};

struct Settings {
    std::optional<Acceptance> accepted;
    bool night = true;
    // The radio vehicle mode last received on ("<kind>:<args>", as the source list names it): what a start with Windows opens again when the radio was not
    // ready yet at the program's own start. It stays on this computer, as the settings file's own saved radio does.
    std::string radioId;
};

// True only when `s` holds an acceptance of exactly these two texts with a date and a version. The defaults are today's texts; the parameters are for the test of a change.
bool noticeAccepted(const Settings& s, const char* notice = kNotice, const char* line = kNoticeLine);

std::string serialiseSettings(const Settings& s);
// Anything that is not this unit's own document gives the defaults (not accepted).
Settings parseSettings(const std::string& text);

// The file vehicle.json in the folder of `configPath`; "" when there is no settings file (a hermetic run keeps everything in memory).
std::string settingsPathFor(const std::string& configPath);

class SettingsStore {
public:
    explicit SettingsStore(std::string path);   // loads at once; a missing or damaged file is the defaults
    const Settings& get() const { return s_; }
    // Keeps `s` and writes it (a temporary file, then a rename over the old one). False when the file could not be written: the value is still held for this run.
    bool set(const Settings& s);
    const std::string& path() const { return path_; }

private:
    std::string path_;
    Settings s_;
};

// ---- the gate -----------------------------------------------------------------------------------------------------------------------
enum class GateState { Off, AskingNotice, On };

class Gate {
public:
    explicit Gate(SettingsStore& store) : store_(store) {}
    GateState state() const { return state_; }
    bool ticked() const { return ticked_; }
    // The person (or a start with Windows) asks for vehicle mode: On when today's notice has been accepted, else the notice is shown with its tick cleared.
    GateState requestEnter(const char* notice = kNotice, const char* line = kNoticeLine);
    void setTick(bool on);
    // The notice's own START key. Does nothing unless the notice is up AND ticked. Records the acceptance, then On.
    GateState confirm(const std::string& date, const std::string& version, const char* notice = kNotice, const char* line = kNoticeLine);
    void cancel();   // the notice is closed without entering
    void leave();    // vehicle mode is left

private:
    SettingsStore& store_;
    GateState state_ = GateState::Off;
    bool ticked_ = false;
};

// ---- the receive watchdog (one per radio) -----------------------------------------------------------------------------------------
struct RadioLook {
    bool running = false;      // FOXAPI_RX_RUNNING
    bool faulted = false;      // FOXAPI_RX_FAULTED
    bool deviceOpen = false;   // FOXAPI_RX_DEVICE_OPEN: a radio, not the built-in generator
    bool opening = false;      // FOXAPI_RX_DEVICE_OPENING
    std::string sourceId;      // the id of the source in force ("<kind>:<args>"), "" when it is not known or is not a device
};

enum class Step { None, Start, Reopen, Rescan };
struct Order {
    Step step = Step::None;
    std::string sourceId;   // Reopen: the radio to open
    int attempt = 0;        // 1 for the first try after a fault
};

enum class WatchState { Idle, Starting, Receiving, Fault, Stopped };

class ReceiveWatchdog {
public:
    static constexpr double kDelaysS[] = {2.0, 5.0, 10.0, 30.0, 60.0};   // before try 1, 2, ...; the last one repeats
    static constexpr double kHealthyResetS = 60.0;                        // this long without trouble and the next fault is a first one again

    // Receive is wanted from now: vehicle mode was entered, or its START was pressed. `wantedRadioId` is the radio to hold to when none is open yet ("" = whatever
    // is open now, or none). The next look() starts a stopped receiver at once.
    void want(const std::string& wantedRadioId = std::string());
    void userStop();   // vehicle mode's own STOP: nothing is restarted until want() is called again
    void disarm();     // vehicle mode was left

    Order look(const RadioLook& r, double nowS);

    WatchState state() const { return state_; }
    int attempts() const { return attempts_; }
    const std::string& radioId() const { return radioId_; }
    bool wanted() const { return wanted_; }

private:
    Order orderFor(bool radioLost, const RadioLook& r);

    bool wanted_ = false;
    bool startNow_ = false;      // want() has not been acted on yet
    bool wasHealthy_ = false;    // receive has been healthy since want()
    bool trouble_ = false;       // a fault (or a lost radio) has been seen and receive has not been healthy since
    bool wantRadio_ = false;     // a radio (not the generator) is what is wanted
    std::string radioId_;
    int attempts_ = 0;
    double dueS_ = -1.0;         // when the next try is due; < 0: no trouble being timed
    double healthySinceS_ = -1.0;
    WatchState state_ = WatchState::Idle;
};

// ---- night ----------------------------------------------------------------------------------------------------------------------------
// The composed map picture (RGBA, 4 bytes a pixel) in red alone, for a night-adapted eye. A light picture (most basemaps) is turned dark first, so the land is not a red lamp.
void nightTint(std::uint8_t* rgba, std::size_t pixels);

// ---- start with Windows -------------------------------------------------------------------------------------------------------------
// HKCU\Software\Microsoft\Windows\CurrentVersion\Run: "The Run key makes the program run every time the user logs on", and its data "is a command line no longer than
// 260 characters" (learn.microsoft.com/en-us/windows/win32/setupapi/run-and-runonce-registry-keys, read 2026-11-30). So: when the user signs in, not before.
inline constexpr const char* kRunValueName = "FoxSDR vehicle mode";
inline constexpr std::size_t kRunCommandMax = 260;
inline constexpr const char* kVehicleArgument = "--vehicle";

// "<exe>" --vehicle, or nothing when the path is empty, holds a quote, or the command would be longer than the Run key allows.
std::optional<std::string> autostartCommand(const std::string& exePath);

class Autostart {
public:
    virtual ~Autostart() = default;
    virtual bool supported() const = 0;
    virtual std::optional<std::string> read() = 0;
    virtual bool write(const std::string& command) = 0;
    virtual bool remove() = 0;
};

// Keeps the entry in memory: bounded runs and tests, which never touch the real registry.
class MemoryAutostart : public Autostart {
public:
    bool supported() const override { return true; }
    std::optional<std::string> read() override { return value; }
    bool write(const std::string& c) override { value = c; return true; }
    bool remove() override { value.reset(); return true; }
    std::optional<std::string> value;
};

// True when the entry is there AND names this program with the vehicle argument (an entry left by another copy reads as off).
bool autostartOn(Autostart& a, const std::string& exePath);
// Writes or removes the entry. False when it could not be done.
bool setAutostart(Autostart& a, const std::string& exePath, bool on);

}  // namespace foxsdr::slintvehicle
