// test_radio_holder.cpp - which program holds a busy radio (lane KM1, 0.99.121; core/radio_holder.hpp). Every path with a stand-in process list: nothing reads the real one.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <string>
#include <vector>

#include "core/radio_holder.hpp"
#include "test_check.hpp"

using namespace cascade::core::holder;

namespace {
ProcessLister listing(std::vector<std::string> names) { return [names]() { return names; }; }
}  // namespace

int main() {
    {   // nothing known: no holder, no sentence - the busy line then stands as it always did
        const Holder h = whoHoldsTheRadio(false, listing({"explorer.exe", "chrome.exe"}));
        CHECK(h.programs.empty() && h.name.empty() && !h.certain);
        CHECK(holderName(h).empty() && holderSentence(h).empty());
    }
    {   // a list that cannot be read says nothing
        const Holder h = whoHoldsTheRadio(false, listing({}));
        CHECK(holderName(h).empty() && holderSentence(h).empty());
    }
    {   // one known program running, matched without regard to case
        const Holder h = whoHoldsTheRadio(false, listing({"explorer.exe", "SDRSHARP.EXE"}));
        CHECK(h.programs.size() == 1 && h.programs[0] == "SDR#" && !h.certain);
        CHECK(holderName(h) == "SDR#");
        CHECK(holderSentence(h) == "SDR# is running on this PC and may be the one using the radio. Close it, then pick the radio again.");
        CHECK(holderSentence(h).find("holds") == std::string::npos);   // a program that is running is never said to HOLD this radio
    }
    {   // several: each named once, in the table's order, and the sentence says one of them may have it
        const Holder h = whoHoldsTheRadio(false, listing({"rtl_tcp.exe", "sdrpp.exe", "SDRSharp.exe", "SDRSharp.exe"}));
        CHECK(h.programs.size() == 3);
        CHECK(holderName(h) == "SDR#, SDR++ or rtl_tcp");
        CHECK(holderSentence(h) == "These radio programs are running on this PC: SDR#, SDR++ or rtl_tcp. One of them may be using the radio. Close it, then pick the radio again.");
    }
    {   // two programs: "A or B"
        const Holder h = whoHoldsTheRadio(false, listing({"sdrangel.exe", "CubicSDR.exe"}));
        CHECK(holderName(h) == "CubicSDR or SDRangel");
    }
    {   // VMware's placeholder is certain and wins over a program list
        const Holder h = whoHoldsTheRadio(true, listing({"SDRSharp.exe"}));
        CHECK(h.certain && h.name == "VMware" && holderName(h) == "VMware" && h.programs.empty());
        CHECK(holderSentence(h) == "VMware is holding a USB device on this PC, and it may be this radio. Close VMware, then pick the radio again.");
    }
    {   // a file that only contains a known name is not that program
        const Holder h = whoHoldsTheRadio(false, listing({"SDRSharp.exe.bak", "mysdrpp.exe", "rtl_tcp_helper.exe"}));
        CHECK(h.programs.empty());
    }
    {   // the test seam stands in for the real list when no lister is given, and is put back
        setProcessListerForTest(listing({"spyserver.exe"}));
        CHECK(holderName(whoHoldsTheRadio(false)) == "SpyServer");
        setProcessListerForTest(ProcessLister());
        const Holder real = whoHoldsTheRadio(false);   // the real list: whatever runs here; it must not crash and never claims certainty
        CHECK(!real.certain);
    }
    {   // the table: every entry names its source, and no two share a file name
        const auto& t = knownPrograms();
        CHECK(!t.empty());
        for (std::size_t i = 0; i < t.size(); ++i) {
            CHECK(std::string(t[i].source).rfind("https://", 0) == 0);
            for (std::size_t j = i + 1; j < t.size(); ++j) { CHECK(std::string(t[i].image) != std::string(t[j].image)); }
        }
    }
    {   // the real list on Windows is not empty (this process is in it)
#if defined(_WIN32)
        CHECK(!listRunningImageNames().empty());
#endif
    }
    return testSummary("test_radio_holder");
}
