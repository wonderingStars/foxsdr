// FI8: DRIVER SETUP THAT SAYS WHETHER IT WORKED. Every radio family the USB check judges, through the four things that can happen: the driver is missing, the
// install worked, the person said no to the Windows prompt, and the radio still does not work after an install.
//
// Pure: every machine is an Inventory built by hand (core/radio_setup.hpp assess()), and nothing here starts a process, opens a radio or raises a prompt. The one
// route in the product that can raise a prompt (the RTL-SDR's one-click install) is behind FOXSDR_FAKE_RADIO_SETUP's synthetic machines in both windows, and this
// file never calls it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "core/radio_setup.hpp"
#include "core/winusb_install.hpp"
#include "test_check.hpp"

namespace rs = cascade::core::radiosetup;
namespace wu = cascade::core::winusb;

namespace {

bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }
bool anyHas(const std::vector<std::string>& v, const char* part) {
    for (const std::string& s : v) {
        if (has(s, part)) { return true; }
    }
    return false;
}
void print(const char* what, const std::vector<std::string>& v) {
    for (const std::string& s : v) { std::printf("      %s: %s\n", what, s.c_str()); }
}

rs::UsbNode node(std::uint16_t vid, std::uint16_t pid, int interfaceNumber, const char* service, unsigned problem) {
    rs::UsbNode n;
    n.vid = vid;
    n.pid = pid;
    n.deviceId = "USB\\FAKE\\1";
    n.instanceId = interfaceNumber < 0 ? n.deviceId : "USB\\FAKE&MI_00\\1";
    n.interfaceNumber = interfaceNumber;
    n.isDeviceNode = interfaceNumber < 0;
    n.service = service;
    n.problemCode = problem;
    return n;
}

// One family as it is plugged in. `good` is its state after the family's own remedy: the right driver, the vendor's software, and listed.
struct Family {
    const char* family;
    std::uint16_t vid, pid;
    const char* goodService;
};
const Family kFamilies[] = {
    {rs::kFamilyRtl, 0x0bda, 0x2838, "WinUSB"},       {rs::kFamilyAirspy, 0x1d50, 0x60a1, "WinUSB"},  {rs::kFamilyAirspyHf, 0x03eb, 0x800c, "WinUSB"},
    {rs::kFamilyHackRf, 0x1d50, 0x6089, "WinUSB"},    {rs::kFamilySdrPlay, 0x1df7, 0x3030, "WinUSB"}, {rs::kFamilyUsrp, 0x2500, 0x0020, "WinUSB"},
    {rs::kFamilyLime, 0x1d50, 0x6108, "WinUSB"},
};

// The other families the table knows are read out of it, so a family added there is tested here without a new row (the Mirics ids come from the driver's table).
std::vector<Family> allFamilies() {
    std::vector<Family> out(std::begin(kFamilies), std::end(kFamilies));
    for (const char* extra : {rs::kFamilyHydra, rs::kFamilyAor, rs::kFamilyIcr8600, rs::kFamilyMirics}) {
        for (const rs::KnownDevice& d : rs::knownDevices()) {
            if (std::string(d.family) == extra) {
                out.push_back({extra, d.vid, d.pid, "WinUSB"});
                break;
            }
        }
    }
    return out;
}

rs::Inventory machine() {
    rs::Inventory inv;
    inv.probed = true;
    inv.usbListed = true;
    inv.nativeChecked = true;
    return inv;
}

rs::Inventory broken(const Family& f) {
    rs::Inventory inv = machine();
    inv.usb.push_back(node(f.vid, f.pid, -1, "", 28));  // no driver at all
    return inv;
}

rs::Inventory working(const Family& f) {
    rs::Inventory inv = machine();
    inv.usb.push_back(node(f.vid, f.pid, -1, f.goodService, 0));
    inv.sdrplay.dllFound = true;
    inv.sdrplay.servicePresent = true;
    inv.sdrplay.serviceRunning = true;
    inv.sdrplay.serviceState = "running, auto start";
    inv.uhdRuntime = true;
    inv.soapyChecked = true;
    inv.visible.push_back(f.family);
    inv.visibleCount = 1;
    return inv;
}

void testEveryFamily() {
    const std::vector<Family> families = allFamilies();
    CHECK(families.size() == 11);  // rtl, airspy, airspy hf+, hackrf, sdrplay, usrp, lime, hydrasdr, aor, ic-r8600, mirics
    for (const Family& f : families) {
        std::printf("  family %s\n", f.family);
        // 1. DRIVER MISSING: one finding, not usable, with what to do, a button that goes somewhere, and an install target only for the RTL-SDR.
        const rs::Findings before = rs::assess(broken(f));
        CHECK(before.items.size() == 1);
        if (before.items.size() != 1) { continue; }
        const rs::Finding& x = before.items[0];
        CHECK(x.family == f.family);
        CHECK(x.kind != rs::Kind::Usable);
        CHECK(!x.explanation.empty());
        CHECK(!x.install.empty() && x.install != "Nothing to install.");
        CHECK(x.url.rfind("https://", 0) == 0);
        if (std::string(f.family) != rs::kFamilyRtl) { CHECK(x.installTarget.empty()); }  // FoxSDR installs only what it may

        // 2. INSTALL OK: the re-check says the radio is ready, by name.
        const std::vector<std::string> ok = rs::recheckSentences(before, rs::assess(working(f)));
        print("ready", ok);
        CHECK(ok.size() == 1);
        CHECK(anyHas(ok, x.deviceName.c_str()) && anyHas(ok, "is ready"));

        // 3 and 4. STILL NOT WORKING AFTER THE INSTALL (and what a declined prompt leaves): the re-check says so plainly, with a next step, and never "ready".
        const std::vector<std::string> still = rs::recheckSentences(before, rs::assess(broken(f)));
        print("still", still);
        CHECK(still.size() == 1);
        CHECK(anyHas(still, x.deviceName.c_str()) && anyHas(still, "still not ready") && anyHas(still, "restart the computer"));
        CHECK(!anyHas(still, "is ready"));

        // gone from the bus after the install
        const std::vector<std::string> gone = rs::recheckSentences(before, rs::assess(machine()));
        CHECK(gone.size() == 1 && anyHas(gone, "no longer") && anyHas(gone, "Plug it back in"));
    }
}

void testRtlInterfaceZeroKeepsTheInstallKeyOnlyForRtl() {
    // A composite RTL-SDR on no driver: the one family FoxSDR may install for.
    rs::Inventory inv;
    CHECK(rs::fakeInventory("rtl-nodriver", inv));
    const rs::Findings f = rs::assess(inv);
    CHECK(f.items.size() == 1 && !f.items[0].installTarget.empty());
}

void testTheDeclinedPromptSaysWhatToDoNext() {
    wu::Result r;
    r.outcome = wu::Outcome::Cancelled;
    const std::string s = wu::resultSentence(r);
    std::printf("      declined: %s\n", s.c_str());
    CHECK(has(s, "nothing was changed"));
    CHECK(has(s, "INSTALL DRIVER") && has(s, "Yes"));  // press it again and say yes
    CHECK(has(s, "Zadig"));                            // or by hand
}

void testNoRadioAndUnreadableBus() {
    const rs::Findings none = rs::assess(machine());
    const Family rtl = kFamilies[0];
    const std::vector<std::string> found = rs::recheckSentences(none, rs::assess(working(rtl)));
    print("found", found);
    CHECK(anyHas(found, "FoxSDR now sees") && anyHas(found, "is ready"));
    const std::vector<std::string> still = rs::recheckSentences(none, rs::assess(machine()));
    CHECK(still.size() == 1 && anyHas(still, "still no radio") && anyHas(still, "another USB port"));

    rs::Inventory unreadable = machine();
    unreadable.usbListed = false;
    const std::vector<std::string> cannot = rs::recheckSentences(rs::assess(broken(rtl)), rs::assess(unreadable));
    CHECK(cannot.size() == 1 && anyHas(cannot, "could not read"));
    CHECK(!anyHas(cannot, "is ready"));
}

void testNothingNeededSaysSo() {
    const Family rtl = kFamilies[0];
    const std::vector<std::string> same = rs::recheckSentences(rs::assess(working(rtl)), rs::assess(working(rtl)));
    CHECK(same.size() == 1 && anyHas(same, "nothing needs installing"));
    // ...and a radio that was fine and now is not is said too
    const std::vector<std::string> worse = rs::recheckSentences(rs::assess(working(rtl)), rs::assess(broken(rtl)));
    CHECK(worse.size() == 1 && anyHas(worse, "needs attention"));
}

// THE WINDOW'S TRACKER: no verdict until a probe that STARTED after the press has finished, and none after clear() (a declined prompt: nothing was changed).
void testTheTrackerWaitsForTheNextProbe() {
    const Family rtl = kFamilies[0];
    const rs::Findings before = rs::assess(broken(rtl));
    const rs::Findings after = rs::assess(working(rtl));
    rs::Recheck r;
    CHECK(r.sentences(after, 5).empty());  // nothing was pressed
    r.begin(before, 1);                    // pressed when one probe had finished
    CHECK(r.sentences(before, 1).empty()); // the new one has not
    CHECK(anyHas(r.sentences(after, 2), "is ready"));
    r.clear();
    CHECK(r.sentences(after, 3).empty());
}

}  // namespace

int main() {
    testEveryFamily();
    testRtlInterfaceZeroKeepsTheInstallKeyOnlyForRtl();
    testTheDeclinedPromptSaysWhatToDoNext();
    testNoRadioAndUnreadableBus();
    testNothingNeededSaysSo();
    testTheTrackerWaitsForTheNextProbe();
    return testSummary("test_radio_setup_recheck");
}
