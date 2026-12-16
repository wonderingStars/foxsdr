// radio_setup.cpp - see radio_setup.hpp for what this is and why.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/radio_setup.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <thread>
#include <utility>

#include <mutex>
#include <set>

#include "core/driver_policy.hpp"
#include "core/health_events.hpp"
#include "core/i18n.hpp"
#include "core/leak_on_purpose.hpp"
#include "core/radio_reporter.hpp"
#include "core/telemetry.hpp"
#include "core/utf8_text.hpp"
#include "source/aor_source.hpp"
#include "source/hydrasdr_source.hpp"
#include "source/icr8600_source.hpp"
#include "source/hackrf_source.hpp"   // hackRfUsbName is called on every platform (plain C++ header; it was Windows-only, which broke the Linux compile)
#include "source/msi2500.hpp"
#include "source/rtlsdr_source.hpp"
#include "usb/test_usb_switch.hpp"
#include "source/rx888_source.hpp"
#include "usb/usb_device.hpp"

#if defined(_WIN32)
// clang-format off
#include <windows.h>
// initguid.h must precede the headers that DECLARE the property keys, or they
// are only extern references and the link fails (usb/winusb_device.cpp).
#include <initguid.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <devpkey.h>
// clang-format on

#include "source/airspy_source.hpp"
#include "source/airspyhf_source.hpp"
#include "source/sdrplay_service.hpp"
#include "source/soapy_modules.hpp"
#include "usb/usb_device.hpp"
#endif

namespace cascade::core::radiosetup {

using cascade::i18n::tr;

namespace {

// --- the places a finding sends a person ------------------------------------
//
// Official vendor pages only, each answered a HEAD request with HTTP 200 on
// 2026-10-06 (the list and the result are in the release notes' build log).
//
// SDRplay: www.sdrplay.com/downloads now redirects to the SDRconnect
// application's page, which is not where the API is; www.sdrplay.com/api
// redirects to sdrplay.com/hardware-api ("Hardware API"), the page that carries
// the API installer, and that is the one used.
constexpr const char* kZadigUrl = "https://zadig.akeo.ie/";
constexpr const char* kSdrPlayUrl = "https://www.sdrplay.com/api/";
constexpr const char* kUhdUrl = "https://files.ettus.com/binaries/uhd/";
constexpr const char* kAirspyUrl = "https://airspy.com/download/";
constexpr const char* kLimeUrl = "https://wiki.myriadrf.org/Lime_Suite";
constexpr const char* kPothosUrl = "https://downloads.myriadrf.org/builds/PothosSDR/";

bool iequals(const std::string& a, const char* b) {
    std::size_t i = 0;
    for (; i < a.size() && b[i] != '\0'; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return i == a.size() && b[i] == '\0';
}

std::string lowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
    }
    return s;
}

}  // namespace

// --- families ----------------------------------------------------------------

std::string familyForDriver(const std::string& driverKey) {
    const std::string k = lowerAscii(driverKey);
    if (k == "rtlsdr") { return kFamilyRtl; }
    if (k == "airspy") { return kFamilyAirspy; }
    if (k == "airspyhf") { return kFamilyAirspyHf; }
    if (k == "hackrf") { return kFamilyHackRf; }
    if (k == "hydrasdr") { return kFamilyHydra; }
    if (k == "aor") { return kFamilyAor; }
    if (k == "icr8600") { return kFamilyIcr8600; }
    // The Mirics-family modules and the SDRplay API are one thing to a person:
    // an RSP, reached through the API, whichever row lists it
    // (gui/device_scan_plan.hpp, soapyModulesForFamily).
    if (k == "sdrplay" || k == "miri" || k == "mirisdr") { return kFamilySdrPlay; }
    if (k == "uhd") { return kFamilyUsrp; }
    if (k == "lime" || k == "lms7") { return kFamilyLime; }
    return std::string();
}

// --- the known radios ----------------------------------------------------------
//
// WHERE EVERY ID WAS READ (2026-10-06, from the vendors' own files fetched that
// day, not from memory):
//
//   RTL-SDR     0bda:2832 and 0bda:2838  osmocom/rtl-sdr rtl-sdr.rules, lines 19
//               and 22; the rest of the RTL2832U family is the list the native
//               driver already opens (rtlSdrUsbIds, from librtlsdr's table).
//   Airspy      1d50:60a1                airspy/airspyone_host 52-airspy.rules
//   Airspy HF+  03eb:800c                airspy/airspyhf 52-airspyhf.rules
//   HackRF      1d50:6089 (One), 604b (Jawbreaker), cc15 (rad1o)
//                                        greatscottgadgets/hackrf 53-hackrf.rules
//   SDRplay RSP 1df7:2500 RSP1, 3000 RSP1A, 3010 RSP2, 3020 RSPduo, 3030 RSPdx,
//               3050 RSP1B, 3060 RSPdx-R2
//                                        SDRplay's own udev rules and usb.ids
//                                        entries (install_lib.sh in
//                                        srcejon/sdrplayapi, lines 151-157 and
//                                        233). 1df7:2500 is also the Mirics
//                                        reference design (source/msi2500.cpp),
//                                        so a television stick on that id is
//                                        named an RSP1 here; the instruction it
//                                        gets (the SDRplay API) is still the
//                                        only one that applies to the id.
//   USRP        2500:0020 B200/B210, 0021 B200mini, 0022 B205mini, 0023 B206mini,
//               3923:7813 B200 and 3923:7814 B210 (National Instruments' id)
//                                        EttusResearch/uhd host/utils/
//                                        uhd-usrp.rules. The FX3 bootloader ids
//                                        are left out: UHD itself never searches
//                                        them.
//   LimeSDR     1d50:6108 (FX3) and 0403:601f (FT601)
//                                        myriadrf/LimeSuite udev-rules/
//                                        64-limesuite.rules. The same file's
//                                        04b4:8613 and 04b4:00f1 are the bare
//                                        Cypress FX3 ids half the USB 3 world
//                                        shares, so they are not claimed.
//
// NEVER DESTROYED (0.99.89, crash signature 74EEC22DE4163D64): collectInventory's
// bus walk reads this on the probe's DETACHED worker (Probe::start), which can
// still be running when main returns and the C runtime runs the static
// destructors. A heap object nothing deletes outlives exit, like
// source::rtlSdrUsbIds(); tests/test_radio_setup_exit.cpp holds both.
const std::vector<KnownDevice>& knownDevices() {
    static const std::vector<KnownDevice>* const table =
        cascade::core::leakOnPurpose(new std::vector<KnownDevice>([]() {
        std::vector<KnownDevice> t = {
            {0x1d50, 0x60a1, kFamilyAirspy, "Airspy"},
            {0x03eb, 0x800c, kFamilyAirspyHf, "Airspy HF+"},
            {0x1d50, 0x6089, kFamilyHackRf, "HackRF"},   // a One or a Pro: assess() names it from what the device announces
            {0x1d50, 0x604b, kFamilyHackRf, "HackRF Jawbreaker"},
            {0x1d50, 0xcc15, kFamilyHackRf, "rad1o (HackRF firmware)"},
            {0x1df7, 0x2500, kFamilySdrPlay, "SDRplay RSP1"},
            {0x1df7, 0x3000, kFamilySdrPlay, "SDRplay RSP1A"},
            {0x1df7, 0x3010, kFamilySdrPlay, "SDRplay RSP2"},
            {0x1df7, 0x3020, kFamilySdrPlay, "SDRplay RSPduo"},
            {0x1df7, 0x3030, kFamilySdrPlay, "SDRplay RSPdx"},
            {0x1df7, 0x3050, kFamilySdrPlay, "SDRplay RSP1B"},
            {0x1df7, 0x3060, kFamilySdrPlay, "SDRplay RSPdx-R2"},
            {0x2500, 0x0020, kFamilyUsrp, "USRP B200/B210"},
            {0x2500, 0x0021, kFamilyUsrp, "USRP B200mini"},
            {0x2500, 0x0022, kFamilyUsrp, "USRP B205mini"},
            {0x2500, 0x0023, kFamilyUsrp, "USRP B206mini"},
            {0x3923, 0x7813, kFamilyUsrp, "USRP B200"},
            {0x3923, 0x7814, kFamilyUsrp, "USRP B210"},
            {0x1d50, 0x6108, kFamilyLime, "LimeSDR-USB"},
            {0x0403, 0x601f, kFamilyLime, "LimeSDR-USB"},
        };
        // The RTL2832U family: every id the native driver can open, which is
        // every id Windows can have bound a driver to.
        for (const cascade::usb::UsbId& id : cascade::source::rtlSdrUsbIds()) {
            t.push_back({id.vid, id.pid, kFamilyRtl, "RTL-SDR (RTL2832U)"});
        }
        // THE OTHER NATIVE DRIVERS (mustfix-b, C3), each id from the driver's own match table. An id the table above already holds (the RSP ids the Mirics driver also
        // matches) keeps the entry it has.
        const auto add = [&t](std::uint16_t vid, std::uint16_t pid, const char* family, const char* name) {
            for (const KnownDevice& k : t) { if (k.vid == vid && k.pid == pid) { return; } }
            t.push_back({vid, pid, family, name});
        };
        for (const cascade::usb::UsbId& id : cascade::source::hydraSdrUsbIds()) { add(id.vid, id.pid, kFamilyHydra, "HydraSDR"); }
        for (const cascade::usb::UsbId& id : cascade::source::aorUsbIds()) { add(id.vid, id.pid, kFamilyAor, "AOR I/Q interface"); }
        for (const cascade::usb::UsbId& id : cascade::source::icr8600UsbIds()) { add(id.vid, id.pid, kFamilyIcr8600, "Icom IC-R8600"); }
        for (const cascade::source::msi2500::DeviceModel& m : cascade::source::msi2500::deviceModels()) { add(m.vid, m.pid, kFamilyMirics, m.label); }
        return t;
    }()));
    return *table;
}

const KnownDevice* findKnownDevice(std::uint16_t vid, std::uint16_t pid) {
    for (const KnownDevice& d : knownDevices()) {
        if (d.vid == vid && d.pid == pid) { return &d; }
    }
    return nullptr;
}

bool busNodeWanted(std::uint16_t vid, std::uint16_t pid) {
    if (findKnownDevice(vid, pid) != nullptr) { return true; }
    // The RX888's two ids are Cypress FX3's own, so the table does not claim them; assess() still has to see them to say one may be an RX888.
    for (const cascade::usb::UsbId& id : cascade::source::rx888UsbIds()) {
        if (id.vid == vid && id.pid == pid) { return true; }
    }
    return false;
}

bool busNodeFrom(const BusDevnode& d, UsbNode& out) {
    if (!busNodeWanted(d.vid, d.pid)) { return false; }
    UsbNode n;
    n.vid = d.vid;
    n.pid = d.pid;
    n.instanceId = d.instanceId;
    n.deviceId = d.instanceId;
    const std::size_t mi = d.instanceId.find("&MI_");
    if (mi != std::string::npos && mi + 6 <= d.instanceId.size()) {
        n.interfaceNumber = static_cast<int>(std::strtol(d.instanceId.substr(mi + 4, 2).c_str(), nullptr, 16));
        if (!d.parentInstanceId.empty()) { n.deviceId = d.parentInstanceId; }
    }
    n.isDeviceNode = n.interfaceNumber < 0;
    n.service = d.service;
    n.provider = d.provider;
    n.deviceClass = d.deviceClass;
    n.description = d.description;
    n.problemCode = d.problemCode;
    out = std::move(n);
    return true;
}

const char* kindName(Kind k) {
    switch (k) {
    case Kind::Usable: return "usable";
    case Kind::WrongDriver: return "wrong-driver";
    case Kind::VendorMissing: return "vendor-missing";
    case Kind::NotVisible: return "not-visible";
    case Kind::NoDevice: return "no-device";
    case Kind::NotChecked: return "not-checked";
    }
    return "unknown";
}

// --- assess ------------------------------------------------------------------------

namespace {

bool listed(const Inventory& inv, const std::string& family) {
    return std::find(inv.visible.begin(), inv.visible.end(), family) != inv.visible.end();
}

// WHAT IS BOUND TO THIS RADIO, in the words of the log: the service Windows
// reports, with the INF's provider beside it, or "no driver". A composite
// dongle's interface 0 is where the SDR half lives and where Zadig binds, so it
// is read first; the parent (usbccgp, Windows' own composite driver) and the
// remote-control interface are only the answer when nothing better is.
struct Bound {
    bool hasDriver = false;     // a service other than usbccgp is bound somewhere
    bool winusb = false;        // WinUSB is bound to some devnode of the radio
    bool anyWorking = false;    // some devnode has a service and no problem code
    std::string service;        // the service named, "" when none
    std::string installed;      // for the log and the finding
};

Bound boundOf(const std::vector<const UsbNode*>& nodes) {
    Bound b;
    std::vector<const UsbNode*> order = nodes;
    // Interface 0 first, then the rest in the order found; the device node
    // (interface -1) sorts after any interface child of the same radio.
    std::stable_sort(order.begin(), order.end(), [](const UsbNode* x, const UsbNode* y) {
        const auto rank = [](const UsbNode* n) { return n->interfaceNumber == 0 ? 0 : (n->interfaceNumber > 0 ? 1 : 2); };
        return rank(x) < rank(y);
    });
    for (const UsbNode* n : order) {
        if (iequals(n->service, "WinUSB")) { b.winusb = true; }
        if (!n->service.empty() && n->problemCode == 0) { b.anyWorking = true; }
    }
    for (const UsbNode* n : order) {
        if (n->service.empty() || iequals(n->service, "usbccgp")) { continue; }
        b.hasDriver = true;
        b.service = n->service;
        b.installed = n->service;
        if (!n->provider.empty()) { b.installed += " (" + n->provider + ")"; }
        return b;
    }
    unsigned code = 0;
    for (const UsbNode* n : order) {
        if (n->problemCode != 0) {
            code = n->problemCode;
            if (code == 28) { break; }
        }
    }
    b.installed = "no driver";
    if (code != 0) { b.installed += " (problem code " + std::to_string(code) + ")"; }
    return b;
}

Finding makeFinding(Kind kind, const KnownDevice& d, const std::string& installed,
                    const std::string& title, const std::string& explanation,
                    const std::string& install, const char* url) {
    Finding f;
    f.kind = kind;
    f.family = d.family;
    f.deviceName = d.name;
    f.vid = d.vid;
    f.pid = d.pid;
    f.installed = installed;
    f.title = title;
    f.explanation = explanation;
    f.install = install;
    f.url = url;
    return f;
}

// WHAT AN RTL STICK CALLS ITSELF, when that is a product's name: "" otherwise, and the table's name stands. The text is the stick's own, so only printable ASCII is
// kept and at most 32 characters of it; only the families of name below are believed, because most sticks say what every other stick says ("RTL2838UHIDIR").
std::string productNameIn(const std::vector<const UsbNode*>& nodes) {
    for (const UsbNode* n : nodes) {
        std::string s;
        for (const char c : n->description) {
            if (c >= 0x20 && c < 0x7f) { s += c; }
        }
        s.erase(0, s.find_first_not_of(' '));
        if (s.size() > 32) { s.resize(32); }
        s.erase(s.find_last_not_of(' ') + 1);
        if (s.rfind("Blog V", 0) == 0) { return "RTL-SDR " + s + " (RTL2832U)"; }   // RTL-SDR Blog V4, V4L
        if (s.rfind("NESDR", 0) == 0) { return s + " (RTL2832U)"; }                 // Nooelec's
    }
    return std::string();
}

Finding wrongDriver(const KnownDevice& d, const Bound& b) {
    const std::string family = d.family;
    const std::string title = formatText(tr("%s: wrong driver"), d.name);
    const std::string why =
        b.hasDriver ? formatText(tr("%s is plugged in, but Windows has given it the %s driver, so "
                                    "SDR software cannot open it."),
                                 d.name, b.service.c_str())
                    : formatText(tr("%s is plugged in, but Windows has no working driver for it, "
                                    "so SDR software cannot open it."),
                                 d.name);
    std::string install;
    const char* url = kZadigUrl;
    if (family == kFamilyRtl) {
        install = tr("Install the WinUSB driver with Zadig: tick Options -> List All Devices, "
                     "select \"Bulk-In, Interface (Interface 0)\", choose WinUSB and click "
                     "Replace Driver, then press CHECK AGAIN.");
    } else if (family == kFamilyHackRf || family == kFamilyHydra || family == kFamilyAor ||
               family == kFamilyIcr8600 || family == kFamilyMirics) {
        install = formatText(tr("Install the WinUSB driver with Zadig: tick Options -> List All "
                                "Devices, select %s, choose WinUSB and click Replace Driver, then "
                                "press CHECK AGAIN."),
                             d.name);
    } else if (family == kFamilyAirspy || family == kFamilyAirspyHf) {
        install = formatText(tr("Install the WinUSB driver for %s: run Airspy's WinUSB "
                                "Compatibility Driver from airspy.com, or use Zadig "
                                "(zadig.akeo.ie), then press CHECK AGAIN."),
                             d.name);
        url = kAirspyUrl;
    } else if (family == kFamilySdrPlay) {
        install = tr("Install the SDRplay API 3.x from sdrplay.com (it installs the service and "
                     "the RSP's driver), then press CHECK AGAIN.");
        url = kSdrPlayUrl;
    } else if (family == kFamilyUsrp) {
        install = tr("Install UHD from Ettus Research (it installs the driver and the library), "
                     "then unplug the radio, plug it back in and press CHECK AGAIN.");
        url = kUhdUrl;
    } else {
        install = tr("Install the Lime Suite driver package, then unplug the radio, plug it back "
                     "in and press CHECK AGAIN.");
        url = kLimeUrl;
    }
    return makeFinding(Kind::WrongDriver, d, b.installed, title, why, install, url);
}

Finding judge(const KnownDevice& d, const std::vector<const UsbNode*>& nodes,
              const Inventory& inv) {
    const std::string family = d.family;
    const Bound b = boundOf(nodes);

    // The radios FoxSDR's own USB transport drives: they must be on WinUSB, and
    // then its own enumeration should list them.
    if (family == kFamilyRtl || family == kFamilyAirspy || family == kFamilyAirspyHf ||
        family == kFamilyHackRf) {
        if (!b.winusb) { return wrongDriver(d, b); }
        if (inv.nativeChecked && !listed(inv, family)) {
            return makeFinding(Kind::NotVisible, d, b.installed,
                               formatText(tr("%s: not listed by FoxSDR"), d.name),
                               formatText(tr("%s has the WinUSB driver bound, but FoxSDR's own "
                                             "scan did not list it."),
                                          d.name),
                               tr("Unplug the radio and plug it back in, then press CHECK AGAIN. "
                                  "Close any other program that uses it."),
                               kZadigUrl);
        }
    } else if (family == kFamilyHydra || family == kFamilyAor || family == kFamilyIcr8600 || family == kFamilyMirics) {
        // The native drivers that take the radio over WinUSB and need nothing else (no vendor service, no library): on WinUSB, or wrong driver. (Whether the
        // application's own scan lists them is not judged here: the probe runs no enumeration for these families.)
        if (!b.winusb) { return wrongDriver(d, b); }
    } else if (family == kFamilySdrPlay) {
        // An RSP is driven by the SDRplay API service, which holds the USB
        // handle; without sdrplay_api.dll and a running service it cannot even
        // be listed (source/sdrplay_service.hpp).
        // INSTALLED AND NOT RUNNING is not "not installed" (lane RF1): the person is told to start the service, not to download it again.
        if (inv.sdrplay.dllFound && inv.sdrplay.servicePresent && !inv.sdrplay.serviceRunning) {
            Finding stopped = makeFinding(Kind::VendorMissing, d, inv.sdrplay.serviceState,
                               formatText(tr("%s: SDRplay service not running"), d.name),
                               formatText(tr("%s is plugged in and the SDRplay API is installed, but the SDRplay API service is not running, and an RSP cannot be listed or opened without it."),
                                          d.name),
                               tr("In Windows Services, start SDRplay API Service (if it is disabled, set its startup type to Automatic first), then press CHECK AGAIN."),
                               kSdrPlayUrl);
            stopped.serviceStopped = true;   // the setup check tells the person to start it: no download offered (lane RK1)
            return stopped;
        }
        if (!(inv.sdrplay.dllFound && inv.sdrplay.serviceRunning)) {
            return makeFinding(Kind::VendorMissing, d, inv.sdrplay.serviceState,
                               formatText(tr("%s: vendor software missing"), d.name),
                               formatText(tr("%s is plugged in, but the SDRplay API service is "
                                             "not installed or not running, and an RSP cannot be "
                                             "listed or opened without it."),
                                          d.name),
                               tr("Install the SDRplay API 3.x from sdrplay.com (it installs the "
                                  "service and the RSP's driver), then press CHECK AGAIN."),
                               kSdrPlayUrl);
        }
        if (!b.anyWorking) { return wrongDriver(d, b); }
    } else if (family == kFamilyUsrp) {
        if (!b.winusb) { return wrongDriver(d, b); }
        if (!inv.uhdRuntime) {
            return makeFinding(Kind::VendorMissing, d, b.installed,
                               formatText(tr("%s: vendor software missing"), d.name),
                               formatText(tr("%s is plugged in and has its driver, but UHD "
                                             "(Ettus Research's driver library) was not found on "
                                             "this computer, and FoxSDR cannot open a USRP "
                                             "without it."),
                                          d.name),
                               tr("Install UHD from Ettus Research (it installs the driver and "
                                  "the library), then unplug the radio, plug it back in and "
                                  "press CHECK AGAIN."),
                               kUhdUrl);
        }
    } else {
        // The LimeSDR's driver comes from its own package and its name is not
        // one this check can vouch for, so only "no working driver" is judged.
        if (!b.anyWorking) { return wrongDriver(d, b); }
    }

    // A USRP THE SCAN RAN AGAINST AND UHD COULD NOT IDENTIFY (2026-10-21):
    // radioconda installs uhd.dll and SoapyUHD but ships no firmware images,
    // so UHD's find warns "Could not find path for image ... <no images
    // directory located>" and lists nothing - while the driver and the runtime
    // above both check out. Judged BEFORE the generic "not listed" below,
    // whose advice (install PothosSDR or radioconda) is exactly what this user
    // already followed.
    if (family == kFamilyUsrp && inv.soapyChecked && inv.uhdImagesMissing &&
        !listed(inv, family)) {
        return makeFinding(Kind::VendorMissing, d, b.installed,
                           formatText(tr("%s: vendor software missing"), d.name),
                           formatText(tr("%s is plugged in and UHD is installed, but UHD has no "
                                         "firmware images, so it cannot identify or open a "
                                         "USRP."),
                                      d.name),
                           tr("Install the UHD firmware images (radioconda: run "
                              "uhd_images_downloader) or set UHD_IMAGES_DIR to an images "
                              "directory, then press CHECK AGAIN."),
                           kUhdUrl);
    }

    // Both families that FoxSDR reaches only through a SoapySDR vendor module:
    // judged only once the application has actually run that scan.
    if ((family == kFamilyUsrp || family == kFamilyLime) && inv.soapyChecked &&
        !listed(inv, family)) {
        return makeFinding(Kind::NotVisible, d, b.installed,
                           formatText(tr("%s: not listed by FoxSDR"), d.name),
                           formatText(tr("%s has the right driver, but FoxSDR reaches it through "
                                         "a SoapySDR vendor module and its scan found none."),
                                      d.name),
                           tr("Install PothosSDR or radioconda (both carry the SoapySDR modules), "
                              "then press Refresh in the Source section."),
                           kPothosUrl);
    }

    return makeFinding(Kind::Usable, d, b.installed, formatText(tr("%s: ready"), d.name),
                       formatText(tr("Windows shows %s with the right driver and FoxSDR can use "
                                     "it."),
                                  d.name),
                       tr("Nothing to install."), cascade::core::kHomepageUrl);
}

}  // namespace

Findings assess(const Inventory& inv) {
    Findings out;
    out.vmware = inv.vmware;   // a notice beside the findings, never one of them (VmwareHold in the header)

    if (!inv.probed || !inv.usbListed) {
        Finding f;
        f.kind = Kind::NotChecked;
        f.installed = inv.note;
        f.title = tr("Radio drivers were not checked");
        f.explanation =
            !inv.probed ? std::string(tr("FoxSDR does not check radio drivers on this system."))
                        : std::string(tr("FoxSDR could not read this computer's list of USB "
                                         "devices, so it cannot say which driver is missing."));
        f.install = tr("Nothing to install.");
        f.url = cascade::core::kHomepageUrl;
        out.items.push_back(std::move(f));
        return out;  // showPage stays false: nothing is known
    }

    // One radio = the devnodes that share a USB device node, in the order the
    // bus walk met them.
    std::vector<std::string> order;
    for (const UsbNode& n : inv.usb) {
        if (findKnownDevice(n.vid, n.pid) == nullptr) { continue; }
        if (std::find(order.begin(), order.end(), n.deviceId) == order.end()) {
            order.push_back(n.deviceId);
        }
    }
    const auto nodesOf = [&inv](const std::string& id) {
        std::vector<const UsbNode*> nodes;
        for (const UsbNode& n : inv.usb) {
            if (n.deviceId == id && findKnownDevice(n.vid, n.pid) != nullptr) { nodes.push_back(&n); }
        }
        return nodes;
    };
    const auto modelOf = [](const std::vector<const UsbNode*>& nodes) {
        KnownDevice d = *findKnownDevice(nodes.front()->vid, nodes.front()->pid);
        if (std::string(d.family) == kFamilyHackRf) { d.name = cascade::source::hackRfUsbName(d.pid, nodes.front()->description); }
        return d;
    };
    // WHICH IS WHICH, before any sentence is written: a known stick by its own name; rows that would still read the same are numbered in the order of their instance
    // ids, so a number stays with its device however the bus lists them.
    std::vector<std::string> names;
    for (const std::string& id : order) {
        const std::vector<const UsbNode*> nodes = nodesOf(id);
        const KnownDevice d = modelOf(nodes);
        const std::string product = std::string(d.family) == kFamilyRtl ? productNameIn(nodes) : std::string();
        names.push_back(product.empty() ? std::string(d.name) : product);
    }
    std::vector<std::string> shown = names;
    for (std::size_t i = 0; i < order.size(); ++i) {
        std::size_t same = 0;
        std::size_t before = 0;
        for (std::size_t j = 0; j < order.size(); ++j) {
            if (names[j] != names[i]) { continue; }
            ++same;
            if (order[j] < order[i]) { ++before; }
        }
        if (same > 1) { shown[i] += " " + std::to_string(before + 1); }
    }
    for (std::size_t i = 0; i < order.size(); ++i) {
        const std::string& id = order[i];
        const std::vector<const UsbNode*> nodes = nodesOf(id);
        const KnownDevice d = modelOf(nodes);
        // An RTL's sentences name it as the list does. Every other family keeps the model's name in them: its Zadig step says what to select by that name.
        KnownDevice said = d;
        if (std::string(d.family) == kFamilyRtl) { said.name = shown[i].c_str(); }
        Finding f = judge(said, nodes, inv);
        f.deviceName = d.name;
        f.shownName = shown[i];
        f.unit = id;
        // THE ONE-CLICK INSTALL'S TARGET: interface 0 of an RTL-SDR on the
        // wrong driver. The elevated helper checks it again against the device.
        // W12: the reviewed allow-list (core/driver_policy.hpp) says which radios the installer may EVER touch; a node it does not
        // allow gets no target even when the family word matches, so a row added to this file cannot reach the installer unreviewed.
        if (f.kind == Kind::WrongDriver && f.family == kFamilyRtl) {
            for (const UsbNode* n : nodes) {
                if (n->interfaceNumber == 0 && !n->instanceId.empty() &&
                    driverpolicy::decide(n->vid, n->pid, n->interfaceNumber).action == driverpolicy::Action::InstallWinUsb) {
                    f.installTarget = n->instanceId;
                }
            }
        }
        out.items.push_back(std::move(f));
    }

    // AN RX888 WITHOUT ITS DRIVER (0.99.122). Both of its USB identities are Cypress FX3's own, which other USB 3 hardware shares, so the table above never claims them,
    // and without WinUSB the program cannot ask the device what it is: the check said no radio was found at all. It is named as what it MAY be, nothing is installed for it
    // and it is counted nowhere (countsFor below). With WinUSB bound it is left to the program's own list, which can ask it.
    for (const std::uint16_t pid : {static_cast<std::uint16_t>(0x00f3), static_cast<std::uint16_t>(0x00f1)}) {
        std::vector<const UsbNode*> nodes;
        bool winusb = false;
        for (const UsbNode& n : inv.usb) {
            if (n.vid != 0x04b4 || n.pid != pid) { continue; }
            nodes.push_back(&n);
            winusb = winusb || iequals(n.service, "WinUSB");
        }
        out.fx3Bound = out.fx3Bound || winusb;
        if (nodes.empty() || winusb) { continue; }
        Finding f;
        f.kind = Kind::WrongDriver;
        f.family = kFamilyRx888;
        f.maybe = true;
        f.deviceName = "Cypress FX3";   // the row the first-time setup and CHECK AGAIN show: it claims no more than the device's maker
        f.vid = 0x04b4;
        f.pid = pid;
        f.installed = boundOf(nodes).installed;
        f.title = tr("May be an RX888: the WinUSB driver is missing");
        f.explanation = tr("A Cypress FX3 USB device is plugged in without the WinUSB driver. An RX888 receiver looks like this, and so does some other USB 3 hardware, so "
                           "FoxSDR cannot tell which it is.");
        f.install = tr("If it is your RX888: install the WinUSB driver with Zadig (zadig.akeo.ie): tick Options -> List All Devices, select the device, choose WinUSB and click "
                       "Replace Driver, then press CHECK AGAIN. An RX888 may need this twice: once as it is plugged in, and once more after FoxSDR has loaded its firmware.");
        f.url = kZadigUrl;
        out.items.push_back(std::move(f));
        break;
    }

    if (out.items.empty()) {
        Finding f;
        f.kind = Kind::NoDevice;
        f.title = tr("No radio found on the USB ports");
        f.explanation =
            tr("Windows lists no supported radio on any USB port. Plug one in - directly, not "
               "through a hub - and press CHECK AGAIN. FoxSDR supports RTL-SDR, Airspy, Airspy "
               "HF+, HackRF, SDRplay RSP, USRP B2xx and LimeSDR radios; the signal generator and "
               "IQ file playback need no hardware.");
        f.install = tr("Plug in a supported radio, then press CHECK AGAIN.");
        f.url = cascade::core::kHomepageUrl;
        out.items.push_back(std::move(f));
    }

    for (const Finding& f : out.items) {
        if (f.kind == Kind::Usable) { out.anyUsable = true; }
    }
    // THE PAGE OPENS BY ITSELF only for a person who has no radio the program
    // can use: nothing usable on the bus AND nothing its own enumeration
    // listed (a radio on a network, or of a family this table does not know,
    // is still a radio).
    out.showPage = !out.anyUsable && inv.visibleCount == 0 && inv.visible.empty();
    return out;
}

// --- the re-check -------------------------------------------------------------

std::vector<std::string> recheckSentences(const Findings& before, const Findings& now) {
    std::vector<std::string> out;
    for (const Finding& x : now.items) {
        if (x.kind == Kind::NotChecked) {
            out.push_back(tr("Checked again: FoxSDR could not read the list of USB devices, so it cannot say whether that worked. Press CHECK AGAIN; if it stays like this, restart the computer."));
            return out;
        }
    }
    const auto ready = [](const std::string& name) { return formatText(tr("Checked again: %s is ready. Choose it in the Source section."), name.c_str()); };
    const auto stillNot = [](const std::string& name) {
        return formatText(tr("Checked again: %s is still not ready. Follow the steps shown for it, then unplug it, plug it back in and press CHECK AGAIN. If it stays like "
                             "this, restart the computer, then use Report a problem."),
                          name.c_str());
    };
    // A machine that had no radio on the bus.
    if (before.items.size() == 1 && before.items.front().kind == Kind::NoDevice) {
        for (const Finding& x : now.items) {
            if (x.kind == Kind::NoDevice) { continue; }
            out.push_back(formatText(tr("Checked again: FoxSDR now sees %s."), shownNameOf(x).c_str()));
            out.push_back(x.kind == Kind::Usable ? ready(shownNameOf(x)) : stillNot(shownNameOf(x)));
        }
        if (out.empty()) { out.push_back(tr("Checked again: still no radio on the USB ports. Try another USB port and another cable, then press CHECK AGAIN.")); }
        return out;
    }
    // Each radio that needed something, matched with the same model afterwards (two of one model are matched in the order the bus listed them).
    std::vector<bool> taken(now.items.size(), false);
    // The very device first, for every one that is still there, so that two of one model are not taken for each other when one has gone.
    std::vector<const Finding*> itself(before.items.size(), nullptr);
    for (std::size_t w = 0; w < before.items.size(); ++w) {
        const Finding& was = before.items[w];
        if (was.family.empty() || was.unit.empty()) { continue; }
        for (std::size_t i = 0; i < now.items.size(); ++i) {
            const Finding& x = now.items[i];
            if (!taken[i] && x.unit == was.unit && x.vid == was.vid && x.pid == was.pid && x.family == was.family) {
                taken[i] = true;
                itself[w] = &x;
                break;
            }
        }
    }
    const auto match = [&](const Finding& was) -> const Finding* {
        if (itself[static_cast<std::size_t>(&was - before.items.data())] != nullptr) { return itself[static_cast<std::size_t>(&was - before.items.data())]; }
        for (std::size_t i = 0; i < now.items.size(); ++i) {
            const Finding& x = now.items[i];
            // A guess is followed across its two ids: with the driver on, an RX888 loads its firmware and comes back as the other one.
            if (!taken[i] && x.vid == was.vid && (x.pid == was.pid || was.maybe) && x.family == was.family) {
                taken[i] = true;
                return &x;
            }
        }
        return nullptr;
    };
    for (const Finding& was : before.items) {
        if (was.family.empty()) { continue; }
        const Finding* is = match(was);
        if (was.kind == Kind::Usable) {
            if (is != nullptr && is->kind != Kind::Usable) { out.push_back(formatText(tr("Checked again: %s now needs attention. Follow the steps shown for it."), shownNameOf(was).c_str())); }
            continue;
        }
        if (is == nullptr && was.maybe && now.fx3Bound) {
            out.push_back(ready(shownNameOf(was)));
        } else if (is == nullptr) {
            out.push_back(formatText(tr("Checked again: %s is no longer on the USB ports. Plug it back in, then press CHECK AGAIN."), shownNameOf(was).c_str()));
        } else {
            out.push_back(is->kind == Kind::Usable ? ready(shownNameOf(*is)) : stillNot(shownNameOf(*is)));
        }
    }
    if (out.empty()) { out.push_back(tr("Checked again: nothing needs installing.")); }
    return out;
}

std::vector<std::string> summaryLines(const Inventory& inv, const Findings& f) {
    std::vector<std::string> lines;
    if (!inv.probed) {
        lines.push_back("radio setup: not probed (" +
                        (inv.note.empty() ? std::string("no reason given") : inv.note) + ")");
        return lines;
    }
    if (!inv.usbListed) {
        lines.push_back("radio setup: the USB bus could not be listed" +
                        (inv.note.empty() ? std::string() : " (" + inv.note + ")"));
        return lines;
    }
    std::string bus = "radio setup: " + std::to_string(inv.usb.size()) +
                      " devnode(s) of known radios on the bus; the application lists " +
                      std::to_string(inv.visibleCount) + " radio(s)";
    if (!inv.visible.empty()) {
        bus += " [";
        for (std::size_t i = 0; i < inv.visible.size(); ++i) {
            bus += (i == 0 ? "" : ",") + inv.visible[i];
        }
        bus += "]";
    }
    lines.push_back(bus);
    lines.push_back("radio setup: sdrplay api dll " +
                    std::string(inv.sdrplay.dllFound ? "found" : "not found") + ", service " +
                    (inv.sdrplay.serviceState.empty() ? std::string("unknown")
                                                      : inv.sdrplay.serviceState) +
                    "; uhd " + std::string(inv.uhdRuntime ? "found" : "not found") +
                    std::string(inv.uhdImagesMissing ? " (no firmware images)" : ""));
    for (const Finding& x : f.items) {
        std::string s = "radio setup: ";
        if (!x.family.empty()) { s += x.family + " " + x.deviceName + " "; }
        s += kindName(x.kind);
        if (!x.installed.empty()) { s += " [" + x.installed + "]"; }
        lines.push_back(std::move(s));
    }
    if (f.vmware.held()) { lines.push_back("radio setup: " + vmwareHoldLogText(f.vmware)); }
    lines.push_back(std::string("radio setup: page wanted: ") + (f.showPage ? "yes" : "no"));
    return lines;
}

// --- a USB device VMware holds (0.99.120, lane VM1) -----------------------------------------------------------------------------------------------

VmwareHold vmwareHoldFrom(const std::vector<UsbBusDevice>& bus) {
    VmwareHold h;
    for (const UsbBusDevice& d : bus) {
        if (d.vid != kVmwareUsbVid || d.pid != kVmwareUsbPid) { continue; }
        if (d.problemCode == 0) { continue; }   // a working placeholder: VMware gave the device to a running virtual machine on purpose
        ++h.devices;                            // not working, or a status that could not be read: held
    }
    return h;
}

VmwareHold checkVmwareHold(const UsbBusReader& reader) {
    try {
        return vmwareHoldFrom(reader ? reader() : readUsbBus());
    } catch (...) {
        return VmwareHold{};   // a check that cannot run says nothing: it never takes a scan down
    }
}

// --- a maker's advice is for the owner of that maker's radio (0.99.121, lane RK1) ----------------------------------------------------------------

bool makerRadioOnUsb(const char* family, const std::vector<UsbBusDevice>& bus) {
    if (family == nullptr || family[0] == '\0') { return false; }
    for (const UsbBusDevice& d : bus) {
        const KnownDevice* known = findKnownDevice(d.vid, d.pid);
        if (known != nullptr && std::strcmp(known->family, family) == 0) { return true; }
    }
    return false;
}

std::string gateMakerAdvice(const char* family, const std::string& advice, const std::vector<UsbBusDevice>& bus, bool listedOtherwise) {
    if (advice.empty()) { return advice; }
    if (listedOtherwise || makerRadioOnUsb(family, bus)) { return advice; }
    return std::string();   // this PC has no radio from that maker on its USB: the advice is for somebody else
}

std::vector<UsbBusDevice> standInUsbBus(const std::string& text) {
    std::vector<UsbBusDevice> out;
    std::size_t at = 0;
    while (at <= text.size()) {
        std::size_t end = text.find(',', at);
        if (end == std::string::npos) { end = text.size(); }
        const std::string item = text.substr(at, end - at);
        at = end + 1;
        if (item.empty()) { continue; }
        unsigned vid = 0;
        unsigned pid = 0;
        int problem = -1;
        char* stop = nullptr;
        vid = static_cast<unsigned>(std::strtoul(item.c_str(), &stop, 16));
        if (stop == nullptr || *stop != ':') { continue; }
        pid = static_cast<unsigned>(std::strtoul(stop + 1, &stop, 16));
        if (stop != nullptr && *stop == ':') { problem = static_cast<int>(std::strtol(stop + 1, nullptr, 10)); }
        if (vid > 0xffffu || pid > 0xffffu) { continue; }
        UsbBusDevice d;
        d.vid = static_cast<std::uint16_t>(vid);
        d.pid = static_cast<std::uint16_t>(pid);
        d.problemCode = problem;
        out.push_back(d);
    }
    return out;
}

std::string vmwareHoldTitle() { return tr("A USB device is held by VMware"); }

std::string vmwareHoldExplanation(const std::string& savedRadio) {
    if (savedRadio.empty()) {
        return tr("A USB device on this computer is held by VMware, so no program can open it, and it may be your radio.");
    }
    return formatText(tr("A USB device on this computer is held by VMware, so no program can open it, and your saved radio %s may be the one."), savedRadio.c_str());
}

std::string vmwareHoldAdvice() {
    return tr("Close VMware, and if that is not enough stop the VMware USB Arbitration Service in Windows' Services list, then unplug the radio and plug it in again.");
}

std::string vmwareHoldNotice(const VmwareHold& hold, const std::string& savedRadio) {
    if (!hold.held()) { return std::string(); }
    return vmwareHoldExplanation(savedRadio) + " " + vmwareHoldAdvice();
}

std::string vmwareHoldLogText(const VmwareHold& hold) {
    if (!hold.held()) { return std::string(); }
    return "a USB device is held by VMware (VID_0E0F&PID_0001): it may be the radio; close VMware or stop its USB service, then unplug the radio and plug it in again";
}

// --- the probe thread -----------------------------------------------------------------

bool Probe::start(Collector collector) {
    if (state_ == State::Running || !collector) { return false; }
    auto shared = std::make_shared<Shared>();
    shared_ = shared;
    state_ = State::Running;
    startedAt_ = std::chrono::steady_clock::now();
    // DETACHED, and owning its own reference to the state it writes: a probe
    // wedged inside SetupAPI can outlive this object, the window and the
    // budget, and must find something to write to when it finally returns.
    std::thread([shared, collector = std::move(collector)]() {
        Inventory r;
        try {
            r = collector();
        } catch (const std::exception& e) {
            r = Inventory{};
            r.probed = true;  // it RAN, and could not read the bus: not "not probed here"
            r.note = std::string("the probe threw: ") + e.what();
        } catch (...) {
            r = Inventory{};
            r.probed = true;
            r.note = "the probe threw";
        }
        std::lock_guard<std::mutex> lk(shared->m);
        shared->result = std::move(r);
        shared->done = true;
    }).detach();
    return true;
}

bool Probe::poll() {
    if (state_ != State::Running) { return false; }
    {
        std::lock_guard<std::mutex> lk(shared_->m);
        if (shared_->done) {
            result_ = std::move(shared_->result);
            state_ = State::Done;
            ++finished_;
            shared_.reset();
            return true;
        }
    }
    if (std::chrono::steady_clock::now() - startedAt_ > budget_) {
        // Stop waiting; the thread keeps its own reference and is left to end
        // (or not) on its own.
        // Probed but unreadable: assess() says "could not read the USB
        // devices", which is what happened, and never raises the page.
        result_ = Inventory{};
        result_.probed = true;
        result_.note = "the probe did not finish in time";
        state_ = State::TimedOut;
        ++finished_;
        shared_.reset();
        return true;
    }
    return false;
}

// --- the synthetic machines --------------------------------------------------------------

namespace {

UsbNode node(std::uint16_t vid, std::uint16_t pid, const char* deviceId, int interfaceNumber,
             const char* service, const char* provider, const char* cls, unsigned problem) {
    UsbNode n;
    n.vid = vid;
    n.pid = pid;
    n.deviceId = deviceId;
    n.interfaceNumber = interfaceNumber;
    // The synthetic machines' instance ids follow Windows' shape: the parent's
    // for the device node, an &MI_nn form for an interface.
    if (interfaceNumber < 0) {
        n.instanceId = deviceId;
    } else {
        // "USB\VID_0BDA&PID_2838\FAKE0001" -> "USB\VID_0BDA&PID_2838&MI_00\8&FAKE&0&0000"
        const std::string d = deviceId;
        const std::size_t cut = d.rfind('\\');
        char mi[16];
        std::snprintf(mi, sizeof(mi), "&MI_%02X", interfaceNumber);
        n.instanceId = (cut == std::string::npos ? d + mi : d.substr(0, cut) + mi) +
                       "\\8&FAKE&0&000" + std::to_string(interfaceNumber);
    }
    n.isDeviceNode = interfaceNumber < 0;
    n.service = service;
    n.provider = provider;
    n.deviceClass = cls;
    n.problemCode = problem;
    return n;
}

// A composite RTL2832U dongle as Windows builds it: the device node under
// usbccgp, the SDR half as interface 0 and the remote-control half as
// interface 1 (which shows problem code 28 on a machine that is working
// perfectly - the bench RTL-SDR does exactly this).
void addRtl(Inventory& inv, const char* sdrService, const char* sdrProvider, unsigned sdrProblem) {
    const char* id = "USB\\VID_0BDA&PID_2838\\FAKE0001";
    inv.usb.push_back(node(0x0bda, 0x2838, id, -1, "usbccgp", "Microsoft", "USB", 0));
    inv.usb.push_back(node(0x0bda, 0x2838, id, 0, sdrService, sdrProvider,
                           sdrService[0] != '\0' ? "USBDevice" : "", sdrProblem));
    inv.usb.push_back(node(0x0bda, 0x2838, id, 1, "", "", "", 28));
}

}  // namespace

bool fakeInventory(const std::string& name, Inventory& out) {
    Inventory inv;
    inv.probed = true;
    inv.usbListed = true;
    inv.nativeChecked = true;
    inv.note = "FOXSDR_FAKE_RADIO_SETUP=" + name;
    if (name == "none") {
        // nothing on the bus
    } else if (name == "unreadable") {
        inv.usbListed = false;
    } else if (name == "rtl-dvbt") {
        addRtl(inv, "RTL2832UUSB", "Realtek", 0);
    } else if (name == "rtl-nodriver") {
        addRtl(inv, "", "", 28);
    } else if (name == "rtl-winusb") {
        addRtl(inv, "WinUSB", "libwdi", 0);
    } else if (name == "rtl-winusb-listed") {
        addRtl(inv, "WinUSB", "libwdi", 0);
        inv.visible.push_back(kFamilyRtl);
        inv.visibleCount = 1;
    } else if (name == "vmware-held") {
        // Lane VM1: VMware's USB arbitration claimed the radio at plug-in; Windows lists "VMware USB Device" (problem 10) and nothing with the radio's own id.
        inv.vmware = vmwareHoldFrom({UsbBusDevice{kVmwareUsbVid, kVmwareUsbPid, 10}});
    } else if (name == "vmware-held-rtl-ok") {
        // ...and a radio that works beside it: the notice is still true (some device is held), the page does not raise itself for it.
        addRtl(inv, "WinUSB", "libwdi", 0);
        inv.visible.push_back(kFamilyRtl);
        inv.visibleCount = 1;
        inv.vmware = vmwareHoldFrom({UsbBusDevice{kVmwareUsbVid, kVmwareUsbPid, 10}});
    } else if (name == "rsp-noapi" || name == "rsp-ok" || name == "rsp-stopped") {
        inv.usb.push_back(node(0x1df7, 0x3030, "USB\\VID_1DF7&PID_3030\\FAKE0002", -1, "WinUSB",
                               "SDRplay", "USBDevice", 0));
        if (name == "rsp-ok") {
            inv.sdrplay.dllFound = true;
            inv.sdrplay.servicePresent = true;
            inv.sdrplay.serviceRunning = true;
            inv.sdrplay.serviceState = "running, auto start";
        } else if (name == "rsp-stopped") {
            inv.sdrplay.dllFound = true;
            inv.sdrplay.servicePresent = true;
            inv.sdrplay.serviceState = "stopped, auto start";
        } else {
            inv.sdrplay.serviceState = "not installed";
        }
    } else if (name == "usrp-nouhd" || name == "usrp-ok" || name == "usrp-unlisted" ||
               name == "usrp-noimages") {
        inv.usb.push_back(node(0x2500, 0x0020, "USB\\VID_2500&PID_0020\\FAKE0003", -1, "WinUSB",
                               "Ettus Research", "USRPs", 0));
        inv.uhdRuntime = (name != "usrp-nouhd");
        inv.soapyChecked = (name != "usrp-nouhd");
        // The radioconda machine: driver and runtime in place, images absent,
        // so the scan ran and listed nothing (2026-10-21).
        inv.uhdImagesMissing = (name == "usrp-noimages");
        if (name == "usrp-ok") {
            inv.visible.push_back(kFamilyUsrp);
            inv.visibleCount = 1;
        }
    } else {
        return false;
    }
    out = std::move(inv);
    return true;
}

// --- reading this machine ------------------------------------------------------------------

#if defined(_WIN32)

namespace {

std::string narrow(const wchar_t* w) {
    if (w == nullptr || *w == L'\0') { return std::string(); }
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) { return std::string(); }
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) { return std::wstring(); }
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 1) { return std::wstring(); }
    std::wstring out(static_cast<std::size_t>(n - 1), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), n);
    return out;
}

// One string property, or the first string of a list; "" when absent. Property
// reads, never an open (usb/usb_device.hpp, rule 1).
std::wstring stringProperty(HDEVINFO set, SP_DEVINFO_DATA& info, const DEVPROPKEY& key) {
    DEVPROPTYPE type = 0;
    DWORD needed = 0;
    ::SetupDiGetDevicePropertyW(set, &info, &key, &type, nullptr, 0, &needed, 0);
    if (needed == 0) { return std::wstring(); }
    std::vector<BYTE> buf(needed + sizeof(wchar_t), 0);
    if (::SetupDiGetDevicePropertyW(set, &info, &key, &type, buf.data(), needed, &needed, 0) ==
        FALSE) {
        return std::wstring();
    }
    return std::wstring(reinterpret_cast<const wchar_t*>(buf.data()));
}

unsigned uintProperty(HDEVINFO set, SP_DEVINFO_DATA& info, const DEVPROPKEY& key) {
    DEVPROPTYPE type = 0;
    DWORD value = 0;
    DWORD needed = 0;
    if (::SetupDiGetDevicePropertyW(set, &info, &key, &type, reinterpret_cast<PBYTE>(&value),
                                    sizeof(value), &needed, 0) == FALSE ||
        type != DEVPROP_TYPE_UINT32) {
        return 0;
    }
    return static_cast<unsigned>(value);
}

std::wstring instanceIdOf(DEVINST inst) {
    wchar_t buf[MAX_DEVICE_ID_LEN + 1] = {0};
    if (::CM_Get_Device_IDW(inst, buf, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) {
        return std::wstring();
    }
    return std::wstring(buf);
}

// The hardware ids are a multi-string: the first one carries the VID and PID.
std::string firstHardwareId(HDEVINFO set, SP_DEVINFO_DATA& info) {
    return narrow(stringProperty(set, info, DEVPKEY_Device_HardwareIds).c_str());
}

bool fileExists(const std::wstring& path) {
    const DWORD a = ::GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::string env(const char* name) {
    char buf[1024];
    const DWORD n = ::GetEnvironmentVariableA(name, buf, sizeof(buf));
    return (n > 0 && n < sizeof(buf)) ? std::string(buf, n) : std::string();
}

// "C:\Program Files" + "\\" + tail, tolerating a trailing separator.
std::string joined(std::string a, const std::string& b) {
    if (!a.empty() && a.back() != '\\' && a.back() != '/') { a += '\\'; }
    return a + b;
}

bool findUhdRuntime() {
    wchar_t found[MAX_PATH];
    if (::SearchPathW(nullptr, L"uhd.dll", nullptr, MAX_PATH, found, nullptr) > 0) { return true; }
    const std::string pf = env("ProgramFiles");
    if (!pf.empty() && fileExists(widen(joined(joined(joined(pf, "UHD"), "bin"), "uhd.dll")))) {
        return true;
    }
    // The vendor installs the SoapySDR scan already knows about: PothosSDR and
    // radioconda carry uhd.dll beside their other libraries.
    const auto getenvFn = [](const char* n) { return env(n); };
    for (const auto& [name, root] : cascade::source::candidateVendorRoots(getenvFn)) {
        (void)name;
        if (fileExists(widen(joined(joined(root, "bin"), "uhd.dll")))) { return true; }
    }
    return false;
}

SdrPlayApi probeSdrPlay() {
    SdrPlayApi api;
    // The path the driver itself tries first (source/sdrplay_source.cpp), under
    // both spellings of Program Files so a 32-bit process is not blind to it.
    for (const char* var : {"ProgramFiles", "ProgramW6432"}) {
        const std::string pf = env(var);
        if (pf.empty()) { continue; }
        if (fileExists(widen(joined(joined(joined(joined(pf, "SDRplay"), "API"), "x64"),
                                    "sdrplay_api.dll")))) {
            api.dllFound = true;
        }
    }
    const cascade::source::SdrPlayServiceStatus s = cascade::source::querySdrPlayService();
    api.servicePresent = cascade::source::sdrPlayServiceFound(s);
    api.serviceRunning = (s.state == cascade::source::SdrPlayServiceState::Running);
    api.serviceState = cascade::source::sdrPlayServiceSummary(s);
    return api;
}

// Device Manager's problem code of one devnode (0 = working, 10 = "cannot start"), -1 when Windows will not say.
int problemOf(DEVINST inst) {
    ULONG status = 0;
    ULONG problem = 0;
    return ::CM_Get_DevNode_Status(&status, &problem, inst, 0) == CR_SUCCESS ? static_cast<int>(problem) : -1;
}

}  // namespace

std::vector<UsbBusDevice> readUsbBus() {
    const std::string standIn = env("FOXSDR_FAKE_USB_BUS");   // a bounded run's synthetic bus (the header)
    if (!standIn.empty()) { return standInUsbBus(standIn); }
    std::vector<UsbBusDevice> out;
    if (cascade::usb::testUsb() != cascade::usb::TestUsb::Real) { return out; }
    const HDEVINFO set = ::SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) { return out; }
    SP_DEVINFO_DATA info{};
    info.cbSize = sizeof(info);
    for (DWORD i = 0; ::SetupDiEnumDeviceInfo(set, i, &info) != FALSE; ++i) {
        cascade::usb::UsbId id{0, 0};
        if (!cascade::usb::usbIdFromHardwareId(firstHardwareId(set, info), id)) { continue; }
        out.push_back({id.vid, id.pid, problemOf(info.DevInst)});
    }
    ::SetupDiDestroyDeviceInfoList(set);
    return out;
}

Inventory collectInventory() {
    usb::noteUsbListing();   // the listing clock: the RTL-SDR reader's "stream stopped" line says how long before the drop the last scan was
    Inventory inv;
    inv.probed = true;
    if (cascade::usb::testUsb() != cascade::usb::TestUsb::Real) {   // a test or a drive: an empty bus, nothing of this PC read
        inv.usbListed = true;
        return inv;
    }

    // THE BUS WALK: every present devnode under the USB enumerator, kept only
    // when its VID/PID is a known radio's. Properties only; nothing is opened.
    std::vector<UsbBusDevice> vmwareBus;
    const HDEVINFO set =
        ::SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) {
        inv.usbListed = false;
        inv.note = "SetupDiGetClassDevs failed";
    } else {
        inv.usbListed = true;
        SP_DEVINFO_DATA info{};
        info.cbSize = sizeof(info);
        for (DWORD i = 0; ::SetupDiEnumDeviceInfo(set, i, &info) != FALSE; ++i) {
            cascade::usb::UsbId id{0, 0};
            if (!cascade::usb::usbIdFromHardwareId(firstHardwareId(set, info), id)) { continue; }
            // VMware's placeholder (lane VM1): noted in this same walk, and never a node of a radio.
            if (id.vid == kVmwareUsbVid && id.pid == kVmwareUsbPid) {
                vmwareBus.push_back({id.vid, id.pid, problemOf(info.DevInst)});
                continue;
            }
            if (!busNodeWanted(id.vid, id.pid)) { continue; }

            BusDevnode d;
            d.vid = id.vid;
            d.pid = id.pid;
            const std::wstring instance = instanceIdOf(info.DevInst);
            d.instanceId = narrow(instance.c_str());
            DEVINST parent = 0;
            if (instance.find(L"&MI_") != std::wstring::npos && ::CM_Get_Parent(&parent, info.DevInst, 0) == CR_SUCCESS) {
                d.parentInstanceId = narrow(instanceIdOf(parent).c_str());
            }
            d.service = narrow(stringProperty(set, info, DEVPKEY_Device_Service).c_str());
            d.provider = narrow(stringProperty(set, info, DEVPKEY_Device_DriverProvider).c_str());
            d.deviceClass = narrow(stringProperty(set, info, DEVPKEY_Device_Class).c_str());
            d.description = narrow(stringProperty(set, info, DEVPKEY_Device_BusReportedDeviceDesc).c_str());
            d.problemCode = uintProperty(set, info, DEVPKEY_Device_ProblemCode);
            UsbNode n;
            if (busNodeFrom(d, n)) { inv.usb.push_back(std::move(n)); }
        }
        ::SetupDiDestroyDeviceInfoList(set);
    }
    {
        const std::string standIn = env("FOXSDR_FAKE_USB_BUS");
        inv.vmware = vmwareHoldFrom(standIn.empty() ? vmwareBus : standInUsbBus(standIn));
    }

    inv.sdrplay = probeSdrPlay();
    inv.uhdRuntime = findUhdRuntime();

    // THE APPLICATION'S OWN ENUMERATION of the four radios it drives through
    // its own USB transport: the very functions the Source list calls, run here
    // on the worker so the answer does not depend on the Source list having
    // been opened. They read the same properties and open nothing.
    const auto note = [&inv](const char* family, std::size_t n) {
        if (n == 0) { return; }
        inv.visible.push_back(family);
        inv.visibleCount += static_cast<int>(n);
    };
    note(kFamilyRtl, cascade::source::enumerateRtlSdr().size());
    note(kFamilyHackRf, cascade::source::enumerateHackRf().size());
    note(kFamilyAirspy, cascade::source::enumerateAirspy().size());
    note(kFamilyAirspyHf, cascade::source::enumerateAirspyHf().size());
    inv.nativeChecked = true;
    return inv;
}

#else  // !_WIN32

// The check is absent off Windows (no SetupAPI; usbfs says what is wrong at open time): an empty bus.
std::vector<UsbBusDevice> readUsbBus() { return {}; }

Inventory collectInventory() {
    // NOT PROBED, and said so. The Linux failure that matters here - a device
    // node the user may not read, which the udev rule in installer/linux/
    // grants - is a permissions question usbfs answers at open time, and a
    // rules-file check would be a guess about where a distribution put the
    // file. The page is never raised on this evidence.
    Inventory inv;
    inv.probed = false;
    inv.note = "not probed on this platform";
    return inv;
}

#endif  // _WIN32

// wire-b begin: guidance for radios the USB check has no entry for (radio_setup.hpp DriverGuidance)
const DriverGuidance* guidanceForDriver(const std::string& driverKey) {
    static const DriverGuidance kBladeRf{
        "bladerf", "BladeRF", "SoapyBladeRF",
        "Install Nuand's bladeRF driver and the SoapySDR module for it (SoapyBladeRF), for example through PothosSDR or radioconda, then unplug "
        "the radio and plug it back in."};
    static const DriverGuidance kPluto{
        "pluto", "ADALM-Pluto", "SoapyPlutoSDR",
        "FoxSDR talks to the Pluto directly over its network address; no driver is needed. To use SoapySDR instead, install the SoapyPlutoSDR "
        "module."};
    // ELAD (screen lane S5b, G1-07c): reached through the separate SoapyELAD module the person installs; FoxSDR has no bridge of its own and includes, downloads and reads nothing of it.
    static const DriverGuidance kElad{
        "elad", "ELAD", "SoapyELAD",
        "ELAD radios are used through a SoapySDR module for them (SoapyELAD). It is separate software under the GPL that FoxSDR does not include and does not download. Install the SoapySDR module for it, "
        "for example through PothosSDR or radioconda (that those carry it: unverified), then unplug the radio and plug it back in; FoxSDR lists it by the name the module gives it."};
    static const DriverGuidance kAntSdr{
        "antsdr", "AntSDR", "",
        "Give FoxSDR the AntSDR's network address (the factory address is 192.168.1.10) in the ADALM-Pluto source."};
    const std::string k = lowerAscii(driverKey);
    if (k == "bladerf") { return &kBladeRf; }
    if (k == "pluto" || k == "plutosdr" || k == "adalm-pluto") { return &kPluto; }
    if (k == "antsdr") { return &kAntSdr; }
    if (k == "elad") { return &kElad; }
    return nullptr;
}
// wire-b end

// --- what a check found, said to the owner (mustfix-b, C3) -----------------------------------------------------------------------------------------------

std::vector<std::pair<std::string, std::string>> countsFor(const Findings& f) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const Finding& x : f.items) {
        if (!x.maybe) { out.emplace_back(kindName(x.kind), x.family); }
    }
    // a guess alone counts as what the check counted before it could guess: no radio on the ports
    if (out.empty() && !f.items.empty()) { out.emplace_back(kindName(Kind::NoDevice), std::string()); }
    return out;
}

void noteFindings(const Findings& f) {
    try {
        static std::mutex mu;
        static std::set<std::string>* const said = new std::set<std::string>();   // never destroyed: the probe's worker can outlive main (see knownDevices)
        // the anonymous count (a fixed word for the kind, one for the family), once a session each in the ledger
        for (const auto& [kind, family] : countsFor(f)) { cascade::core::health::noteSetupFinding(kind, family); }
        for (const Finding& x : f.items) {
            if (x.maybe || x.kind == Kind::Usable || (x.vid == 0 && x.pid == 0)) { continue; }   // a guess is filed nowhere   // a usable radio is the scan's to report; NoDevice and NotChecked name no radio
            char usb[16];
            std::snprintf(usb, sizeof(usb), "%04x:%04x", static_cast<unsigned>(x.vid), static_cast<unsigned>(x.pid));
            const std::string once = std::string(usb) + "|" + kindName(x.kind);
            {
                std::lock_guard<std::mutex> lk(mu);
                if (!said->insert(once).second) { continue; }
            }
            // the family names the driver key (rtlsdr, airspy, airspyhf, hackrf, sdrplay, hydrasdr, aor, mirisdr; usrp, lime and icr8600 have no word of their own: other)
            cascade::core::radioreport::noteFound(x.family, std::string(), x.deviceName, kindName(x.kind), "first-run-check", usb);
        }
    } catch (...) {
        // a report must never take the check down
    }
}

}  // namespace cascade::core::radiosetup
