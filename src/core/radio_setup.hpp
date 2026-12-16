// radio_setup.hpp - the FIRST-RUN RADIO SETUP check: what is plugged in, what is
// installed for it, and the one thing to install when the two do not add up.
//
// WHY THIS EXISTS (2026-10-06). The usage report says 578 of 813 installs this
// month reported NO radio at all. Nobody can tell from a count how many of them
// own a radio, but the ways to own one and not see it are few and each has one
// fix: an RTL-SDR still wearing the DVB-T television driver Windows gives it
// (invisible to every SDR program until Zadig binds WinUSB to it), an SDRplay
// RSP with no SDRplay API service behind it (an RSP cannot even be LISTED
// without that service), a USRP with no UHD, or no radio at all. Until now the
// Source section printed one of those answers only once somebody opened the
// Source list, and a person who has never opened it saw a receiver on the signal
// generator and nothing else. This is the page that says it on the way in.
//
// THREE LAYERS, so each can be proven without the others:
//
//   Inventory      plain data: what the probes saw. Filled by collectInventory()
//                  (Windows: SetupAPI + the Service Control Manager + the file
//                  system; elsewhere "not probed"), by the application for the
//                  half only it knows (which radios ITS OWN enumeration listed),
//                  or by a test, by hand.
//   assess()       PURE: Inventory in, Findings out. No Windows, no thread, no
//                  clock, no file. tests/test_radio_setup.cpp feeds it the
//                  shapes a real machine produces.
//   Probe          the thread: collectInventory() runs on a worker of its own
//                  with a time budget, so a SetupAPI call that never returns
//                  costs a page that says "could not check" and never a frozen
//                  window. The GUI polls it once a frame.
//
// NOTHING IS OPENED. The Windows probe reads device properties - the same
// rule-1 reads the native drivers' own enumeration makes (usb/usb_device.hpp) -
// asks the Service Control Manager for the SDRplay service's state (read-only,
// source/sdrplay_service.hpp) and looks for two DLLs on disk. No radio is opened
// and no transfer is sent, so the check is as safe with a radio streaming as
// without one. NOTHING OF THE INVENTORY IS SENT ANYWHERE either: it stays on this
// machine and reaches only the page and the diagnostics log. What IS counted
// anonymously (0.99.107, core/health_events.hpp, PRIVACY.md "Setup kinds") is each
// finding's kind and family as two fixed words - no device name, driver name, id or
// serial.
//
// THE DRIVER A FINDING NAMES IS THE ONE WINDOWS REPORTS, not a guess from the
// id: an RTL-SDR on "RTL2832UUSB (Realtek)" is named so, and one with no driver
// at all (problem code 28) says that instead.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_RADIO_SETUP_HPP
#define CASCADE_CORE_RADIO_SETUP_HPP

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace cascade::core::radiosetup {

// --- the families --------------------------------------------------------------
//
// A FAMILY is the unit the application's own enumeration reports in and the unit
// whose install instruction differs, so every table below speaks in them. The
// spellings are the native driver keys where one exists (device_source.hpp's
// NativeDeviceInfo::driver), so the application maps its lists with no table of
// its own.
inline constexpr const char* kFamilyRtl = "rtlsdr";
inline constexpr const char* kFamilyAirspy = "airspy";
inline constexpr const char* kFamilyAirspyHf = "airspyhf";
inline constexpr const char* kFamilyHackRf = "hackrf";
inline constexpr const char* kFamilySdrPlay = "sdrplay";
inline constexpr const char* kFamilyUsrp = "usrp";
inline constexpr const char* kFamilyLime = "lime";
inline constexpr const char* kFamilyRx888 = "rx888";   // a guess only (Finding::maybe): the RX888's ids are Cypress FX3's own
// THE FAMILIES OF THE OTHER NATIVE DRIVERS (mustfix-b, C3): each one's USB ids are read from the driver's own match table (hydraSdrUsbIds, aorUsbIds,
// icr8600UsbIds, msi2500::usbIds), never from memory, so a radio the application can drive and Windows cannot give a usable driver is seen too. The RX888 is NOT here: its
// two ids (04b4:00f1, 04b4:00f3) are Cypress FX3's own, which every FX3 board shares, so an id alone cannot say "RX888" (tests/test_radio_setup.cpp holds that decision).
inline constexpr const char* kFamilyHydra = "hydrasdr";
inline constexpr const char* kFamilyAor = "aor";
inline constexpr const char* kFamilyIcr8600 = "icr8600";
inline constexpr const char* kFamilyMirics = "mirisdr";

// The family a driver key belongs to, or "" when it is none of the above. Takes
// the native driver keys and the SoapySDR "driver=" values alike ("uhd" is the
// USRP's, "lime" the LimeSDR's; the Mirics and SDRplay modules are one family
// because an RSP is reached through the SDRplay API whichever module lists it).
// Case-insensitive.
std::string familyForDriver(const std::string& driverKey);

// --- the known radios ---------------------------------------------------------

struct KnownDevice {
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    const char* family = "";
    const char* name = "";  // "RTL-SDR (RTL2832U)": a product name, never translated
};

// Every USB id the check recognises. The ids are taken from the vendors' own
// published tables (udev rules and sources, checked 2026-10-06), not from
// memory: the list and where each was read are in radio_setup.cpp.
const std::vector<KnownDevice>& knownDevices();
const KnownDevice* findKnownDevice(std::uint16_t vid, std::uint16_t pid);
// Whether the bus walk keeps a devnode of this id (collectInventory).
bool busNodeWanted(std::uint16_t vid, std::uint16_t pid);

// --- the inventory ---------------------------------------------------------------

// One devnode as the bus walk read it. A composite dongle (every RTL-SDR) is
// several of these sharing a deviceId: the device node itself, which runs
// usbccgp, and interface children (MI_00, MI_01), one of which Zadig binds.
struct UsbNode {
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    // The instance id of the USB DEVICE node this devnode belongs to - the
    // devnode itself, or its parent for an interface child. What makes "one
    // radio" decidable out of several devnodes.
    std::string deviceId;
    // THIS devnode's own instance id ("USB\VID_0BDA&PID_2838&MI_00\7&38A1...").
    // Used only to aim the one-click driver install (core/winusb_install.hpp) at
    // the right interface; never written to the log or any report.
    std::string instanceId;
    bool isDeviceNode = false;
    // The composite interface number ("&MI_00" in the instance id), -1 for the
    // device node itself. (Not "interface": Windows' headers #define that.)
    int interfaceNumber = -1;
    std::string service;      // the driver service bound to THIS devnode, "" = none
    std::string provider;     // the INF's provider: "libwdi", "Realtek", "Ettus Research"
    std::string deviceClass;  // "USBDevice", "USRPs", "USB"
    std::string description;  // what the bus calls it, "" when it says nothing
    unsigned problemCode = 0; // Device Manager's problem code; 0 = none, 28 = no driver
};

// One present devnode as Windows lists it: what the bus walk reads before it is a node.
struct BusDevnode {
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    std::string instanceId;
    std::string parentInstanceId;   // read for an interface child only
    std::string service;
    std::string provider;
    std::string deviceClass;
    std::string description;
    unsigned problemCode = 0;
};

// The walk's own step: false when the id is not one the check looks at; otherwise the node, its interface number and its device read from the instance ids.
bool busNodeFrom(const BusDevnode& d, UsbNode& out);

struct SdrPlayApi {
    bool dllFound = false;       // sdrplay_api.dll under Program Files\SDRplay\API\x64
    bool servicePresent = false; // the Windows service is installed
    bool serviceRunning = false;
    std::string serviceState;    // the log's words: "running, auto start", "not installed"
};

// --- a USB device VMware holds (0.99.120, lane VM1) ---------------------------------------------------------------------------------------------
//
// THE FAULT, seen on one PC twice (22 Nov and 9 Dec 2026): the VMware Workstation USB arbitration service (VMUSBArbService), with no virtual machine running, claims a
// radio at plug-in. Windows then lists the port as "VMware USB Device" (instance id USB\VID_0E0F&PID_0001\..., status Error, problem code 10), nothing with the
// radio's own vendor id is present, and every program - this one included - sees no radio and has no word for why. A placeholder cannot say WHICH device it holds,
// so the notice never names a model unless the saved radio is missing at the same time.
//
// WHAT THIS IS NOT: it is no finding of assess() (the kinds are counted anonymously and filed as radio_found events: core/health_events.hpp), no usage record, no radio
// report and no problem report. It reaches the screen and the diagnostics log of this machine and nothing else.
inline constexpr std::uint16_t kVmwareUsbVid = 0x0e0f;
inline constexpr std::uint16_t kVmwareUsbPid = 0x0001;

// One present devnode of the USB bus, as little as this check needs. `problemCode` is Device Manager's (0 = working, 10 = "cannot start"), -1 when it could not be read.
struct UsbBusDevice {
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    int problemCode = -1;
};

struct VmwareHold {
    // How many present devnodes carry the placeholder id with a not-OK status (or a status that could not be read).
    int devices = 0;
    bool held() const { return devices > 0; }
};

// PURE: the placeholder id, present, and not working. A placeholder whose status reads 0 is a device VMware has handed to a running virtual machine on purpose: no notice.
VmwareHold vmwareHoldFrom(const std::vector<UsbBusDevice>& bus);

// THE BUS READ, injectable: a reader returns the present devnodes. The default is readUsbBus(). Never throws (a reader that throws counts as an empty bus).
using UsbBusReader = std::function<std::vector<UsbBusDevice>()>;
VmwareHold checkVmwareHold(const UsbBusReader& reader = UsbBusReader());

// Windows: every present devnode under the USB enumerator, by the SetupAPI property reads the radio check makes (nothing is opened, nothing is sent). Elsewhere: empty.
// FOXSDR_FAKE_USB_BUS (a bounded run, never set in the product) replaces it with "vvvv:pppp:problem,..." (hex, hex, decimal; the problem may be left out): the bus is not read.
std::vector<UsbBusDevice> readUsbBus();
std::vector<UsbBusDevice> standInUsbBus(const std::string& text);   // the parser of that variable; pure

// THE SENTENCES (already translated). `savedRadio` is the label of a saved radio that did not open ("" when none is missing): then, and only then, the radio is named.
// notice = explanation + " " + advice, for a place with room for one paragraph (the Source section); the setup page shows the three parts on their own lines.
std::string vmwareHoldTitle();
std::string vmwareHoldExplanation(const std::string& savedRadio);
std::string vmwareHoldAdvice();
std::string vmwareHoldNotice(const VmwareHold& hold, const std::string& savedRadio);   // "" when nothing is held
// The diagnostics log's line, English, once per scan: "source: " or "radio setup: " in front is the caller's.
std::string vmwareHoldLogText(const VmwareHold& hold);

// --- a maker's advice is for the owner of that maker's radio (0.99.121, lane RK1) -------------------------------------------------------------------
//
// THE FAULT (FR1, 10 Dec 2026): a new profile whose owner had only an RTL-SDR (and a B200) was shown "SDRplay API - sdrplay_api.dll not found" in the Source panel. Nothing in
// the radio check said it: the engine composed the SDRplay API's advice (Engine::scanNative, sdrPlaySourceAdvice) whenever the API listed no RSP, which is true on every
// computer without an RSP, so every person without the SDRplay software was told to install it. An RSP cannot be LISTED without the API, so "no row" cannot tell "no RSP" from "an RSP
// the API cannot see"; the USB bus can. The rule, here and pure: a maker's advice is shown only when that maker's radio is on USB (or the program's own lists already hold one of
// that maker's rows, which says the radio is there whatever the bus says).
//
// `family` is a family word above; `bus` the present devnodes (readUsbBus). True when any devnode carries a USB id of that family in the known-radio table.
bool makerRadioOnUsb(const char* family, const std::vector<UsbBusDevice>& bus);
// `advice` as it is, or "" when that maker's radio is neither on the bus nor listed (`listedOtherwise`: the program's own enumeration listed a row of the family, or one was
// claimed and is hidden). Never makes an empty advice non-empty.
std::string gateMakerAdvice(const char* family, const std::string& advice, const std::vector<UsbBusDevice>& bus, bool listedOtherwise);

struct Inventory {
    // False: nothing was probed (not Windows, or the probe could not run). The
    // findings say so and the page is never raised for it.
    bool probed = false;
    // False: the bus listing itself failed, so an empty `usb` means UNKNOWN.
    bool usbListed = false;
    // Why it was not probed, for the log and the page ("not probed on this platform").
    std::string note;
    // Every devnode of every KNOWN radio that is on the bus (never other
    // people's devices: the check has no use for them, and the log should not
    // carry them).
    std::vector<UsbNode> usb;
    SdrPlayApi sdrplay;
    // uhd.dll was found on PATH or in a vendor install - the half of UHD that
    // is software. The USB driver half is read off the radio's own devnode.
    bool uhdRuntime = false;

    // WHAT THE APPLICATION'S OWN ENUMERATION LISTED, as families, and how many
    // radios it listed in all (a radio of no known family still counts: a
    // network radio is a radio, and the page must not tell its owner there is
    // none). Native families are checked by the probe itself; the SoapySDR
    // families are checked only after the application has run its Soapy scan,
    // which it does lazily on purpose (soapy_enum_proc.hpp) - so a USRP is not
    // declared invisible by a scan that never ran.
    std::vector<std::string> visible;
    int visibleCount = 0;
    bool nativeChecked = false;
    bool soapyChecked = false;
    // THE SCAN'S OWN REASON FOR AN EMPTY USRP ANSWER (2026-10-21): UHD warned
    // "Could not find path for image ... <no images directory located>" during
    // the application's Soapy scan (EnumResult::uhdImagesMissing - radioconda
    // installs SoapyUHD and uhd.dll but no firmware images, so the scan lists
    // nothing while the radio is healthy on the bus). Filled by the
    // application beside soapyChecked; judged only when soapyChecked is true.
    bool uhdImagesMissing = false;

    // A USB DEVICE VMWARE HOLDS (0.99.120, lane VM1; see VmwareHold below): read by the same bus walk. Kept OUT of `usb` and out of the findings' items on purpose: it is
    // not a radio the table knows, it is a notice, and nothing counted or sent reads it.
    VmwareHold vmware;
};

// --- the findings -----------------------------------------------------------------

enum class Kind {
    Usable,         // right driver, vendor software present, and listed (or not checkable yet)
    WrongDriver,    // on the bus, bound to the wrong driver or to none
    VendorMissing,  // on the bus, but the vendor API or service it needs is not there
    NotVisible,     // set up correctly, but the application's own scan did not list it
    NoDevice,       // no known radio on the bus
    NotChecked      // the bus could not be read, or this platform is not probed
};

const char* kindName(Kind k);  // "usable", "wrong-driver", ... for the log and the census

struct Finding {
    Kind kind = Kind::Usable;
    std::string family;      // "" for NoDevice and NotChecked
    std::string deviceName;  // "RTL-SDR (RTL2832U)"
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    // WHAT IS INSTALLED, as the log and a bug report want it: "RTL2832UUSB
    // (Realtek)", "no driver (problem code 28)". English, never translated.
    std::string installed;
    // The four things the page shows, already translated (tr()). Never empty:
    // a finding with nothing to install says so, and every finding has a link.
    std::string title;
    std::string explanation;
    std::string install;
    std::string url;
    // THE ONE-CLICK INSTALL (0.99.88): the instance id of the interface FoxSDR
    // can bind WinUSB to itself - set only for an RTL-SDR on the wrong driver
    // or none, and only when its interface 0 was on the bus. Empty: the page
    // offers the Zadig instructions alone. Never logged.
    std::string installTarget;
    // 0.99.121 (lane RK1): the maker's software is INSTALLED and its service is stopped (SDRplay API Service). The setup's radio check offers no download page for this
    // one: the person is told to start the service, and the check watches for it to run. False for every other finding.
    bool serviceStopped = false;
    // 0.99.122: A GUESS, SHOWN AND NEVER COUNTED OR REPORTED: a bare Cypress FX3 id without the WinUSB driver, which may be an RX888.
    bool maybe = false;
    // 0.99.122: WHAT THE PERSON READS: a known product's own name ("RTL-SDR Blog V4L (RTL2832U)"), with " 1", " 2" where two rows would read the same. Never sent:
    // deviceName above stays the model's name, and is what is compared, logged and reported. Empty in a finding built by hand: use shownNameOf().
    std::string shownName;
    // Which device this is from one check to the next (the device node's instance id). Never shown, logged or sent.
    std::string unit;
};

inline const std::string& shownNameOf(const Finding& f) { return f.shownName.empty() ? f.deviceName : f.shownName; }

struct Findings {
    std::vector<Finding> items;
    bool anyUsable = false;
    // An FX3 id (Finding::maybe) is on WinUSB: a guess that has gone is then ready, not unplugged.
    bool fx3Bound = false;
    // THE PAGE'S TRIGGER. True when the application's own enumeration listed no
    // radio, none of the findings is usable, and the probe actually ran: the one
    // condition under which the page opens by itself.
    bool showPage = false;
    // A USB DEVICE VMWARE HOLDS, copied from the inventory (0.99.120, VmwareHold above): a notice for the page and the log, NOT an item - noteFindings() counts the items.
    VmwareHold vmware;
};

// NOT ONE RADIO ON THE USB PORTS (0.99.122): the one finding is "no device" and VMware holds none. A radio that is there and cannot be used is never this.
inline bool noRadioOnUsb(const Findings& f) { return f.items.size() == 1 && f.items.front().kind == Kind::NoDevice && !f.vmware.held(); }

// THE DECISION. Pure. One finding per physical radio found on the bus, or one
// NoDevice finding when there is none.
Findings assess(const Inventory& inv);

// WHAT A CHECK FOUND, SAID TO THE OWNER (mustfix-b, C3). Counts each finding anonymously (the setup.<kind>.<family> token, once a session each, as the Classic window
// always did) and files every radio that is PRESENT WITH NO USABLE DRIVER (wrong driver, vendor software missing, not listed by the application) as a radio_found event
// with source first-run-check: the model from the USB identifier's product name, the identifier itself (vvvv:pppp), the binding word, and NO serial (the bus walk does not
// read one, and a made-up one would split a radio from the one the scan reports). A radio that is usable, and a finding about no radio, are not filed (the scan reports
// the usable ones with their own identity). Each distinct (identifier, binding) goes once per session. Safe to call every frame; never throws.
void noteFindings(const Findings& f);

// The (kind word, family) pairs noteFindings() counts: every finding but a guess (Finding::maybe); a guess standing alone counts as "no-device", as before it was named.
std::vector<std::pair<std::string, std::string>> countsFor(const Findings& f);

// THE LINES FOR THE DIAGNOSTICS LOG, each a whole fact and each short enough
// for the log's 191-byte line (a longer one is cut where it stands, and the
// first version of this - everything on one line - lost its findings off the
// end): what the bus and the application's lists held, what is installed, one
// line per finding ("rtlsdr RTL-SDR (RTL2832U) wrong-driver [RTL2832UUSB
// (Realtek)]"), and whether the page is wanted. No serial numbers, no paths, no
// instance ids. Every line starts "radio setup: ".
std::vector<std::string> summaryLines(const Inventory& inv, const Findings& f);

// --- the re-check (FI8) ------------------------------------------------------------
//
// WHETHER IT WORKED, SAID PLAINLY. `before` is what the page showed when the person pressed CHECK AGAIN or INSTALL DRIVER, `now` what it shows after the check that
// followed. One sentence for each radio that needed something (ready / still not ready / no longer plugged in), for a machine that had no radio, and for a check
// that could not read the bus; never empty. Already translated (tr()). Pure.
std::vector<std::string> recheckSentences(const Findings& before, const Findings& now);

// WHEN TO SAY IT: nothing until a check that started after the press has finished (a Probe counts its finished runs), so the answer already on the screen is never
// presented as the new one. clear() when nothing was changed (a declined Windows prompt says so itself).
class Recheck {
public:
    void begin(const Findings& shown, unsigned probesFinished) {
        before_ = shown;
        after_ = probesFinished;
        on_ = true;
    }
    void clear() { on_ = false; }
    std::vector<std::string> sentences(const Findings& now, unsigned probesFinished) const {
        if (!on_ || probesFinished <= after_) { return {}; }
        return recheckSentences(before_, now);
    }

private:
    Findings before_;
    unsigned after_ = 0;
    bool on_ = false;
};

// --- the probe -----------------------------------------------------------------------

// Reads this machine. Windows: the bus walk, the SDRplay and UHD checks and the
// application's native enumeration of the four USB-only families. Anywhere else:
// an Inventory with probed == false and a note saying so. Blocks for as long as
// Windows takes - call it from a worker (Probe does).
Inventory collectInventory();

// FOXSDR_FAKE_RADIO_SETUP: a synthetic inventory for a bounded run, so the page
// can be made to appear with a chosen finding on a machine with no radio (and
// not appear on one with several). Names, each a whole machine: "none",
// "unreadable", "rtl-dvbt", "rtl-nodriver", "rtl-winusb", "rtl-winusb-listed",
// "rsp-noapi", "rsp-ok", "usrp-nouhd", "usrp-ok", "usrp-unlisted",
// "usrp-noimages", "vmware-held", "vmware-held-rtl-ok". Returns false for any other text and leaves `out` alone.
bool fakeInventory(const std::string& name, Inventory& out);

// How long the application waits for a probe before it stops waiting. A healthy
// bus walk takes tens of milliseconds; thirty seconds is a wedged SetupAPI call.
inline constexpr std::chrono::milliseconds kProbeBudget{30000};

// RUNS collectInventory() (or any collector) ON A THREAD OF ITS OWN and hands
// the result back on the GUI thread's poll. The destructor never waits: a probe
// stuck inside Windows is detached, and the state it writes to is kept alive by
// the thread itself.
class Probe {
public:
    enum class State { Idle, Running, Done, TimedOut };
    using Collector = std::function<Inventory()>;

    explicit Probe(std::chrono::milliseconds budget = kProbeBudget) : budget_(budget) {}
    Probe(const Probe&) = delete;
    Probe& operator=(const Probe&) = delete;
    ~Probe() = default;  // shared_ptr state; a stuck thread owns its own reference

    // GUI thread. Starts a run unless one is in flight; returns whether it did.
    // A run that timed out is abandoned (its thread may still be inside
    // Windows) and a new one may start.
    bool start(Collector collector);
    // GUI thread, once a frame. True when the state changed on this call: a
    // result arrived, or the budget ran out.
    bool poll();

    State state() const { return state_; }
    bool running() const { return state_ == State::Running; }
    // The last finished run's inventory; meaningful once a run has been Done.
    const Inventory& inventory() const { return result_; }
    // How many runs have finished (Done or TimedOut): lets a caller tell "the
    // answer it already used" from a fresh one.
    unsigned finished() const { return finished_; }

private:
    struct Shared {
        std::mutex m;
        bool done = false;
        Inventory result;
    };
    std::chrono::milliseconds budget_;
    State state_ = State::Idle;
    std::shared_ptr<Shared> shared_;
    std::chrono::steady_clock::time_point startedAt_{};
    Inventory result_;
    unsigned finished_ = 0;
};

// wire-b begin: GUIDANCE FOR RADIOS THE USB CHECK DOES NOT KNOW (oss-libs item 3). BladeRF, ADALM-Pluto and AntSDR have no entry in the known-radio table (no USB id
// was read from a vendor file, so none is guessed), but a person who owns one still needs to be told what it needs. English only, NOT translated (the screen lane
// carries the text through the catalogues); the sentences are the ones the oss-libs record lists. Whether PothosSDR / radioconda carry the named modules was NOT
// verified from their package lists. nullptr for any other key. Case-insensitive; "bladerf", "pluto" and "antsdr" (also "plutosdr", "adalm-pluto").
struct DriverGuidance {
    const char* family;   // "bladerf" / "pluto" / "antsdr"
    const char* name;     // a product name
    const char* module;   // the SoapySDR module the guidance names ("" when none is needed)
    const char* text;     // what to do, English
};
const DriverGuidance* guidanceForDriver(const std::string& driverKey);
// wire-b end

}  // namespace cascade::core::radiosetup

#endif  // CASCADE_CORE_RADIO_SETUP_HPP
