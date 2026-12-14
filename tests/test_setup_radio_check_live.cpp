// THE SETUP RADIO CHECK ON THE REAL BUS (0.99.121, lane RK1): read-only. Reads this PC's real USB device list and driver bindings (radiosetup::collectInventory: property
// reads, nothing opened, nothing installed, no elevation, no sound), judges them with the real assess(), and runs the model on that real inventory with STAND-IN open and listen
// functions that never touch a radio. What it proves on the owner's real radios: which family each plugged-in radio is, what its driver row says, and what the check would
// offer (install driver / maker page / nothing). What it does NOT prove: that a radio opens and gives samples - that needs the real open and the signal judge (lane NS1's
// listen, bound by the setup window's lane), so those two rows are reported as stand-ins and the live open is WAITING FOR A HARDWARE SLOT.
//
// Run only on purpose: FOXSDR_ALLOW_REAL_HARDWARE_TESTS=1 (tests/hardware_guard.hpp). Use a scratch profile (APPDATA, LOCALAPPDATA, USERPROFILE) and CASCADE_CONFIG_TEST=1.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <string>

#include "core/radio_setup.hpp"
#include "core/setup_radio_check.hpp"
#include "hardware_guard.hpp"
#include "test_check.hpp"

namespace sc = cascade::core::setupcheck;
namespace rs = cascade::core::radiosetup;

int main() {
    if (cascade::testguard::skipUnlessRealHardwareAllowed("test_setup_radio_check_live", "reads the real USB bus and driver bindings (read only)")) { return 0; }

    const rs::Inventory inv = rs::collectInventory();
    CHECK(inv.probed);
    CHECK(inv.usbListed);
    const rs::Findings found = rs::assess(inv);
    std::printf("live: %zu finding(s) from the real bus\n", found.items.size());
    for (const rs::Finding& f : found.items) {
        const sc::FamilyPlan* p = sc::planForFamily(f.family);
        std::printf("  finding: %-10s %-22s kind=%s plan=%s\n", f.family.c_str(), f.deviceName.c_str(), rs::kindName(f.kind), p != nullptr ? "yes" : "NONE");
        CHECK(p != nullptr);   // every family the bus can name has an answer
    }

    int opens = 0;
    int listens = 0;
    sc::Hooks h;
    h.platform = sc::Platform::Windows;
    h.inventory = [&inv] { return inv; };
    h.open = [&opens](const sc::Candidate&) { ++opens; return sc::OpenResult{sc::OpenStatus::Opened, "", "", 2.4e6}; };               // STAND-IN: no radio is opened
    h.listen = [&listens](const sc::Candidate&, int) { ++listens; return sc::ListenResult{true, sc::Level::Strong, ""}; };            // STAND-IN: nothing is heard
    h.release = [](const sc::Candidate&) {};
    h.installDriver = [](const std::string&) { CHECK(false); return cascade::core::winusb::Result{}; };                               // must never be called here
    std::int64_t now = 0;
    h.nowMs = [&now] { return now; };
    h.persistNotReady = [](bool) {};
    sc::RadioCheck rc(h, sc::RadioCheck::Mode::Setup);
    rc.start();
    for (int i = 0; i < 6; ++i) { now += 100; rc.step(); }
    const sc::Snapshot s = rc.snapshot();
    std::printf("live: verdict=%s  title=\"%s\"\n", sc::verdictName(s.verdict), s.title.c_str());
    for (const sc::Row& r : s.rows) { std::printf("  row %-22s state=%d  %s\n", r.label.c_str(), static_cast<int>(r.state), r.text.c_str()); }
    for (const sc::Offer& o : s.offers) { std::printf("  offers: %s\n", o.label.c_str()); }
    std::printf("live: stand-in open() called %d time(s), listen() %d time(s): the open and signal rows above are NOT real\n", opens, listens);
    return testSummary("test_setup_radio_check_live");
}
