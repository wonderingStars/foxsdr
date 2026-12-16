// device_scan_plan.hpp - which SoapySDR drivers may be asked for devices while
// radios are open (2026-09-23).
//
// THE REPORT. The owner's B200 never appeared on the patch page: the patch
// only read the NATIVE list when it opened, and the SoapySDR scan - the only
// way a B200 is found - was DEFERRED OUTRIGHT while any radio was open. With an
// RTL-SDR in the receiver, the B200 could not be listed until it had been put
// into the receiver itself.
//
// WHY IT WAS DEFERRED, and why that was broader than it had to be. The 0.90.0
// field fault (core/tune_control.hpp, deviceScanAllowed) was SoapyRTLSDR's probe
// opening and resetting every RTL dongle on the bus - the one this process was
// streaming from included. That danger is to a device of the SAME FAMILY as the
// driver doing the probing: UHD's discovery looks for Ettus hardware and never
// opens an RTL dongle. So the scan can run while radios stream, as long as the
// drivers whose family is open are left out.
//
// WHAT THIS DECIDES, from the radios open in this process (the receiver's and
// every patch radio's): scan everything (none open), scan all but some
// (every open radio's family is known), or defer the whole scan as before -
// whenever it cannot vouch for a driver: a radio still OPENING, a family it
// does not know, or a SoapySDR device open that no receiver or patch radio
// accounts for (one the dead-device policy abandoned, whose driver is unknown).
//
// Pure: no device, no pipeline, no ImGui. test_device_scan_plan pins it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "core/i18n.hpp"  // FOX_TR_NOOP only

namespace cascade::gui {

// The crashed-search drivers split by whether a Refresh will still ask them (faulted = "uhd, airspy", noRetry = the ones with no tries left): the two
// lists the two sentences of the note read. Names are as the screen says them (friendlyDriverList).
inline void splitCrashedSearch(const std::string& faultedCsv, const std::string& noRetryCsv, std::string& again, std::string& left) {
    again.clear();
    left.clear();
    std::size_t i = 0;
    while (i <= faultedCsv.size()) {
        std::size_t j = faultedCsv.find(", ", i);
        if (j == std::string::npos) { j = faultedCsv.size(); }
        const std::string name = faultedCsv.substr(i, j - i);
        i = j + 2;
        if (name.empty()) { continue; }
        bool noRetry = false;
        std::size_t k = 0;
        while (k <= noRetryCsv.size()) {
            std::size_t m = noRetryCsv.find(", ", k);
            if (m == std::string::npos) { m = noRetryCsv.size(); }
            if (noRetryCsv.substr(k, m - k) == name) { noRetry = true; }
            k = m + 2;
        }
        std::string& dst = noRetry ? left : again;
        dst += (dst.empty() ? "" : ", ") + name;
    }
}

// The names of `csv` that are not in `removeCsv` (both ", "-joined).
inline std::string withoutNames(const std::string& csv, const std::string& removeCsv) {
    std::string out;
    std::size_t i = 0;
    while (i <= csv.size()) {
        std::size_t j = csv.find(", ", i);
        if (j == std::string::npos) { j = csv.size(); }
        const std::string name = csv.substr(i, j - i);
        i = j + 2;
        if (name.empty()) { continue; }
        bool drop = false;
        std::size_t k = 0;
        while (k <= removeCsv.size()) {
            std::size_t m = removeCsv.find(", ", k);
            if (m == std::string::npos) { m = removeCsv.size(); }
            if (removeCsv.substr(k, m - k) == name) { drop = true; }
            k = m + 2;
        }
        if (!drop) { out += (out.empty() ? "" : ", ") + name; }
    }
    return out;
}

// THE DRIVERS ON THE CRASHED LIST WHOSE LAST REFRESH RETRY RAN OUT ITS TIME (not a crash: the whole-bus child was killed at its budget): the two lists the
// two "did not finish in time" sentences read - slowAgain (a Refresh will still ask them) and slowLeft (no tries left). The crashed pair (again, left) is
// then what splitCrashedSearch says about the rest.
inline void splitSearchNotes(const std::string& faultedCsv, const std::string& noRetryCsv, const std::string& timedOutCsv, std::string& again,
                             std::string& left, std::string& slowAgain, std::string& slowLeft) {
    splitCrashedSearch(withoutNames(faultedCsv, timedOutCsv), noRetryCsv, again, left);
    std::string onlyTimedOut;
    {   // the timed-out names that really are on the crashed list
        const std::string notTimedOut = withoutNames(faultedCsv, timedOutCsv);
        onlyTimedOut = withoutNames(faultedCsv, notTimedOut);
    }
    splitCrashedSearch(onlyTimedOut, noRetryCsv, slowAgain, slowLeft);
}

// "uhd, airspy" -> "Ettus (UHD), airspy": driver names as the screen says them (only a driver with a well-known brand is renamed). Used by the note that
// says a driver's search crashed (the classic Source section and the Slint source panel).
inline std::string friendlyDriverList(const std::string& commaSeparated) {
    std::string out;
    std::size_t i = 0;
    while (i <= commaSeparated.size()) {
        std::size_t j = commaSeparated.find(", ", i);
        if (j == std::string::npos) { j = commaSeparated.size(); }
        std::string name = commaSeparated.substr(i, j - i);
        if (name == "uhd") { name = "Ettus (UHD)"; }
        if (!name.empty()) { out += (out.empty() ? "" : ", ") + name; }
        i = j + 2;
    }
    return out;
}

// One open radio: its family as the receiver and the patch name it ("rtlsdr",
// "hackrf", "soapy", ...) and its args ("driver=uhd,serial=..." for "soapy").
struct OpenRadio {
    std::string kind;
    std::string args;
};

enum class SoapyScanMode {
    Full,      // no radio open: the ordinary whole-bus scan
    SkipSome,  // radios open, all of known family: every driver but theirs
    Defer,     // cannot vouch for a driver: no scan now, exactly as before
};

struct SoapyScanPlan {
    SoapyScanMode mode = SoapyScanMode::Full;
    std::vector<std::string> skipDrivers;  // lower-case SoapySDR module keys
};

namespace detail {

inline std::string lowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
    }
    return s;
}

// "driver" out of "a=1,driver=uhd,serial=31", case-insensitive on the name.
inline std::string driverOf(const std::string& args) {
    std::size_t pos = 0;
    while (pos <= args.size()) {
        std::size_t end = args.find(',', pos);
        if (end == std::string::npos) { end = args.size(); }
        const std::string field = args.substr(pos, end - pos);
        const std::size_t eq = field.find('=');
        if (eq != std::string::npos) {
            std::string name = field.substr(0, eq);
            std::string value = field.substr(eq + 1);
            const auto trim = [](std::string& s) {
                while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) { s.erase(0, 1); }
                while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) { s.pop_back(); }
            };
            trim(name);
            trim(value);
            if (lowerAscii(name) == "driver") { return lowerAscii(value); }
        }
        if (end == args.size()) { break; }
        pos = end + 1;
    }
    return std::string();
}

// The value of one key of a SoapySDR argument string ("a=1, type = b200"), with the spaces round the name and the value taken off and the CASE OF THE VALUE KEPT
// (the name is matched in lower case: `key` is given lower-case); the empty string when the key is absent. `present` says whether the key was there at all (a key
// with an empty value is present).
inline std::string rawArgOf(const std::string& args, const std::string& key, bool* present = nullptr) {
    if (present != nullptr) { *present = false; }
    std::size_t pos = 0;
    while (pos <= args.size()) {
        std::size_t end = args.find(',', pos);
        if (end == std::string::npos) { end = args.size(); }
        const std::string field = args.substr(pos, end - pos);
        const std::size_t eq = field.find('=');
        if (eq != std::string::npos) {
            std::string name = field.substr(0, eq);
            std::string value = field.substr(eq + 1);
            const auto trim = [](std::string& t) {
                while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) { t.erase(0, 1); }
                while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) { t.pop_back(); }
            };
            trim(name);
            trim(value);
            if (lowerAscii(name) == key) {
                if (present != nullptr) { *present = true; }
                return value;
            }
        }
        if (end == args.size()) { break; }
        pos = end + 1;
    }
    return std::string();
}

// The same, with the value lower-cased: the form every "is it a B200 / is it uhd" comparison uses.
inline std::string argOf(const std::string& args, const std::string& key, bool* present = nullptr) {
    return lowerAscii(rawArgOf(args, key, present));
}

// A SAVED OR OPEN UHD RADIO THAT IS POSITIVELY A USB B200 (the B200, B210, B200mini and B205mini share UHD's device type "b200"): the row the search
// wrote - driver=uhd with type=b200 - and not one key that names a network or PCIe address (`addr`, `second_addr`, `mgmt_addr`, `resource`), which would
// make it a different radio whatever its type says. A row with no type (a hand-written "driver=uhd,serial=...") is NOT positively a B200: UHD would find
// such a serial on the network too.
inline bool isUsbB200Args(const std::string& args) {
    if (driverOf(args) != "uhd") { return false; }
    if (argOf(args, "type") != "b200") { return false; }
    for (const char* netKey : {"addr", "second_addr", "mgmt_addr", "resource"}) {
        bool present = false;
        argOf(args, netKey, &present);
        if (present) { return false; }
    }
    return true;
}

}  // namespace detail

// LARGER USB RECEIVE TRANSFERS FOR A USB B200 (SF3, 0.99.122). UHD gives a B2xx 16 receive transfers of 8176 bytes unless it is told otherwise (b200_impl.cpp at
// v4.8.0.0). `recv_frame_size` is a UHD TRANSPORT DEVICE ARGUMENT (the B200's constructor reads it from what Device::make is given, not from the stream): the bytes
// in each transfer, at most 16360. Measured on a B200 on USB 2 at 10 MS/s, 16360 alone took the share of samples delivered from about 50% to about 65% on a busy
// PC and from about 61% to about 81% on a quiet one.
// The COUNT of transfers (`num_recv_frames`) is deliberately left at UHD's 16. Raising it to 256, as SDRangel's plugin does, added next to no speed there, and
// closing a B200 can already crash inside UHD (its USB transport waits 10 ms per cancelled transfer and then frees them all); more in flight is the worse case.
// Only a row that is positively a USB B200 is given the key, and one the person typed is left exactly as it is.
inline std::string withUsbB200Buffers(const std::string& args) {
    if (!detail::isUsbB200Args(args)) { return args; }
    bool present = false;
    detail::argOf(args, "recv_frame_size", &present);
    return present ? args : args + ",recv_frame_size=16360";
}

// THE READ'S WAIT ON A USB B200 (SF3, 0.99.122). One receive transfer of `frameSamples` samples arrives every frameSamples/rate seconds, so a wait shorter than that
// reports a "timeout" on a healthy stream (812 a minute at 62.5 kS/s with 16360-byte transfers, counted in the minute's stream health line). The wait is half as long
// again as that interval, never under `floorUs` and never over 100 ms: the longest a stop or a retune may wait behind one read. 0 frames = not such a radio.
inline long usbB200ReadWaitUs(std::size_t frameSamples, double rateHz, long floorUs) {
    if (frameSamples == 0 || !(rateHz > 0.0)) { return floorUs; }
    const double us = 1.5e6 * static_cast<double>(frameSamples) / rateHz;
    const long wait = static_cast<long>(us < 100000.0 ? us : 100000.0);
    return wait > floorUs ? wait : floorUs;
}

// The SoapySDR modules whose discovery probe could open a radio of this
// family. `known` is false for a family this table does not cover - and then
// the caller must not scan at all, because it cannot say what is safe.
//
// Native families map to the Soapy module that drives the same hardware. The
// Mirics chip is claimed by the SDRplay module as well as SoapyMiri, and the
// claim runs BOTH WAYS: an RSP1/RSP1A/RSP2 is the same Mirics chip on the bus
// whether it was opened through the native Mirics driver (mirisdr), the native
// SDRplay API driver (sdrplay) or either SoapySDR module - so every one of
// those leaves all three module names out. Through 0.99.34 "sdrplay" left out
// only {"sdrplay"}, and a scan beside an open RSP still ran SoapyMiri's probe.
// An RX888 is SoapySDDC's.
inline std::vector<std::string> soapyModulesForFamily(const std::string& kind,
                                                      const std::string& args, bool& known) {
    known = true;
    static const std::vector<std::string> kMirics = {"sdrplay", "miri", "mirisdr"};
    const std::string k = detail::lowerAscii(kind);
    if (k == "siggen" || k == "file" || k.empty()) { return {}; }
    if (k == "rtlsdr") { return {"rtlsdr"}; }
    if (k == "hackrf") { return {"hackrf"}; }
    if (k == "airspy") { return {"airspy"}; }
    if (k == "airspyhf") { return {"airspyhf"}; }
    // SoapyHydraSDR registers itself as "hydrasdr"
    // (github.com/hydrasdr/SoapyHydraSDR, Registration.cpp:78).
    if (k == "hydrasdr") { return {"hydrasdr"}; }
    if (k == "sdrplay" || k == "mirisdr") { return kMirics; }
    if (k == "rx888") { return {"sddc"}; }
    if (k == "pluto") { return {"plutosdr"}; }
    // THE RTL_TCP CLIENT is a TCP connection to a server somewhere else: no
    // SoapySDR module's probe can reach it, so it protects no local dongle. A
    // KNOWN family with nothing to leave out - the scan proceeds beside it.
    if (k == "rtltcp" || k == "kiwisdr" || k == "rawiq") { return {}; }
    if (k == "soapy") {
        const std::string d = detail::driverOf(args);
        if (d == "sdrplay" || d == "miri" || d == "mirisdr") { return kMirics; }
        if (!d.empty()) { return {d}; }
    }
    known = false;
    return {};
}

// The decision. `soapyOpenUnaccounted` is how many SoapySDR devices are open
// in this process beyond the ones in `open` (SoapySource::openDeviceCount()
// less the SoapySDR radios listed) - above zero, a radio is open whose driver
// nobody here can name. `opening` is true while any radio is still being
// opened: its device may already be inside a driver, and the scan waits.
inline SoapyScanPlan planSoapyScan(const std::vector<OpenRadio>& open, int soapyOpenUnaccounted,
                                   bool opening) {
    SoapyScanPlan plan;
    if (opening || soapyOpenUnaccounted > 0) {
        plan.mode = SoapyScanMode::Defer;
        return plan;
    }
    bool anyRadio = false;
    for (const OpenRadio& r : open) {
        bool known = true;
        const std::vector<std::string> mods = soapyModulesForFamily(r.kind, r.args, known);
        if (!known) {
            plan.mode = SoapyScanMode::Defer;
            plan.skipDrivers.clear();
            return plan;
        }
        const std::string k = detail::lowerAscii(r.kind);
        if (k != "siggen" && k != "file" && !k.empty()) { anyRadio = true; }
        for (const std::string& m : mods) {
            if (std::find(plan.skipDrivers.begin(), plan.skipDrivers.end(), m) ==
                plan.skipDrivers.end()) {
                plan.skipDrivers.push_back(m);
            }
        }
    }
    plan.mode = anyRadio ? SoapyScanMode::SkipSome : SoapyScanMode::Full;
    return plan;
}

// WHETHER A SCAN IN FLIGHT MAY PROBE A RADIO ABOUT TO BE OPENED - the other
// half of the same rule. The Source panel greys itself out while a scan runs,
// so the receiver never opens a radio under one; the patch opens its radios
// by itself (START, a saved patch, a radio switched on), and did not wait.
// `scanSkip` is the drivers the scan in flight left out - empty for a whole-bus
// scan, which may probe anything. The generator is never touched; a family the
// table does not know is assumed touched.
inline bool scanMayProbe(const std::vector<std::string>& scanSkip, const std::string& kind,
                         const std::string& args) {
    const std::string k = detail::lowerAscii(kind);
    // A sound card is reached through the audio stack, never the USB bus a
    // SoapySDR probe walks.
    // An rtl_tcp source is a TCP connection: no probe walks that either.
    if (k == "siggen" || k == "file" || k == "soundcard" || k == "rtltcp" || k == "kiwisdr" || k == "rawiq" || k.empty()) {
        return false;
    }
    if (scanSkip.empty()) { return true; }
    bool known = true;
    const std::vector<std::string> mods = soapyModulesForFamily(kind, args, known);
    if (!known || mods.empty()) { return true; }
    for (const std::string& m : mods) {
        if (std::find(scanSkip.begin(), scanSkip.end(), m) == scanSkip.end()) { return true; }
    }
    return false;
}

// Whether a device row belongs to one of the drivers a scan left out - such a
// row is KEPT from the previous list, because that scan could not have seen it.
inline bool rowFromSkippedDriver(const std::vector<std::string>& skipDrivers,
                                 const std::string& rowArgs) {
    const std::string d = detail::driverOf(rowArgs);
    return !d.empty() &&
           std::find(skipDrivers.begin(), skipDrivers.end(), d) != skipDrivers.end();
}

// ---------------------------------------------------------------------------
// DRIVERS WITH NOTHING TO FIND (2026-09-25)
// ---------------------------------------------------------------------------
//
// Field report F204602B5329B268 (0.99.35, Windows 10.0.28000): the SoapySDR
// scan's child probing driver=uhd died, on a machine whose only radio was an
// SDRplay RSPdx. UHD's discovery loads libusb and walks the whole USB bus on a
// thread per device family, and that walk is where this product's known UHD
// faults live - so on a machine with no USRP it costs a crash risk and finds
// nothing. It is asked only when a USRP could be there.
//
// One USB device as the read-only SetupAPI / sysfs listing reports it
// (usb::presentUsbIds - nothing is opened to produce it).
struct UsbVidPid {
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
};

// THE USB IDS UHD LOOKS FOR, taken from UHD itself rather than remembered
// (checked 2026-09-25 against EttusResearch/uhd master and v4.8.0.0:
// host/lib/usrp/b200/b200_iface.hpp B200_VENDOR_ID 0x2500, B200_VENDOR_NI_ID
// 0x3923, B200_PRODUCT_ID 0x0020, B200MINI 0x0021, B205MINI 0x0022, B206MINI
// 0x0023, B200_PRODUCT_NI_ID 0x7813, B210_PRODUCT_NI_ID 0x7814 - the list
// b200_find searches, b200_vid_pid_pairs in b200_impl.hpp; host/utils/
// uhd-usrp.rules, which adds the USRP1 fffe:0002 and the B100 2500:0002; and
// the WinUSB INFs UHD 4.10's installer ships in share/uhd/images). Every
// Ettus product is matched by vendor alone, so a future one is not missed;
// National Instruments makes a great deal that is not a USRP, so its vendor
// id counts only with the two B2xx product ids. The FX3 bootloader ids
// (04b4:00f3/00f0) are NOT here: b200_find never searches them - only UHD's
// b2xx_fx3_utils recovery tool does.
inline bool isUsrpUsbId(const UsbVidPid& id) {
    if (id.vid == 0x2500) { return true; }
    if (id.vid == 0x3923 && (id.pid == 0x7813 || id.pid == 0x7814)) { return true; }
    if (id.vid == 0xFFFE && id.pid == 0x0002) { return true; }
    return false;
}

// Any USRP among the listed USB devices - the same answer the rule below
// builds on, named so the scan can keep it for the hint under the Source list
// (uhdImagesMissingHint).
inline bool anyUsrpUsbId(const std::vector<UsbVidPid>& presentUsb) {
    for (const UsbVidPid& id : presentUsb) {
        if (isUsrpUsbId(id)) { return true; }
    }
    return false;
}

// ---------------------------------------------------------------------------
// THE OPEN OF A SAVED UHD ROW THAT HAS NO TYPE (LB2, 0.99.121, crash row 52)
// ---------------------------------------------------------------------------
//
// A saved radio the program wrote carries `type=b200` and its open is already B200-only. A hand-written row - "driver=uhd,serial=<S>" - has no type, so
// SoapySDR's Device::make runs UHD's find with no type in the hint: every Ettus family at once, three of them on one shared libusb context (libusb issue 1793,
// fixed in libusb 1.0.30), and a network broadcast for three more. On the owner's real B200 that open was the ONE path that crashed (1 of 60 starts of the
// released program, lane HB1). The fix is the one the scan already has: tell UHD the type. It is told ONLY when that is provably right - the row's serial is
// the serial of a B200-family USB device that is on the bus now - because a type cannot be invented for a row that may name a network radio.
//
// One USB device as the read-only listing reports it, with the serial string its descriptor gave (usb::enumerateWinUsb / enumerateUnbound; nothing is opened).
struct UsbVidPidSerial {
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    std::string serial;
};

// THE USB IDS OF THE RADIOS UHD CALLS type "b200" (the B200, B210, B200mini, B205mini, B206mini): 2500:0020..0023, and National Instruments' own 3923:7813 /
// 3923:7814 (b200_vid_pid_pairs in UHD host/lib/usrp/b200/b200_impl.hpp, the list b200_find searches; the same ids isUsrpUsbId's comment cites). The Ettus
// vendor id alone is NOT enough here: 2500:0002 is the B100 and fffe:0002 the USRP1, which are other families that UHD's `type` does not call "b200".
inline bool isB200FamilyUsbId(std::uint16_t vid, std::uint16_t pid) {
    if (vid == 0x2500) { return pid >= 0x0020 && pid <= 0x0023; }
    if (vid == 0x3923) { return pid == 0x7813 || pid == 0x7814; }
    return false;
}

// Whether a saved row is the shape this rule is about: `driver=uhd`, a serial, NO `type` key at all and none of the keys that name a network or PCIe address.
inline bool isTypelessUhdRowWithSerial(const std::string& args) {
    if (detail::driverOf(args) != "uhd") { return false; }
    bool hasType = false;
    detail::argOf(args, "type", &hasType);
    if (hasType) { return false; }
    for (const char* netKey : {"addr", "second_addr", "mgmt_addr", "resource"}) {
        bool present = false;
        detail::argOf(args, netKey, &present);
        if (present) { return false; }
    }
    bool hasSerial = false;
    const std::string serial = detail::rawArgOf(args, "serial", &hasSerial);
    return hasSerial && !serial.empty();
}

// WHAT Device::make IS GIVEN for a saved row: the row as it is, or - for a typeless uhd row whose serial is, exactly (case and all), the serial of a
// B200-family USB device in `present` - the row with `type=b200` added. Any doubt (another driver, a type already there, a network key, no serial, no such
// device on the bus, a serial the bus walk could not read) returns `args` untouched, so the open is exactly what it was. The saved row is never rewritten.
inline std::string withUsbB200Type(const std::string& args, const std::vector<UsbVidPidSerial>& present) {
    if (!isTypelessUhdRowWithSerial(args)) { return args; }
    const std::string serial = detail::rawArgOf(args, "serial");
    for (const UsbVidPidSerial& d : present) {
        if (!isB200FamilyUsbId(d.vid, d.pid)) { continue; }
        // A bus-generated instance id ("7&38A180A5&0&0000") is what Windows answers for a device that reports no serial: it names no radio.
        if (d.serial.empty() || d.serial.find('&') != std::string::npos) { continue; }
        if (d.serial == serial) { return args + ",type=b200"; }
    }
    return args;
}

// ---------------------------------------------------------------------------
// A SAVED B200 THAT UHD SAYS IT CANNOT FIND: BUSY OR NOT PLUGGED IN? (lane KM2, 0.99.121; fault ledger row 12 and the real-B200 check of 14 December)
// ---------------------------------------------------------------------------
//
// UHD answers both cases with the same exception ("LookupError: KeyError: No devices found for -----> Device Address: ..."): a second copy of FoxSDR
// streaming from the board, and a board that is not plugged in. Both reached the person as one sentence filed "vendor", 20 of 20 starts each, where an
// RTL-SDR is told apart (the first is "in use by another program" with its retries and its hand-off, the second "not plugged in" with the wait for its arrival).
// The USB listing the program already takes tells them apart AFTER UHD's call has returned (never beside UHD's own search: libusb issue 1793): a B200-family
// device with the saved serial on the bus is a board UHD could not open - the busy case - and no such device on the bus is the absent case.
enum class UhdNoDevicesVerdict {
    NotApplicable,   // not a UHD "No devices found" for a row this rule is about (another driver or error, a network radio, a type that is not b200): nothing is said
    OnTheBus,        // a B200-family device with the row's serial is on the bus: UHD found no device to open, and the board is there - held by another program
    NotOnTheBus,     // the row is positively a USB B200 and the answered listing holds no B200-family device with its serial: not plugged in
    Unknown,         // the listing did not answer, or holds a B200 whose serial could not be read, or the row has no type: no claim either way
};

// UHD's own words for "nothing found", wherever they sit in the error text (the open wraps them as "open failed: LookupError: KeyError: No devices found ...").
inline bool uhdErrorSaysNoDevices(const std::string& error) {
    std::string e;
    e.reserve(error.size());
    for (char c : error) { e.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c); }
    return e.find("no devices found") != std::string::npos;
}

// `args` is the saved row as the open was given it; `listingAnswered` is false when the bus listing timed out or threw (a listing that answered with nothing
// is true and an empty `present`). Only a row with a serial and no network or PCIe key is judged: UHD finds a network USRP with no USB device at all, so the
// bus says nothing about it. A row that is positively a USB B200 (type=b200, the shape the program writes) can be NotOnTheBus; a row with no type can only be
// OnTheBus (its serial IS a B200 here), never absent (it may name a radio on the network).
inline UhdNoDevicesVerdict uhdNoDevicesVerdict(const std::string& args, const std::string& error, bool listingAnswered, const std::vector<UsbVidPidSerial>& present) {
    if (!uhdErrorSaysNoDevices(error)) { return UhdNoDevicesVerdict::NotApplicable; }
    if (detail::driverOf(args) != "uhd") { return UhdNoDevicesVerdict::NotApplicable; }
    for (const char* netKey : {"addr", "second_addr", "mgmt_addr", "resource"}) {
        bool hasKey = false;
        detail::argOf(args, netKey, &hasKey);
        if (hasKey) { return UhdNoDevicesVerdict::NotApplicable; }
    }
    bool hasType = false;
    const std::string type = detail::argOf(args, "type", &hasType);
    if (hasType && type != "b200") { return UhdNoDevicesVerdict::NotApplicable; }
    bool hasSerial = false;
    const std::string serial = detail::rawArgOf(args, "serial", &hasSerial);
    if (!hasSerial || serial.empty()) { return UhdNoDevicesVerdict::NotApplicable; }
    if (!listingAnswered) { return UhdNoDevicesVerdict::Unknown; }
    bool unreadableSerialOnBus = false;
    for (const UsbVidPidSerial& d : present) {
        if (!isB200FamilyUsbId(d.vid, d.pid)) { continue; }
        // The same reading of "no serial" as withUsbB200Type: a bus-generated instance id names no radio. It MAY be this one, so it blocks an "absent" claim.
        if (d.serial.empty() || d.serial.find('&') != std::string::npos) { unreadableSerialOnBus = true; continue; }
        if (d.serial == serial) { return UhdNoDevicesVerdict::OnTheBus; }
    }
    if (unreadableSerialOnBus || !hasType) { return UhdNoDevicesVerdict::Unknown; }
    return UhdNoDevicesVerdict::NotOnTheBus;
}

// Which SoapySDR drivers this scan should not ask, because nothing of theirs
// can be here. Today at most {"uhd"}, which is left out unless ANY of:
//
//   - `usbListed` is false: the USB listing itself failed, so absence is
//     unknown and the probe runs as it always did (never a guess towards
//     hiding a radio);
//   - a USRP is on the USB bus (isUsrpUsbId);
//   - one of `namedSoapyArgs` is a UHD device ("driver=uhd,...") - the saved
//     source, the open one, or a patch radio: the user has one, and a
//     network USRP's address lives in exactly these args;
//   - `lookForNetworkUsrps`: the Settings switch (off by default) for USRPs
//     UHD finds over the network (N2xx, X3xx, N3xx, E3xx over Ethernet) or on
//     PCIe (X3xx via NI-RIO), none of which is on the USB bus.
inline std::vector<std::string> soapyDriversWithNoHardware(
    const std::vector<UsbVidPid>& presentUsb, bool usbListed,
    const std::vector<std::string>& namedSoapyArgs, bool lookForNetworkUsrps) {
    if (!usbListed || lookForNetworkUsrps) { return {}; }
    if (anyUsrpUsbId(presentUsb)) { return {}; }
    for (const std::string& args : namedSoapyArgs) {
        if (detail::driverOf(args) == "uhd") { return {}; }
    }
    return {"uhd"};
}

// THE SOAPYSDR DRIVERS WHOSE PROBE TALKS TO THE NETWORK (drive fixes 3, item 1). Their find functions open a UDP or TCP socket to look for
// radios on other machines; on Windows the first such socket of a program raises the firewall's "allow this app" prompt for the helper
// (cascade.exe), which covers the whole desktop. They are asked only when the user has asked for network radios
// (the SIGNAL bank's "Look for network USRPs" tick, FOXAPP_OP_SET_NETWORK_USRP_SCAN) or has one named (a saved source, the open one, a patch
// radio) - the rule the "uhd" line above already follows.
inline const std::vector<std::string>& soapyNetworkDrivers() {
    static const std::vector<std::string> kNames = {"remote", "netsdr", "redpitaya"};
    return kNames;
}

// The drivers to leave out of this scan so that it cannot make a socket the firewall asks about: soapyNetworkDrivers() unless the switch is on
// or one of them is named; plus the answer of soapyDriversWithNoHardware (the "uhd" rule). A failed USB listing changes nothing for the network
// drivers: a probe that can raise a prompt is not made on a guess.
inline std::vector<std::string> soapyDriversToLeaveOut(
    const std::vector<UsbVidPid>& presentUsb, bool usbListed,
    const std::vector<std::string>& namedSoapyArgs, bool lookForNetworkUsrps) {
    std::vector<std::string> out = soapyDriversWithNoHardware(presentUsb, usbListed, namedSoapyArgs, lookForNetworkUsrps);
    if (lookForNetworkUsrps) { return out; }
    for (const std::string& d : soapyNetworkDrivers()) {
        bool named = false;
        for (const std::string& args : namedSoapyArgs) {
            if (detail::driverOf(args) == d) { named = true; }
        }
        if (!named) { out.push_back(d); }
    }
    return out;
}

// UHD is asked, and the network switch is off and no UHD source is named: UHD must look on the USB bus only (a USB USRP is a B2xx, whose UHD
// device type is "b200"; UHD's network find functions return nothing when the hint names another type, which is the broadcast that raises
// the prompt). True when that restriction applies. Dormant when UHD is left out (absent) or the switch is on.
//
// A NAMED UHD SOURCE THAT IS POSITIVELY A USB B200 DOES NOT LIFT THE RESTRICTION (LB1, 0.99.121, crash row 52). The lift exists because a network USRP's
// address lives in the named args; a B200 row has no address. Without the restriction UHD's find starts one thread per device family at once
// (host/lib/device.cpp v4.8.0.0 lines 88-94): the B200, B100 and USRP1 families then list the USB bus through ONE libusb context at the same moment,
// which libusb 1.0.27's Windows backend does not survive (libusb issue 1793: an access violation on a device whose private data is not filled yet,
// fixed in libusb 1.0.30), and the X300, USRP2 and MPM families broadcast on the LAN. With type=b200 only the B200 family runs
// (b100_find, usrp1_find, usrp2_find, x300_find and mpmd_find each return at once for another type). Any named UHD source that is not positively a
// B200 - a network USRP, another family, a row with no type - keeps the old rule, because the user may have a USRP that needs the unrestricted search.
inline bool soapyUhdUsbOnly(const std::vector<std::string>& absentDrivers, const std::vector<std::string>& namedSoapyArgs,
                            bool lookForNetworkUsrps) {
    if (lookForNetworkUsrps) { return false; }
    for (const std::string& d : absentDrivers) {
        if (detail::lowerAscii(d) == "uhd") { return false; }
    }
    for (const std::string& args : namedSoapyArgs) {
        if (detail::driverOf(args) == "uhd" && !detail::isUsbB200Args(args)) { return false; }
    }
    return true;
}

// THE ONE LINE UNDER THE SOURCE LIST when the last scan left UHD out (review
// of 5e7b968): a user whose USRP is on the network, and who has never opened
// it here, would otherwise lose it from the list with nothing on screen to
// say why or what to do. English, marked for the catalogues; the Source
// section draws tr() of it. Null - nothing drawn - whenever UHD was asked.
// `absentDrivers` is the scan's own list (soapyDriversWithNoHardware), so
// the line can never claim a skip that did not happen.
inline const char* networkUsrpHint(const std::vector<std::string>& absentDrivers) {
    for (const std::string& d : absentDrivers) {
        if (detail::lowerAscii(d) == "uhd") {
            return FOX_TR_NOOP(
                "Network USRPs are not searched - tick Look for network USRPs to include them");
        }
    }
    return nullptr;
}

// THE ONE LINE UNDER THE SOURCE LIST when the scan ran UHD's probe and UHD
// itself said it has no firmware images (2026-10-21). radioconda installs
// SoapyUHD and uhd.dll but ships NO images directory, so UHD's find warns
// "Could not find path for image: usrp_b200_fw.hex ... <no images directory
// located>" and returns zero devices - while the B200 sits healthy on the bus
// with the right driver, the radio-setup page calls it usable, and the Source
// list is simply empty. Same contract as networkUsrpHint above: English,
// marked for the catalogues, drawn with tr(); null means nothing is drawn.
// `uhdReportedNoImages` is the scan's own answer (EnumResult::uhdImagesMissing,
// latched off UHD's warning in the enumeration child); `usrpOnUsb` is whether
// the scan's USB listing held a USRP (anyUsrpUsbId), so the line never claims
// a radio that is not there.
inline const char* uhdImagesMissingHint(bool uhdReportedNoImages, bool usrpOnUsb) {
    if (!uhdReportedNoImages || !usrpOnUsb) { return nullptr; }
    return FOX_TR_NOOP(
        "A USRP is plugged in but UHD has no firmware images - install the UHD images "
        "package (radioconda: run uhd_images_downloader) or set UHD_IMAGES_DIR");
}

}  // namespace cascade::gui
