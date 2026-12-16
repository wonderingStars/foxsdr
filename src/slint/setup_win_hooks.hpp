// setup_win_hooks.hpp - the REAL hooks of the first-run setup's radio check (0.99.121, lane SW1): the inventory, the open, the listen, the release and the driver install, over the engine's
// own C API. No Slint and no engine headers beyond the API struct header: a window hands it the engine's functions (EngineIo), a test hands it a stand-in.
//
// WHAT THEY DO.
//   inventory      radiosetup::collectInventory() (the USB bus, what is installed) with the program's own lists folded in (gui/radio_setup_inventory.hpp), exactly as the Radio Setup page does.
//   open           SCAN_NATIVE_ONLY, then SELECT_SOURCE with the row of THAT radio, then waits (bounded) for the device to be open. RECEIVE ONLY: nothing is ever transmitted.
//   listen         the any-signal judge (lane NS1's SignalLook, behind ONE function: listenWith): heard / not heard / UNDECIDED (too little of the band looked at in time).
//   release        SELECT_SOURCE of the generator (the engine's own way to let go of a device), so the radio is free for the player.
//   installDriver  winusb::installWithPrompt (the one Windows prompt, the person's click).
//   canInstallDriver  false in a Store (MSIX) package.
//
// THREADS. Every function is the radio check's WORKER's: they block (an open takes seconds, a driver install waits for a person). A FoxSession may not be used from two threads at once, so
// the window hands EngineIo functions over a session of the worker's own.
//
// NOTHING IS SENT. winusb::noteInstallOutcome (the install's usage count) is NOT called here; it would go in `installDriver` below, beside installWithPrompt, once the owner has read what it sends.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FOXSDR_SLINT_SETUP_WIN_HOOKS_HPP
#define FOXSDR_SLINT_SETUP_WIN_HOOKS_HPP

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/config.hpp"
#include "core/setup_host.hpp"
#include "core/setup_radio_check.hpp"
#include <optional>
#include <string>
#include <vector>

#include "core/winusb_install.hpp"
#include "foxsdr_api.h"

namespace foxsdr::setupwin {

struct EngineIo {
    std::function<std::int32_t(std::uint32_t list, std::uint32_t index, FoxListItem* out)> readList;
    std::function<bool(const std::string& key, std::string& out)> fact;
    std::function<void(const FoxCommand&)> submit;
    std::function<bool(FoxReceiverState& out)> state;
    std::function<std::int32_t(std::uint64_t sinceSeq, FoxSpectrumInfo& info, float* bins, std::uint32_t cap)> spectrum;
    std::function<void(int ms)> sleepMs;          // a test's stand-in moves its own clock
    std::function<std::int64_t()> nowMs;
};

// One stick as the bus lists it beside the program's row for it: the device node's instance id and the row's SELECT_SOURCE text. Both in memory only.
struct StickRow {
    std::string unit;
    std::string rowId;
};
// The sticks of a family, from the same walk the program's list is built from. nullopt: this family or system cannot say which device a row is.
std::optional<std::vector<StickRow>> stickRowsFromBus(const std::string& family);

struct EngineHookOptions {
    bool packaged = false;                        // a Microsoft Store copy: the driver install is a page and steps, never a button
    std::function<std::int64_t()> nowMs;          // the check's clock
    std::function<void(bool notReady)> persistNotReady;
    int openWaitMs = 9000;                        // how long an open may take before it is called failed
    // the install: winusb::installWithPrompt in the product; a test's stand-in
    std::function<cascade::core::winusb::Result(const std::string& instanceId)> installDriver;
    // the sticks: stickRowsFromBus in the product; a test's stand-in
    std::function<std::optional<std::vector<StickRow>>(const std::string& family)> stickRows;
};

// The listen, joined to lane NS1's judge. `look` is 0 for the first look and 1 for the second (the second starts half a step along so a signal between two centres of the first is seen).
cascade::core::setupcheck::ListenResult listenWith(EngineIo& io, int look);

// The row of the n-th radio of `family` in the DEVICES list ("" when none): its SELECT_SOURCE text (the row's fact fact.source.id.<id>).
std::string rowFor(EngineIo& io, const std::string& family, int nth);

// The row of the radio this run's setup calls `radioId` ("rtlsdr:0bda:2838:1"), in the program's list now ("" = none): the stick that was tested, never another. An id
// nothing was opened for goes by its place in its family.
std::string rowForRadioId(EngineIo& io, const std::string& radioId);

// THE CHOSEN SOUND OUTPUT, applied through the engine's own AUDIO_DEVICE command (0.99.121 join, from lane SW1's gap): the engine's list of sound outputs (FOXAPI_LIST_AUDIO_DEVICES) is read, the
// device with exactly this name is found, and the number the engine gave it (value[0], what AUDIO_DEVICE takes) is sent. False, and nothing sent, for an empty name (the Windows default stands),
// a name the engine does not list, or an engine with no list.
bool selectOutputByName(EngineIo& io, const std::string& name);

// THE SOURCE AN EXISTING PERSON HAD when setup opened (0.99.122). The radio check ends on the signal generator, so when they did not take another radio the one their
// settings name is put back: the same radio, rate, frequency and running state. A radio that does not open is still remembered by the engine (KEEP_SAVED_RADIO).
struct SavedSource {
    std::string id;                  // "<kind>:<arguments>"; empty: the signal generator
    double sampleRateHz = 0.0;
    double centreHz = 0.0;           // 0: not known
    bool running = false;
};
SavedSource savedSourceFrom(const cascade::core::AppConfig& cfg, EngineIo& io);
void restoreSavedSource(EngineIo& io, const SavedSource& saved, int openWaitMs);
// A setup was finished: tell the running engine, which reads the note the setup wrote and fetches the street maps (core/street_maps.hpp). A later start reads it too.
// Waits, bounded, until a radio that is being opened is open (nothing opening after 600 ms: there is none to wait for).
void waitForTheRadio(EngineIo& io, int limitMs);
void askForStreetMaps(EngineIo& io);

cascade::core::setupcheck::Hooks makeEngineHooks(std::shared_ptr<EngineIo> io, EngineHookOptions opt);

// The real sound port: the setup's test tune on a named output (PortAudio; FOXSDR_CI_NULL_AUDIO=1 makes it silent). setup_win_sound.cpp.
std::unique_ptr<cascade::core::setup::SoundPort> makeDeviceSoundPort();

}  // namespace foxsdr::setupwin

#endif  // FOXSDR_SLINT_SETUP_WIN_HOOKS_HPP
