// radio_holder.hpp - WHICH PROGRAM HOLDS THE RADIO, as far as an ordinary user's program can tell (lane KM1, 0.99.121; the fault ledger's row 12, "radio busy: already in use
// by another program", 58 installs).
//
// WHAT CAN AND CANNOT BE TOLD. The open is refused because another program holds the radio (usb::kInUseError). Windows gives a program that is not elevated NO documented way
// to ask which process holds a device handle (Restart Manager's RmGetList, https://learn.microsoft.com/en-us/windows/win32/api/restartmanager/nf-restartmanager-rmgetlist, speaks of
// "applications and services that are currently using resources that have been registered with the Restart Manager session": files and services; no Microsoft page opened for this
// lane says it covers a device interface). So this does what can be done and says exactly that much:
//   1. VMWARE: the USB placeholder VMware leaves for a device it holds is on the bus (core/radio_setup.hpp VmwareHold, lane VM1). That one is CERTAIN.
//   2. KNOWN SDR PROGRAMS SEEN RUNNING: the running processes' file names are listed (CreateToolhelp32Snapshot with TH32CS_SNAPPROCESS, "Includes all processes in the system in
//      the snapshot", https://learn.microsoft.com/en-us/windows/win32/api/tlhelp32/nf-tlhelp32-createtoolhelp32snapshot; PROCESSENTRY32W::szExeFile is "The name of the executable
//      file for the process", https://learn.microsoft.com/en-us/windows/win32/api/tlhelp32/ns-tlhelp32-processentry32w; no elevation is mentioned on either page) and matched,
//      case-insensitively, against the table in radio_holder.cpp. A program that is running is NOT proved to hold THIS radio, so the sentence says "these programs are running...
//      one of them may have it" and never "X holds it".
// The table holds only programs whose file name was read on an official page (each entry carries its source). Nothing is sent anywhere: the names are shown on this PC and are
// never written to the diagnostic log, a report or a usage record.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace cascade::core::holder {

struct KnownProgram {
    const char* image;    // the process's executable file name, as the table's source gives it (matched without regard to case)
    const char* name;     // what a person calls it
    const char* source;   // the page the file name was read on
};
const std::vector<KnownProgram>& knownPrograms();

// The executable file names (no path) of the processes running now. Empty when the list cannot be read (and always off Windows).
using ProcessLister = std::function<std::vector<std::string>()>;
std::vector<std::string> listRunningImageNames();
// A TEST SEAM: a lister used by whoHoldsTheRadio when its caller gives none. Pass an empty function to put the real one back.
void setProcessListerForTest(ProcessLister lister);

struct Holder {
    std::string name;                    // "" unknown; "VMware"; "SDR#"; "SDR# or SDR++" (what lane RK1's OpenResult::holder carries)
    bool certain = false;                // true only for VMware's placeholder: the programs below are SEEN RUNNING, not proved to hold this radio
    std::vector<std::string> programs;   // the known programs seen running, each once, in the table's order
};

// THE HEADER LANE RK1 CALLS. `vmwareHeld` is core::radio_setup's VmwareHold::held() from the same scan (a placeholder with a problem code). `lister` null = the real one (or the
// test seam's).
Holder whoHoldsTheRadio(bool vmwareHeld, const ProcessLister& lister = ProcessLister());

// The short name for a sentence ("VMware", "SDR#", "SDR# or SDR++"); "" when nothing is known.
std::string holderName(const Holder& h);
// One plain sentence to follow "the radio is already in use by another program"; "" when nothing is known (the sentence then stands as it was).
std::string holderSentence(const Holder& h);

}  // namespace cascade::core::holder
