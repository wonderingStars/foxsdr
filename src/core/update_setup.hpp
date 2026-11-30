// update_setup.hpp - is FoxSDR's own update setup still running, and bringing its window to the front.
//
// WHY THIS EXISTS (the owner's own update, 2026-11-26, 0.99.115 to 0.99.116). "Install now and restart" started the setup, and the setup's window
// opened BEHIND FoxSDR. He started FoxSDR again; it offered the same update; pressing Download tried to write the installer over the .exe the
// running setup was using, and failed. Nothing ever said that the setup he was being offered was already open. Now both windows look for it, say so,
// and bring it forward instead of offering the download again.
//
// WHAT A RUNNING SETUP LOOKS LIKE. The installer is "foxsdr-setup-<version>.exe" (installer/cascade.iss OutputBaseFilename, and the name
// core::downloadUpdate gives it). Inno Setup runs it as TWO kinds of process, read from its source (github.com/jrsoftware/issrc, tag is-6_5_0,
// SetupLdr.dpr): the loader keeps the file's own name and waits, and the program that shows the wizard is a copy of it in a temporary folder with
// the extension changed to ".tmp". With PrivilegesRequired=admin there are two of each, the second pair elevated. So a process whose image is
// foxsdr-setup-<version>.exe or .tmp is a FoxSDR setup, whoever started it.
//
// WHAT IT DOES NOT DO. It opens nothing, ends nothing and asks for no rights: a process list (names and ids, this user's session only), a window
// list, and the ordinary "restore this window and put it in front" requests. It never raises a Windows prompt. Windows may refuse to bring another
// program's window forward, the more so one running as administrator; the caller is told, and says where to click instead.
//
// A TEST OR BOUNDED RUN DOES NOT LOOK (runningUpdateSetupsForWindow) unless FOXSDR_LOOK_FOR_UPDATE_SETUP is set: a test must not see, let alone
// move, a setup the person at the machine really has open. A product run always looks.
//
// Off Windows there is no installer, so every question here answers "none".
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_UPDATE_SETUP_HPP
#define CASCADE_CORE_UPDATE_SETUP_HPP

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace cascade::core {

// Is `imageName` (a file name, no folder) a FoxSDR setup: "foxsdr-setup-<version>.exe" or ".tmp", any case, <version> one wellFormedVersion
// accepts?
bool isUpdateSetupImageName(const std::string& imageName);

struct ProcessEntry {
    unsigned long pid = 0;
    std::string image;  // the file name only
};

// The ids among `processes` that are a FoxSDR setup, in the order given, never `selfPid`. Pure.
std::vector<unsigned long> updateSetupAmong(const std::vector<ProcessEntry>& processes, unsigned long selfPid);

// Asks Windows now: the setup processes of this user's session. Empty off Windows, and when the list cannot be had.
std::vector<unsigned long> runningUpdateSetups();

// What the two windows call: runningUpdateSetups(), except in a test or bounded run (core::fakePackageSeamsOpen()) that has not set
// FOXSDR_LOOK_FOR_UPDATE_SETUP, which gets "none".
std::vector<unsigned long> runningUpdateSetupsForWindow();

// The window of those processes a person would want in front: the largest visible top-level one, or a minimised one. An HWND, or null.
void* updateSetupWindow(const std::vector<unsigned long>& pids);

// Restores that window if it is minimised and asks Windows to put it in front. True only when there was a window and Windows agreed. It does not
// wait on the other program (a hung setup cannot hang FoxSDR).
bool bringUpdateSetupForward(const std::vector<unsigned long>& pids);

// How often a window that is saying "the setup is already running" looks again to see whether it has gone.
inline constexpr std::uint64_t kUpdateSetupLookAgainSeconds = 2;

// THE STATE BOTH WINDOWS KEEP (the Slint window's HostDuties and the classic AppWindow), here so there is one set of rules and one test of them.
// Times are whole seconds from any steady source the caller likes; the two lists are the caller's, so a test supplies its own.
class UpdateSetupWatch {
public:
    using List = std::function<std::vector<unsigned long>()>;
    using Show = std::function<bool(const std::vector<unsigned long>&)>;
    UpdateSetupWatch(List list, Show show) : list_(std::move(list)), show_(std::move(show)) {}

    // LOOKS NOW. If a setup is running, asks for its window to be brought forward, remembers both, and answers true: the caller offers no
    // download and starts no installer. False (and not active) when none is running.
    bool claim(std::uint64_t nowSeconds);

    // WHILE ACTIVE: looks again, at most once per kUpdateSetupLookAgainSeconds, and brings nothing forward (nobody asked). True on the one call
    // that finds the setup gone, after which the watch is not active.
    bool poll(std::uint64_t nowSeconds);

    bool active() const { return active_; }
    // The last claim() found a setup but could not bring a window of it to the front.
    bool showFailed() const { return showFailed_; }
    void clear() {
        active_ = false;
        showFailed_ = false;
    }

private:
    List list_;
    Show show_;
    bool active_ = false;
    bool showFailed_ = false;
    std::uint64_t lookedAt_ = 0;
};

}  // namespace cascade::core

#endif  // CASCADE_CORE_UPDATE_SETUP_HPP
