// setup_auto.hpp - WHEN RADIO SETUP OPENS BY ITSELF in the new window (sound report C, rank 1): on the first three launches only, when the check that runs at start found no radio the program
// can use, never over a first-run tour or any other sheet, never twice in one launch, never once "Don't show this again" is ticked. The classic window opened its page for the same person.
//
// What is remembered is a two-line file beside the settings, `radiosetup.txt` ("launches N", "dontShow 0|1"): kept on this PC, never sent. (Its own file, as the tour's is: no AppConfig member
// and nothing the other window reads.)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FOXSDR_SLINT_SETUP_AUTO_HPP
#define FOXSDR_SLINT_SETUP_AUTO_HPP

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>

namespace foxsdr::slintsetup {

inline constexpr unsigned kAutoLaunches = 3;

struct Memory {
    unsigned launches = 0;     // how many times the new window has started with this settings folder (stops counting past kAutoLaunches)
    bool dontShow = false;     // the page's own tick
};

inline std::string toText(const Memory& m) { return "launches " + std::to_string(m.launches) + "\ndontShow " + (m.dontShow ? "1" : "0") + "\n"; }

// Anything unreadable counts as not there: the count then simply starts again, and still stops at three.
inline Memory fromText(const std::string& text) {
    Memory m;
    std::istringstream in(text);
    std::string key, value;
    while (in >> key >> value) {
        if (key == "dontShow") {
            m.dontShow = value == "1";
        } else if (key == "launches" && value.find_first_not_of("0123456789") == std::string::npos) {
            unsigned n = 0;
            for (const char c : value) {
                n = n * 10u + static_cast<unsigned>(c - '0');
                if (n > kAutoLaunches) { n = kAutoLaunches + 1; break; }
            }
            m.launches = n;
        }
    }
    return m;
}

// The memory with this launch counted.
inline Memory countLaunch(Memory m) {
    if (m.launches <= kAutoLaunches) { ++m.launches; }
    return m;
}

inline Memory read(const std::string& settingsDir) {
    if (settingsDir.empty()) { return Memory{}; }
    std::ifstream f(std::filesystem::path(settingsDir) / "radiosetup.txt", std::ios::binary);
    if (!f) { return Memory{}; }
    char buf[256] = {};
    f.read(buf, sizeof(buf) - 1);
    return fromText(std::string(buf, static_cast<std::size_t>(f.gcount())));
}

inline bool write(const std::string& settingsDir, const Memory& m) {
    if (settingsDir.empty()) { return false; }
    std::error_code ec;
    std::filesystem::create_directories(settingsDir, ec);
    std::ofstream out(std::filesystem::path(settingsDir) / "radiosetup.txt", std::ios::binary | std::ios::trunc);
    if (!out) { return false; }
    out << toText(m);
    return out.good();
}

struct Moment {
    Memory memory;                 // after countLaunch
    unsigned long long programLaunches = 0;   // the engine's own count (0 when it keeps none: Usage reporting off)
    bool foundNoRadio = false;     // the start-up check's answer, with the device scan landed and no radio listed or open
    bool otherSheetUp = false;     // the window's modal-busy: a question, a dialog, the first-run wizard, the tour
    bool tourMayStillCome = false; // this profile's tour card is still waiting for its moment
    bool tourSeen = false;         // a tour was on the screen in this launch: it has its own radio check
    bool done = false;             // already opened (by the person or by itself) in this launch
    bool noRadioOnUsb = false;     // the check found not one radio on the USB ports (core/radio_setup.hpp noRadioOnUsb)
    bool setupShown = false;       // the first-time setup has been finished or closed on this profile (core/setup_flow.hpp setupWasShown)
};

inline bool openByItself(const Moment& m) {
    return m.foundNoRadio && !(m.noRadioOnUsb && m.setupShown) && !m.done && !m.otherSheetUp && !m.tourMayStillCome && !m.tourSeen && !m.memory.dontShow &&
           m.memory.launches >= 1 && m.memory.launches <= kAutoLaunches && m.programLaunches <= kAutoLaunches;
}

}  // namespace foxsdr::slintsetup

#endif
