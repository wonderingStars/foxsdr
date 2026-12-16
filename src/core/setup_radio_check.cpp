// setup_radio_check.cpp - see setup_radio_check.hpp for what this is and why.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_radio_check.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <utility>

#include "core/driver_policy.hpp"
#include "core/i18n.hpp"
#include "core/udev_rules.hpp"
#include "core/utf8_text.hpp"

namespace cascade::core::setupcheck {

using cascade::i18n::tr;
namespace rs = cascade::core::radiosetup;
namespace fs = std::filesystem;

// --- one radio, evaluated -------------------------------------------------------------------------------------------
struct Evaluated {
    RadioEntry entry;
    Verdict verdict = Verdict::OpenFailed;
    std::vector<Row> rows;
    std::string panelTitle;
    std::string panelText;
    std::string detail;
    std::string url;
    std::string copyText;
    bool undecided = false;   // the listen could not finish (NS1): not "no signal"
    int stage = 0;   // how many rows are good: "furthest along" decides which radio the screen is about
};

namespace {

// The pages the Linux steps name. The Windows ones are radio_setup.cpp's own findings' (each answered HTTP 200 on 2026-12-14; REPORT-RK1.md section 5).
constexpr const char* kSdrPlayApiUrl = "https://www.sdrplay.com/api/";
constexpr const char* kUhdUrl = "https://files.ettus.com/binaries/uhd/";

std::string rowLabel(RowId id) {
    switch (id) {
    case RowId::OnUsb: return tr("Radio on USB");
    case RowId::Driver: return tr("Driver");
    case RowId::Opens: return tr("Radio opens");
    case RowId::Receives: return tr("Receiving a signal");
    }
    return std::string();
}

std::vector<Row> blankRows() {
    std::vector<Row> rows;
    for (const RowId id : {RowId::OnUsb, RowId::Driver, RowId::Opens, RowId::Receives}) {
        Row r;
        r.id = id;
        r.label = rowLabel(id);
        rows.push_back(std::move(r));
    }
    return rows;
}

void setRow(std::vector<Row>& rows, RowId id, RowState s, std::string text = std::string()) {
    Row& r = rows[static_cast<std::size_t>(id)];
    r.state = s;
    r.text = std::move(text);
}

std::string buttonLabel(Button b, RadioCheck::Mode mode) {
    switch (b) {
    case Button::None: return std::string();
    case Button::Next: return mode == RadioCheck::Mode::Sheet ? std::string(tr("Done")) : std::string(tr("Next"));
    case Button::InstallDriver: return tr("Install driver");
    case Button::TryAgain: return tr("Try again");
    case Button::OpenDownloadPage: return tr("Open the download page");
    case Button::Copy: return tr("Copy");
    case Button::CheckAgain: return tr("Check again");
    case Button::DontHaveRadio: return tr("I don't have a radio yet");
    case Button::OpenWithoutRadio: return tr("Open FoxSDR without a radio");
    case Button::CarryOn: return tr("Carry on anyway");
    case Button::NotNow: return tr("Not now");
    case Button::FixIt: return tr("Fix it");
    }
    return std::string();
}

const char* makerName(const std::string& family) {
    if (family == rs::kFamilySdrPlay) { return "SDRplay"; }
    if (family == rs::kFamilyUsrp) { return "Ettus Research"; }
    if (family == rs::kFamilyAirspy || family == rs::kFamilyAirspyHf) { return "Airspy"; }
    if (family == rs::kFamilyLime) { return "Lime Suite"; }
    return "";
}

std::string hostOf(const std::string& url) {
    std::string h = url;
    const std::size_t scheme = h.find("://");
    if (scheme != std::string::npos) { h = h.substr(scheme + 3); }
    if (h.rfind("www.", 0) == 0) { h = h.substr(4); }
    const std::size_t slash = h.find('/');
    if (slash != std::string::npos) { h = h.substr(0, slash); }
    return h;
}

std::string key(const Candidate& c) { return c.family + "|" + std::to_string(c.vid) + ":" + std::to_string(c.pid) + "|" + (c.model.empty() ? c.name : c.model) + "|" + (c.unit.empty() ? std::to_string(c.index) : c.unit); }

bool isSoapyFamily(const std::string& family) { return family == rs::kFamilyUsrp || family == rs::kFamilyLime; }

int goodRows(const std::vector<Row>& rows) {
    int n = 0;
    for (const Row& r : rows) { n += r.state == RowState::Good ? 1 : 0; }
    return n;
}

std::string rateText(double hz) {
    if (hz <= 0.0) { return tr("Opened"); }
    return formatText(tr("%.1f million samples a second"), hz / 1.0e6);
}

Evaluated newEval(const Candidate& c) {
    Evaluated ev;
    ev.entry.radio = c;
    ev.rows = blankRows();
    setRow(ev.rows, RowId::OnUsb, RowState::Good, c.name.empty() ? std::string(tr("A radio FoxSDR lists")) : c.name);
    return ev;
}

void finish(Evaluated& ev, Verdict v, EntryStatus st, std::string entryText) {
    ev.verdict = v;
    ev.entry.status = st;
    ev.entry.text = std::move(entryText);
    ev.stage = goodRows(ev.rows);
}

// Open the radio, then listen up to kLooks times; fills `ev` from where it got to. `linuxHost`: a refusal for want of permission is a Linux step there.
void openAndListen(const Hooks& h, const Candidate& c, Evaluated& ev, bool linuxHost, const rs::Inventory* inv) {
    if (!h.open) {
        setRow(ev.rows, RowId::Opens, RowState::Failed, tr("Could not be tested"));
        ev.panelTitle = tr("Your radio could not be opened");
        finish(ev, Verdict::OpenFailed, EntryStatus::OpenFailed, tr("Could not be tested"));
        return;
    }
    const OpenResult r = h.open(c);
    if (r.status == OpenStatus::Busy) {
        setRow(ev.rows, RowId::Opens, RowState::Failed, tr("In use by another program"));
        std::string holder = r.holder;
        if (holder.empty() && inv != nullptr && inv->vmware.held()) { holder = "VMware"; }
        ev.panelTitle = holder.empty() ? std::string(tr("Another program has your radio")) : formatText(tr("%s has your radio"), holder.c_str());
        ev.panelText = tr("Close it, then press Check again.");
        ev.detail = r.detail;
        finish(ev, Verdict::Busy, EntryStatus::Busy, holder.empty() ? std::string(tr("In use by another program")) : formatText(tr("In use by %s"), holder.c_str()));
        return;
    }
    if (r.status == OpenStatus::PermissionDenied && linuxHost) {
        setRow(ev.rows, RowId::Driver, RowState::NeedsAction, tr("No permission to use it"));
        ev.panelTitle = tr("FoxSDR may not use this radio yet");
        ev.panelText = tr("Add yourself to the plugdev group, then log out and back in, and unplug the radio and plug it back in.");
        ev.copyText = "sudo usermod -aG plugdev \"$USER\"\n";
        finish(ev, Verdict::LinuxStep, EntryStatus::NeedsStep, tr("No permission to use it"));
        return;
    }
    if (r.status != OpenStatus::Opened) {
        const std::string words = !r.detail.empty() ? r.detail : std::string(tr("The radio did not open."));
        setRow(ev.rows, RowId::Opens, RowState::Failed, !r.detail.empty() ? r.detail : std::string(tr("Could not open")));
        ev.panelTitle = tr("Your radio could not be opened");
        ev.panelText = words;   // what the open returned, in plain words (the host translated it)
        finish(ev, Verdict::OpenFailed, EntryStatus::OpenFailed, words);
        return;
    }
    setRow(ev.rows, RowId::Opens, RowState::Good, rateText(r.sampleRateHz));
    bool samples = false;
    bool anyUndecided = false;
    Level level = Level::None;
    if (h.listen) {
        for (int look = 0; look < RadioCheck::kLooks; ++look) {
            const ListenResult l = h.listen(c, look);
            samples = samples || l.gotSamples;
            anyUndecided = anyUndecided || l.undecided;
            if (l.level != Level::None) { level = l.level; break; }
        }
    }
    if (h.release) { h.release(c); }
    if (level != Level::None) {
        setRow(ev.rows, RowId::Receives, RowState::Good, level == Level::Strong ? std::string(tr("Strong")) : std::string(tr("Weak")));
        finish(ev, Verdict::Ready, EntryStatus::Ready, tr("Ready"));
        return;
    }
    if (!samples) {
        // It opened and gave nothing at all: that is not an antenna fault, it is a radio that does not stream.
        setRow(ev.rows, RowId::Receives, RowState::Failed, tr("No samples"));
        ev.panelTitle = tr("Your radio could not be opened");
        ev.panelText = tr("The radio opened but sent no samples.");
        finish(ev, Verdict::OpenFailed, EntryStatus::OpenFailed, tr("The radio opened but sent no samples."));
        return;
    }
    if (anyUndecided) {
        // a look that ran out of time is not a look that heard nothing: say so, offer Check again
        ev.undecided = true;
        setRow(ev.rows, RowId::Receives, RowState::NeedsAction, tr("Could not tell yet"));
        ev.panelTitle = tr("FoxSDR could not tell yet");
        ev.panelText = tr("It could not listen to the whole band in time. Press Check again.");
        finish(ev, Verdict::NoSignal, EntryStatus::NoSignal, tr("Works, could not tell yet"));
        return;
    }
    setRow(ev.rows, RowId::Receives, RowState::NeedsAction, tr("Nothing heard"));
    ev.panelTitle = tr("Plug the antenna into the radio");
    ev.panelText = tr("FoxSDR looked twice and found no signal at all.");
    finish(ev, Verdict::NoSignal, EntryStatus::NoSignal, tr("Works, hears nothing"));
}

// What the finding says about the driver row, and which way on it is.
Evaluated evalFinding(const Hooks& h, const rs::Inventory& inv, const rs::Finding& f, Candidate c) {
    Evaluated ev = newEval(c);
    const FamilyPlan* plan = planForFamily(f.family);
    switch (f.kind) {
    case rs::Kind::WrongDriver: {
        setRow(ev.rows, RowId::Driver, RowState::NeedsAction, tr("Wrong driver"));
        const bool foxsdrInstalls = plan != nullptr && plan->windows == Fix::FoxSdrInstalls && !f.installTarget.empty() && h.canInstallDriver && static_cast<bool>(h.installDriver);
        if (foxsdrInstalls) {
            ev.panelTitle = tr("FoxSDR will install the driver for you");
            ev.panelText = tr("One click. Then the radio is tested again.");
            ev.detail = f.explanation;
            finish(ev, Verdict::DriverNeeded, EntryStatus::NeedsFoxSdrDriver, tr("Needs a driver"));
        } else {
            // Not ours to install (or a Store copy, which cannot): the maker's page and the steps in the tree's own words.
            const std::string maker = makerName(f.family);
            ev.panelTitle = maker.empty() ? std::string(tr("Install a driver for this radio")) : formatText(tr("Get the %s software from %s"), maker.c_str(), hostOf(f.url).c_str());
            ev.panelText = tr("Install it, and FoxSDR tests the radio again by itself.");
            ev.detail = f.install;
            ev.url = f.url;
            finish(ev, Verdict::MakerSoftware, EntryStatus::NeedsMakerSoftware, tr("Needs a driver"));
        }
        break;
    }
    case rs::Kind::VendorMissing: {
        const bool stopped = f.serviceStopped;
        setRow(ev.rows, RowId::Driver, RowState::NeedsAction, stopped ? std::string(tr("Service not running")) : formatText(tr("%s software missing"), makerName(f.family)));
        if (stopped) {
            ev.panelTitle = tr("Start the SDRplay API Service");
            ev.panelText = tr("FoxSDR tests the radio again by itself when the service runs.");
        } else {
            ev.panelTitle = formatText(tr("Get the %s software from %s"), makerName(f.family), hostOf(f.url).c_str());
            ev.panelText = tr("Install it, and FoxSDR tests the radio again by itself.");
            ev.url = f.url;
        }
        ev.detail = f.install;
        finish(ev, Verdict::MakerSoftware, EntryStatus::NeedsMakerSoftware, stopped ? std::string(tr("Service not running")) : std::string(tr("Needs its maker's software")));
        break;
    }
    case rs::Kind::NotVisible: {
        setRow(ev.rows, RowId::Driver, RowState::Good, f.installed);
        setRow(ev.rows, RowId::Opens, RowState::Failed, tr("Not listed by FoxSDR"));
        ev.detail = f.install;
        if (isSoapyFamily(f.family)) {
            // A SoapySDR module is missing: the maker-side software, with a page.
            ev.panelTitle = tr("FoxSDR needs the SoapySDR module for this radio");
            ev.panelText = tr("Install it, and FoxSDR tests the radio again by itself.");
            ev.url = f.url;
            finish(ev, Verdict::MakerSoftware, EntryStatus::NeedsMakerSoftware, tr("Needs its maker's software"));
        } else {
            ev.panelTitle = tr("FoxSDR does not list this radio yet");
            ev.panelText = tr("Unplug the radio and plug it back in. Close any other program that uses it.");
            finish(ev, Verdict::OpenFailed, EntryStatus::NotListed, tr("Not listed by FoxSDR"));
        }
        break;
    }
    case rs::Kind::Usable: {
        setRow(ev.rows, RowId::Driver, RowState::Good, f.installed.empty() ? std::string(tr("Right driver")) : f.installed);
        openAndListen(h, c, ev, /*linuxHost=*/false, &inv);
        break;
    }
    case rs::Kind::NoDevice:
    case rs::Kind::NotChecked:
        finish(ev, Verdict::NoRadio, EntryStatus::OpenFailed, std::string());
        break;
    }
    return ev;
}

}  // namespace

// --- the plan table ---------------------------------------------------------------------------------------------
const std::vector<FamilyPlan>& familyPlans() {
    // Each row is what the CODE does (core/radio_setup.cpp judge(), core/driver_policy.cpp) and what the maker's own page says (REPORT-RK1.md section 4). `verified` is
    // true only where the page or file in `source` was opened and says it.
    static const std::vector<FamilyPlan> plans = {
        {rs::kFamilyRtl, "RtlSdr", Fix::FoxSdrInstalls, Fix::UdevRule, true,
         "core/winusb_install.hpp (0.99.88); Microsoft Learn, WinUSB (Winusb.sys) installation; installer/linux/README.md (the DVB-T driver is detached by FoxSDR itself)",
         "WinUSB on interface 0 of the composite device; FoxSDR installs it with one Windows prompt"},
        {rs::kFamilyAirspy, "Airspy", Fix::MakerOrZadig, Fix::UdevRule, true,
         "https://airspy.com/quickstart/ (plug and play on Windows Vista to 10; the vendor's WinUSB Compatibility Driver is the manual fallback)",
         "usually nothing: Windows installs WinUSB itself; if not, the vendor's WinUSB Compatibility Driver (airspy.com/download) or Zadig"},
        {rs::kFamilyAirspyHf, "AirspyHf", Fix::MakerOrZadig, Fix::UdevRule, false,
         "https://airspy.com/airspy-hf-plus/ says 'No drivers required'; no Windows driver step is described, so the check's WinUSB test is the tree's own",
         "WinUSB (Windows installs it for the HF+; if it does not, the vendor's WinUSB Compatibility Driver or Zadig)"},
        {rs::kFamilyHackRf, "HackRf", Fix::MakerOrZadig, Fix::UdevRule, false,
         "https://hackrf.readthedocs.io/en/latest/installing_hackrf_software.html (opened 2026-12-14: silent on Windows drivers)",
         "WinUSB; the maker's documents name no driver step, so the page offered is Zadig (the tree's own advice)"},
        {rs::kFamilySdrPlay, "Sdrplay", Fix::MakerSoftware, Fix::MakerSoftware, true,
         "https://sdrplay.com/hardware-api/ (opened 2026-12-14: Hardware API, Windows and Linux downloads); core/radio_setup.cpp judge()",
         "the SDRplay API (it installs the service and the RSP's driver); FoxSDR cannot install it"},
        {rs::kFamilyUsrp, "", Fix::MakerSoftware, Fix::MakerSoftware, true,
         "UHD 4.9 manual (opened 2026-12-14): the Windows installer includes the USB driver; firmware images by uhd_images_downloader; Linux: ppa:ettusresearch/uhd",
         "UHD (driver, library and firmware images); FoxSDR cannot install it. The test is that it opens and gives samples"},
        {rs::kFamilyLime, "", Fix::MakerSoftware, Fix::MakerSoftware, false,
         "https://wiki.myriadrf.org/Lime_Suite (opened 2026-12-14: Lime Suite is bundled with Windows programs; Linux PPA); the tree's advice is the Lime Suite package",
         "the Lime Suite driver package and its SoapySDR module; FoxSDR cannot install it. The test is that it opens and gives samples"},
        {rs::kFamilyHydra, "", Fix::MakerOrZadig, Fix::UdevRule, false,
         "core/radio_setup.cpp: ids from the driver's own table; no Windows driver page of the maker was opened",
         "WinUSB (the tree's advice is Zadig); FoxSDR installs nothing for it"},
        {rs::kFamilyAor, "", Fix::MakerOrZadig, Fix::UdevRule, false,
         "core/radio_setup.cpp: ids from the driver's own table; no Windows driver page of the maker was opened",
         "WinUSB (the tree's advice is Zadig; the engine notes AOR's own AorAlpha.sys may be bound); FoxSDR installs nothing for it"},
        {rs::kFamilyIcr8600, "", Fix::MakerOrZadig, Fix::NothingToInstall, false,
         "core/radio_setup.cpp: ids from the driver's own table; the IC-R8600 is not in core/udev_rules.cpp's table, so no Linux step is known",
         "WinUSB (the tree's advice is Zadig); FoxSDR installs nothing for it"},
        {rs::kFamilyMirics, "MiriSdr", Fix::MakerOrZadig, Fix::UdevRule, false,
         "core/radio_setup.cpp: ids from msi2500::deviceModels(); an RSP on the same chip is the SDRplay family",
         "WinUSB (the tree's advice is Zadig) for a Mirics television stick; FoxSDR installs nothing for it"},
        // Wizard families the USB table cannot name.
        {"rx888", "Rx888", Fix::NothingToInstall, Fix::UdevRule, false,
         "core/radio_setup.hpp: its ids (04b4:00f1, 04b4:00f3) are Cypress FX3's own, so the bus walk cannot name an RX888; it is tested only when the program's own list holds it",
         "WinUSB on both of its USB identities (src/engine/engine.cpp); seen only through the program's own list; the test is that it opens and gives samples"},
        {"pluto", "Pluto", Fix::NothingToInstall, Fix::NothingToInstall, false,
         "core/radio_setup.hpp guidanceForDriver(): a SoapySDR module; no USB id is in the table; its row in the Source list is a typed address",
         "no USB check; the test is that it opens and gives samples"},
        {"", "NoneYet", Fix::NotARadioCheck, Fix::NotARadioCheck, true, "the owner's design: 'I don't have a radio yet'", "nothing: no radio"},
        {"", "IqFile", Fix::NotARadioCheck, Fix::NotARadioCheck, true, "an I/Q file needs no hardware (core/radio_setup.cpp NoDevice text)", "nothing: no radio to check"},
        {"", "SoundCard", Fix::NotARadioCheck, Fix::NotARadioCheck, true, "a sound card needs no driver step of ours", "nothing: no radio to check"},
    };
    return plans;
}

const FamilyPlan* planForFamily(const std::string& family) {
    if (family.empty()) { return nullptr; }
    for (const FamilyPlan& p : familyPlans()) {
        if (family == p.family) { return &p; }
    }
    return nullptr;
}

const FamilyPlan& planForWizardFamily(sys::RadioFamily f) {
    const char* name = "NoneYet";
    switch (f) {
    case sys::RadioFamily::NoneYet: name = "NoneYet"; break;
    case sys::RadioFamily::RtlSdr: name = "RtlSdr"; break;
    case sys::RadioFamily::Airspy: name = "Airspy"; break;
    case sys::RadioFamily::AirspyHf: name = "AirspyHf"; break;
    case sys::RadioFamily::Sdrplay: name = "Sdrplay"; break;
    case sys::RadioFamily::HackRf: name = "HackRf"; break;
    case sys::RadioFamily::Rx888: name = "Rx888"; break;
    case sys::RadioFamily::MiriSdr: name = "MiriSdr"; break;
    case sys::RadioFamily::Pluto: name = "Pluto"; break;
    case sys::RadioFamily::IqFile: name = "IqFile"; break;
    case sys::RadioFamily::SoundCard: name = "SoundCard"; break;
    }
    for (const FamilyPlan& p : familyPlans()) {
        if (std::string(p.wizardName) == name) { return p; }
    }
    return familyPlans().front();   // unreachable: the table has a row for every name above (a test walks them)
}

// --- Linux ----------------------------------------------------------------------------------------------------------------
std::string linuxUdevInstallText() {
    std::string t = std::string("sudo tee ") + udev::kRulesPath + " > /dev/null <<'FOXSDR_RULES'\n";
    t += udev::generateRulesText();
    if (t.back() != '\n') { t += '\n'; }
    t += "FOXSDR_RULES\n";
    t += "sudo udevadm control --reload-rules\n";
    t += "sudo udevadm trigger\n";
    return t;
}

LinuxStep linuxStepFor(const LinuxRadio& r, const LinuxInventory& inv) {
    LinuxStep s;
    if (r.family == rs::kFamilySdrPlay) {
        if (!inv.sdrplayApi) {
            s.what = tr("Install the SDRplay API from sdrplay.com (the Linux download on its Hardware API page), then press Check again.");
            s.url = kSdrPlayApiUrl;
        }
        return s;
    }
    if (r.family == rs::kFamilyUsrp) {
        if (!inv.uhd) {
            s.what = tr("Install UHD from Ettus Research and its firmware images, then press Check again.");
            s.url = kUhdUrl;
        }
        return s;
    }
    bool inRules = false;
    for (const udev::RadioId& id : udev::supportedRadioIds()) { inRules = inRules || (id.vid == r.vid && id.pid == r.pid); }
    if (inRules && !inv.rulesInstalled) {
        s.what = tr("Install FoxSDR's USB permission rule, then unplug the radio and plug it back in.");
        s.copyText = linuxUdevInstallText();
    }
    return s;   // an RTL-SDR with the rule needs nothing else: FoxSDR detaches the kernel's DVB-T driver itself
}

// --- undoing the driver (A8) -----------------------------------------------------------------------------------------------
std::string driverUndoLine() {
    return tr("This gives the radio's USB interface Windows' own WinUSB driver. A television program that used the stick through its television driver may stop seeing it; Device Manager can put the old driver back.");
}

std::string driverUndoSteps() {
    return tr("To go back: open Device Manager, right-click the radio (it is listed as WinUsb Device), choose Properties, open the Driver tab and press Roll Back Driver. If that button is greyed out, "
              "Windows has no earlier driver to go back to: choose Uninstall device instead, leave the box that offers to delete or remove the driver unticked, then unplug the radio and plug it back in.");
}

// --- the persisted flag and the sheet ---------------------------------------------------------------------------------------
bool radioNotReady(const fs::path& dir) {
    std::error_code ec;
    return fs::exists(dir / kNotReadyMarker, ec);
}

bool setRadioNotReady(const fs::path& dir, bool notReady) {
    std::error_code ec;
    if (!notReady) {
        fs::remove(dir / kNotReadyMarker, ec);
        return !fs::exists(dir / kNotReadyMarker, ec);
    }
    fs::create_directories(dir, ec);
    if (ec) { return false; }
    std::ofstream f(dir / kNotReadyMarker, std::ios::binary | std::ios::trunc);
    f << "1\n";
    f.flush();
    return static_cast<bool>(f);
}

std::int64_t lastFixAskedDay(const fs::path& dir) {
    std::ifstream f(dir / kFixAskedFile, std::ios::binary);
    if (!f) { return -1; }
    std::string text;
    std::getline(f, text);
    if (text.empty() || text.size() > 12) { return -1; }
    for (const char c : text) {
        if (c < '0' || c > '9') { return -1; }
    }
    return std::stoll(text);
}

bool markFixAsked(const fs::path& dir, std::int64_t day) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) { return false; }
    std::ofstream f(dir / kFixAskedFile, std::ios::binary | std::ios::trunc);
    f << day << "\n";
    f.flush();
    return static_cast<bool>(f);
}

FixOfferInputs fixOfferInputsFrom(const rs::Findings& f, const std::string& savedFamily, bool notReadyFlag, std::int64_t lastAskedDay, std::int64_t today) {
    FixOfferInputs in;
    in.savedFamily = savedFamily;
    in.notReadyFlag = notReadyFlag;
    in.lastAskedDay = lastAskedDay;
    in.today = today;
    in.anyUsable = f.anyUsable;
    if (!savedFamily.empty()) {
        for (const rs::Finding& x : f.items) {
            if (x.family != savedFamily) { continue; }
            in.savedOnUsb = true;
            if (x.kind == rs::Kind::Usable) { in.savedUsable = true; }
        }
    }
    return in;
}

const char* verdictName(Verdict v) {
    switch (v) {
        case Verdict::Checking: return "checking";
        case Verdict::Ready: return "ready";
        case Verdict::NoRadio: return "no-radio";
        case Verdict::DriverNeeded: return "driver-needed";
        case Verdict::Installing: return "installing";
        case Verdict::Retesting: return "retesting";
        case Verdict::InstallFailed: return "install-failed";
        case Verdict::MakerSoftware: return "maker-software";
        case Verdict::Busy: return "busy";
        case Verdict::OpenFailed: return "open-failed";
        case Verdict::NoSignal: return "no-signal";
        case Verdict::CannotCheck: return "cannot-check";
        case Verdict::LinuxStep: return "linux-step";
    }
    return "unknown";
}

bool shouldOfferFix(const FixOfferInputs& in) {
    if (in.setupRunning) { return false; }                       // the whole setup is on screen: it asks its own way
    if (in.savedUsable) { return false; }                        // a profile with a working radio never sees it
    const bool savedBroken = in.savedOnUsb && !in.savedUsable;
    const bool flagged = in.notReadyFlag && !in.anyUsable;
    if (!savedBroken && !flagged) { return false; }
    if (in.lastAskedDay >= 0 && in.lastAskedDay <= in.today) { return in.lastAskedDay < in.today; }   // at most once a day; a mark from the future (clock set back) does not silence a fault
    return true;
}

std::string fixOfferQuestion() { return tr("Your radio is not working. Fix it now?"); }
std::string fixOfferYes() { return tr("Fix it"); }
std::string fixOfferNo() { return tr("Not now"); }

// --- the model ---------------------------------------------------------------------------------------------------------------
RadioCheck::RadioCheck(Hooks hooks, Mode mode) : h_(std::move(hooks)), mode_(mode) {
    snap_.rows = blankRows();
    snap_.verdict = Verdict::Checking;
    snap_.title = tr("Checking your radio...");
    snap_.subtitle = tr("This takes a few seconds. Nothing to press.");
    setRow(snap_.rows, RowId::OnUsb, RowState::Testing);
}

void RadioCheck::start() {
    std::lock_guard<std::mutex> lk(m_);
    phase_ = Phase::Run;
    manualRecheck_ = false;
    ++snap_.generation;
}

void RadioCheck::press(Button b) {
    std::lock_guard<std::mutex> lk(m_);
    pending_.push_back(b);
}

void RadioCheck::deviceChanged() {
    std::lock_guard<std::mutex> lk(m_);
    changed_ = true;
}

bool RadioCheck::selectRadio(int index) {
    std::lock_guard<std::mutex> lk(m_);
    if (index < 0 || index >= static_cast<int>(snap_.radios.size())) { return false; }
    if (!snap_.radios[static_cast<std::size_t>(index)].usable()) { return false; }
    snap_.selected = index;
    chosenKey_ = key(snap_.radios[static_cast<std::size_t>(index)].radio);
    ++snap_.generation;
    return true;
}

bool RadioCheck::installFor(int index) {
    std::lock_guard<std::mutex> lk(m_);
    if (index < 0 || index >= static_cast<int>(snap_.radios.size())) { return false; }
    const RadioEntry& e = snap_.radios[static_cast<std::size_t>(index)];
    if (e.status != EntryStatus::NeedsFoxSdrDriver || e.radio.installTarget.empty() || !h_.canInstallDriver || !h_.installDriver) { return false; }
    installForIndex_ = index;
    return true;
}

Snapshot RadioCheck::snapshot() const {
    std::lock_guard<std::mutex> lk(m_);
    return snap_;
}

void RadioCheck::rebuildOffers() {
    std::vector<Button> b;
    const bool sheet = mode_ == Mode::Sheet;
    const bool failedOnce = failedRechecks_ >= 1;
    switch (snap_.verdict) {
    case Verdict::Checking:
    case Verdict::Installing:
    case Verdict::Retesting:
        break;
    case Verdict::Ready: b = {Button::Next}; break;
    case Verdict::NoRadio:
        b = {Button::CheckAgain};
        if (!sheet) { b.push_back(Button::DontHaveRadio); }   // nothing plugged in is a fact, not a failed step: the way on is there at once
        break;
    case Verdict::DriverNeeded: b = {Button::InstallDriver}; break;   // one button, no way round before an attempt
    case Verdict::InstallFailed:
        b = {Button::TryAgain};
        if (!sheet) { b.push_back(Button::OpenWithoutRadio); }       // shown only after a real attempt failed
        break;
    case Verdict::MakerSoftware:
        if (!snap_.url.empty()) { b.push_back(Button::OpenDownloadPage); }
        if (pageOpened_ || snap_.url.empty()) { b.push_back(Button::CheckAgain); }
        if (failedOnce && !sheet) { b.push_back(Button::OpenWithoutRadio); }
        break;
    case Verdict::LinuxStep:
        if (!snap_.copyText.empty()) { b.push_back(Button::Copy); }
        if (copied_ || snap_.copyText.empty()) { b.push_back(Button::CheckAgain); }
        if (failedOnce && !sheet) { b.push_back(Button::OpenWithoutRadio); }
        break;
    case Verdict::Busy:
    case Verdict::OpenFailed:
    case Verdict::CannotCheck:
        b = {Button::CheckAgain};
        if (failedOnce && !sheet) { b.push_back(Button::OpenWithoutRadio); }
        break;
    case Verdict::NoSignal:
        b = {Button::CheckAgain};
        if (!sheet) { b.push_back(Button::CarryOn); }                 // not a driver fault: shown at once
        break;
    }
    const bool busyWith = snap_.verdict == Verdict::Checking || snap_.verdict == Verdict::Installing || snap_.verdict == Verdict::Retesting;
    if (sheet && !busyWith && snap_.verdict != Verdict::Ready) { b.push_back(Button::NotNow); }   // existing users are never forced
    if (snap_.exit != Exit::None) { b.clear(); }
    snap_.offers.clear();
    for (const Button x : b) { snap_.offers.push_back({x, buttonLabel(x, mode_)}); }
}

void RadioCheck::applyPress(Button b) {
    // Only what the snapshot offers counts: a press of a button that is not there is ignored, so the no-trap rule (the OFFERS) cannot be skipped.
    const bool offered = std::any_of(snap_.offers.begin(), snap_.offers.end(), [b](const Offer& o) { return o.button == b; });
    if (!offered) { return; }
    switch (b) {
    case Button::Next: snap_.exit = Exit::Done; phase_ = Phase::Finished; break;
    case Button::DontHaveRadio: snap_.exit = Exit::NoRadioYet; phase_ = Phase::Finished; break;
    case Button::CarryOn:
        snap_.exit = Exit::CarryOn;
        phase_ = Phase::Finished;
        flagToSet_ = 0;
        snap_.radioNotReady = false;
        break;
    case Button::OpenWithoutRadio:
        snap_.exit = Exit::WithoutRadio;
        phase_ = Phase::Finished;
        flagToSet_ = 1;
        snap_.radioNotReady = true;
        break;
    case Button::NotNow: snap_.exit = Exit::NotNow; phase_ = Phase::Finished; break;
    case Button::InstallDriver:
    case Button::TryAgain: phase_ = Phase::Install; break;
    case Button::OpenDownloadPage: pageOpened_ = true; break;
    case Button::Copy: copied_ = true; break;
    case Button::CheckAgain:
        snap_.installNote.clear();
        phase_ = Phase::Run;
        manualRecheck_ = true;
        break;
    case Button::FixIt:
    case Button::None: break;
    }
    if (snap_.exit != Exit::None) { snap_.watching = false; }
    rebuildOffers();
    ++snap_.generation;
}

void RadioCheck::setPhaseSnapshot(Verdict v) {
    snap_.verdict = v;
    snap_.panelTitle.clear();
    snap_.panelText.clear();
    snap_.detail.clear();
    snap_.undoLine.clear();
    snap_.waitingLine.clear();
    snap_.url.clear();
    snap_.copyText.clear();
    snap_.undecided = false;
    snap_.watching = false;
    switch (v) {
    case Verdict::Checking:
        snap_.title = tr("Checking your radio...");
        snap_.subtitle = tr("This takes a few seconds. Nothing to press.");
        snap_.rows = blankRows();
        setRow(snap_.rows, RowId::OnUsb, RowState::Testing);
        break;
    case Verdict::Installing:
        snap_.title = tr("Installing the driver...");
        snap_.subtitle = tr("Answer the Windows permission prompt.");
        setRow(snap_.rows, RowId::Driver, RowState::Testing);
        setRow(snap_.rows, RowId::Opens, RowState::Waiting);
        setRow(snap_.rows, RowId::Receives, RowState::Waiting);
        break;
    case Verdict::Retesting:
        snap_.title = tr("Driver installed. Testing again...");
        snap_.subtitle = tr("Checking that the radio really works now.");
        setRow(snap_.rows, RowId::Driver, RowState::Good, tr("Installed"));
        setRow(snap_.rows, RowId::Opens, RowState::Testing);
        setRow(snap_.rows, RowId::Receives, RowState::Waiting);
        break;
    default: break;
    }
    rebuildOffers();
    ++snap_.generation;
}

std::string RadioCheck::signatureOf(const rs::Inventory& inv) const {
    std::ostringstream o;
    o << inv.probed << inv.usbListed << ';' << inv.visibleCount << ';' << inv.visible.size() << ';';
    for (const rs::UsbNode& n : inv.usb) { o << n.vid << ':' << n.pid << ':' << n.interfaceNumber << ':' << n.service << ':' << n.problemCode << ','; }
    o << ';' << inv.sdrplay.dllFound << inv.sdrplay.servicePresent << inv.sdrplay.serviceRunning << inv.uhdRuntime << inv.uhdImagesMissing << inv.soapyChecked << inv.vmware.devices;
    return o.str();
}

std::string RadioCheck::signatureOf(const LinuxInventory& inv) const {
    std::ostringstream o;
    o << inv.probed << inv.rulesInstalled << inv.sdrplayApi << inv.uhd << ';';
    for (const LinuxRadio& r : inv.radios) { o << r.vid << ':' << r.pid << ','; }
    return o.str();
}

// --- judging all of them ----------------------------------------------------------------------------------------------------------
void RadioCheck::finishRun(std::vector<Evaluated>& all, bool cannotCheck, bool vmwareHeld, const std::string& signature) {
    // Called with the lock NOT held; takes it to publish.
    std::int64_t now = h_.nowMs ? h_.nowMs() : 0;
    std::lock_guard<std::mutex> lk(m_);
    lastSignature_ = signature;
    lastPoll_ = now;
    installForOther_ = false;

    // Which radio the screen is about.
    int focus = -1;
    int selected = -1;
    for (std::size_t i = 0; i < all.size(); ++i) {
        all[i].entry.radio.index = static_cast<int>(i);
        if (all[i].entry.status != EntryStatus::Ready) { continue; }
        if (selected < 0) { selected = static_cast<int>(i); }
        if (!chosenKey_.empty() && key(all[i].entry.radio) == chosenKey_) { selected = static_cast<int>(i); break; }
    }
    if (selected >= 0) {
        focus = selected;
    } else {
        int best = -1;
        for (std::size_t i = 0; i < all.size(); ++i) {
            if (all[i].stage > best) { best = all[i].stage; focus = static_cast<int>(i); }   // the radio furthest along; the first one found on a tie
        }
    }

    Verdict verdict = Verdict::NoRadio;
    Evaluated none;
    none.rows = blankRows();
    const Evaluated* f = &none;
    if (focus >= 0) {
        f = &all[static_cast<std::size_t>(focus)];
        verdict = f->verdict;
    } else if (vmwareHeld) {
        verdict = Verdict::Busy;
        none.panelTitle = formatText(tr("%s has your radio"), "VMware");
        none.panelText = rs::vmwareHoldAdvice();
        none.detail = rs::vmwareHoldExplanation(std::string());
        setRow(none.rows, RowId::OnUsb, RowState::Failed, tr("Held by VMware"));
    } else if (cannotCheck) {
        verdict = Verdict::CannotCheck;
        none.panelTitle = tr("FoxSDR could not read the list of USB devices");
        none.panelText = tr("Press Check again. If it stays like this, restart the computer.");
        setRow(none.rows, RowId::OnUsb, RowState::Failed, tr("Could not be read"));
    } else {
        verdict = Verdict::NoRadio;
        none.panelTitle = tr("Plug your radio into a USB port");
        none.panelText = tr("The same check runs by itself whenever a radio is plugged in, today or later.");
        setRow(none.rows, RowId::OnUsb, RowState::Failed, tr("No radio found"));
    }

    // "Tried and failed": a recheck pressed by the person that ends where it started counts; any change of situation starts the count again.
    const std::string focusKey = std::string(verdictName(verdict)) + "|" + (focus >= 0 ? key(f->entry.radio) : std::string());
    if (verdict == Verdict::Ready) {
        failedRechecks_ = 0;
    } else if (manualRecheck_ && focusKey == lastFocusKey_) {
        ++failedRechecks_;
    } else if (focusKey != lastFocusKey_) {
        failedRechecks_ = 0;
        pageOpened_ = false;
        copied_ = false;
    }
    lastFocusKey_ = focusKey;
    manualRecheck_ = false;

    snap_.radios.clear();
    for (const Evaluated& e : all) { snap_.radios.push_back(e.entry); }
    snap_.selected = selected;
    if (selected >= 0) { chosenKey_ = key(all[static_cast<std::size_t>(selected)].entry.radio); }
    snap_.verdict = verdict;
    snap_.rows = f->rows;
    snap_.panelTitle = f->panelTitle;
    snap_.panelText = f->panelText;
    snap_.detail = f->detail;
    snap_.url = f->url;
    snap_.copyText = f->copyText;
    snap_.undecided = f->undecided;
    snap_.undoLine.clear();
    snap_.waitingLine.clear();
    installTarget_.clear();
    switch (verdict) {
    case Verdict::Ready:
        snap_.title = tr("Your radio is ready");
        snap_.subtitle = tr("Found, opened and receiving.");
        break;
    case Verdict::NoRadio:
        snap_.title = tr("No radio found");
        snap_.subtitle = tr("Nothing FoxSDR knows is plugged in.");
        break;
    case Verdict::DriverNeeded:
        snap_.title = tr("Your radio needs a driver");
        snap_.subtitle = tr("It can't be used until the right driver is installed.");
        snap_.undoLine = driverUndoLine();
        installTarget_ = f->entry.radio.installTarget;
        break;
    case Verdict::MakerSoftware:
        snap_.title = tr("Your radio needs its maker's software");
        snap_.subtitle = tr("FoxSDR can't install this one for you, but it takes two minutes.");
        snap_.waitingLine = tr("Waiting for the software to appear...");
        break;
    case Verdict::Busy:
        snap_.title = tr("Another program is using your radio");
        snap_.subtitle = tr("Only one program can use a radio at a time.");
        break;
    case Verdict::OpenFailed:
        snap_.title = tr("Your radio could not be opened");
        snap_.subtitle = tr("FoxSDR found it, but it did not open.");
        break;
    case Verdict::NoSignal:
        if (snap_.undecided) {
            snap_.title = tr("Your radio works");
            snap_.subtitle = tr("FoxSDR could not finish listening yet. Check again, or carry on.");
        } else {
            snap_.title = tr("Your radio works, but it hears nothing");
            snap_.subtitle = tr("Check that the antenna is plugged into the radio.");
        }
        break;
    case Verdict::CannotCheck:
        snap_.title = tr("FoxSDR could not check your radio");
        snap_.subtitle = tr("It could not read this computer's list of USB devices.");
        break;
    case Verdict::LinuxStep:
        snap_.title = tr("Your radio needs one more step");
        snap_.subtitle = tr("FoxSDR installs nothing on Linux by itself. Copy this, run it in a terminal, and FoxSDR tests the radio again by itself.");
        break;
    default: break;
    }
    snap_.watching = true;
    phase_ = Phase::Watch;   // a plugged-in radio is noticed on every screen, the ready one included (the choice survives: chosenKey_)
    if (verdict == Verdict::Ready) { flagToSet_ = 0; snap_.radioNotReady = false; }
    rebuildOffers();
    ++snap_.settledRuns;
    ++snap_.generation;
}

void RadioCheck::runCheck() {
    {
        std::lock_guard<std::mutex> lk(m_);
        setPhaseSnapshot(Verdict::Checking);
        changed_ = false;
    }
    rs::Inventory inv;
    if (h_.inventory) { inv = h_.inventory(); }
    const rs::Findings found = rs::assess(inv);
    const bool cannotCheck = !inv.probed || !inv.usbListed;
    std::vector<Evaluated> all;
    std::set<std::string> onBus;
    int index = 0;
    if (!cannotCheck) {
        for (const rs::Finding& x : found.items) {
            if (x.family.empty()) { continue; }
            Candidate c;
            c.index = index++;
            c.family = x.family;
            c.name = rs::shownNameOf(x);
            c.model = x.deviceName;
            c.vid = x.vid;
            c.pid = x.pid;
            c.installTarget = x.installTarget;
            c.unit = x.unit;
            for (const rs::Finding& e : found.items) {   // where it stands among its own kind, counted from the first
                if (&e == &x) { break; }
                if (e.family != x.family) { continue; }
                if (e.kind == rs::Kind::Usable) { ++c.place; }
                if (e.vid == x.vid && e.pid == x.pid) { ++c.twin; }
            }
            onBus.insert(x.family);
            all.push_back(evalFinding(h_, inv, x, c));
        }
    }
    // A radio the program's own lists hold and the bus table cannot name (a network radio, an RX888): tested through the program's own open.
    for (const std::string& fam : inv.visible) {
        if (onBus.count(fam) != 0) { continue; }
        Candidate c;
        c.index = index++;
        c.family = fam;
        c.onUsb = false;
        Evaluated ev = newEval(c);
        setRow(ev.rows, RowId::Driver, RowState::Good, tr("Right driver"));
        openAndListen(h_, c, ev, false, &inv);
        all.push_back(std::move(ev));
    }
    if (all.empty() && inv.visibleCount > 0 && inv.visible.empty()) {
        Candidate c;
        c.index = index++;
        c.onUsb = false;
        Evaluated ev = newEval(c);
        setRow(ev.rows, RowId::Driver, RowState::Good, tr("Right driver"));
        openAndListen(h_, c, ev, false, &inv);
        all.push_back(std::move(ev));
    }
    finishRun(all, cannotCheck && all.empty(), all.empty() && inv.vmware.held(), signatureOf(inv));
}

void RadioCheck::runLinuxCheck() {
    {
        std::lock_guard<std::mutex> lk(m_);
        setPhaseSnapshot(Verdict::Checking);
        changed_ = false;
    }
    LinuxInventory inv;
    if (h_.linuxInventory) { inv = h_.linuxInventory(); }
    std::vector<Evaluated> all;
    if (inv.probed) {
        int index = 0;
        for (const LinuxRadio& r : inv.radios) {
            Candidate c;
            c.index = index++;
            c.family = r.family;
            c.name = r.name;
            c.vid = r.vid;
            c.pid = r.pid;
            Evaluated ev = newEval(c);
            const LinuxStep step = linuxStepFor(r, inv);
            if (!step.what.empty() && !step.copyText.empty()) {
                setRow(ev.rows, RowId::Driver, RowState::NeedsAction, tr("Permission rule missing"));
                ev.panelTitle = tr("FoxSDR's USB permission rule is not installed");
                ev.panelText = step.what;
                ev.copyText = step.copyText;
                finish(ev, Verdict::LinuxStep, EntryStatus::NeedsStep, tr("Needs a permission rule"));
            } else if (!step.what.empty()) {
                setRow(ev.rows, RowId::Driver, RowState::NeedsAction, tr("Software missing"));
                ev.panelTitle = tr("Get the software this radio needs");
                ev.panelText = step.what;
                ev.url = step.url;
                finish(ev, Verdict::MakerSoftware, EntryStatus::NeedsMakerSoftware, tr("Needs its maker's software"));
            } else {
                setRow(ev.rows, RowId::Driver, RowState::Good, tr("Right driver"));
                openAndListen(h_, c, ev, /*linuxHost=*/true, nullptr);
            }
            all.push_back(std::move(ev));
        }
    }
    finishRun(all, !inv.probed, false, signatureOf(inv));
}

void RadioCheck::doInstall() {
    std::string target;
    {
        std::lock_guard<std::mutex> lk(m_);
        target = installTarget_;
        installTried_ = true;
        setPhaseSnapshot(Verdict::Installing);
    }
    winusb::Result r;
    r.outcome = winusb::Outcome::Failed;
    r.detail = "no installer was given";
    if (h_.installDriver && !target.empty()) { r = h_.installDriver(target); }
    const std::int64_t now = h_.nowMs ? h_.nowMs() : 0;
    std::lock_guard<std::mutex> lk(m_);
    lastInstall_ = r;
    if (r.outcome == winusb::Outcome::Installed || r.outcome == winusb::Outcome::AlreadyWinUsb) {
        setPhaseSnapshot(Verdict::Retesting);
        retestUntil_ = now + kRetestWaitMs;
        lastPoll_ = now;
        phase_ = Phase::Retest;
        return;
    }
    if (installForOther_) {
        // An install aimed at a radio the screen is not about failed: the list stays as it was, with one line, and everything is checked again. A broken second radio never
        // turns a good first one into "The driver could not be installed".
        installForOther_ = false;
        switch (r.outcome) {
        case winusb::Outcome::Cancelled: snap_.installNote = tr("Windows did not get permission, so nothing was changed."); break;
        case winusb::Outcome::NotFound: snap_.installNote = tr("The radio was unplugged before the driver could be installed."); break;
        default: snap_.installNote = tr("Windows refused the change. This PC may need an administrator."); break;
        }
        phase_ = Phase::Run;
        ++snap_.generation;
        return;
    }
    // The way on appears now, and only now: the attempt really failed.
    setPhaseSnapshot(Verdict::InstallFailed);
    snap_.title = tr("The driver could not be installed");
    switch (r.outcome) {
    case winusb::Outcome::Cancelled: snap_.subtitle = tr("Windows did not get permission, so nothing was changed."); break;
    case winusb::Outcome::NotFound: snap_.subtitle = tr("The radio was unplugged before the driver could be installed."); break;
    case winusb::Outcome::Refused: snap_.subtitle = tr("FoxSDR did not change this device: it is not an RTL-SDR's radio interface."); break;
    default: snap_.subtitle = tr("Windows refused the change. This PC may need an administrator."); break;
    }
    setRow(snap_.rows, RowId::Driver, RowState::Failed, (r.outcome == winusb::Outcome::Cancelled || r.outcome == winusb::Outcome::Refused) ? std::string(tr("Install refused")) : std::string(tr("Install failed")));
    setRow(snap_.rows, RowId::Opens, RowState::Waiting);
    setRow(snap_.rows, RowId::Receives, RowState::Waiting);
    snap_.panelTitle = tr("Your radio will not work until this is fixed");
    snap_.panelText = tr("FoxSDR asks again every time it starts.");
    snap_.watching = true;
    phase_ = Phase::Watch;
    lastPoll_ = now;
    rebuildOffers();
    ++snap_.settledRuns;
}

void RadioCheck::doRetest() {
    const std::int64_t now = h_.nowMs ? h_.nowMs() : 0;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (now - lastPoll_ < kRetestPollMs) { return; }
        lastPoll_ = now;
    }
    rs::Inventory inv;
    if (h_.inventory) { inv = h_.inventory(); }
    const rs::Findings found = rs::assess(inv);
    bool stillWrong = false;
    for (const rs::Finding& x : found.items) { stillWrong = stillWrong || (x.family == rs::kFamilyRtl && x.kind == rs::Kind::WrongDriver); }
    std::lock_guard<std::mutex> lk(m_);
    if (!stillWrong) {
        phase_ = Phase::Run;   // the driver shows: open it and listen, with nothing pressed
        return;
    }
    if (now < retestUntil_) { return; }
    if (installForOther_) {
        installForOther_ = false;
        snap_.installNote = tr("Windows installed the driver, but the radio does not show it yet.");
        phase_ = Phase::Run;
        ++snap_.generation;
        return;
    }
    // Windows said it installed the driver and the radio still does not show it: say so in plain words.
    const bool reboot = lastInstall_.reboot;
    setPhaseSnapshot(Verdict::InstallFailed);
    snap_.title = tr("The driver could not be installed");
    snap_.subtitle = reboot ? std::string(tr("Windows installed the driver and wants a restart before the radio can be used."))
                            : std::string(tr("Windows installed the driver, but the radio does not show it yet."));
    setRow(snap_.rows, RowId::Driver, RowState::Failed, tr("Not showing yet"));
    setRow(snap_.rows, RowId::Opens, RowState::Waiting);
    setRow(snap_.rows, RowId::Receives, RowState::Waiting);
    snap_.panelTitle = tr("Your radio will not work until this is fixed");
    snap_.panelText = reboot ? std::string(tr("Restart the computer. FoxSDR asks again every time it starts."))
                             : std::string(tr("Unplug the radio and plug it back in, or restart the computer. FoxSDR asks again every time it starts."));
    snap_.watching = true;
    phase_ = Phase::Watch;
    rebuildOffers();
    ++snap_.settledRuns;
}

void RadioCheck::step() {
    Phase phase;
    int flag = -1;
    {
        std::lock_guard<std::mutex> lk(m_);
        std::vector<Button> presses;
        presses.swap(pending_);
        for (const Button b : presses) { applyPress(b); }
        if (installForIndex_ >= 0 && installForIndex_ < static_cast<int>(snap_.radios.size()) && phase_ != Phase::Finished) {
            installTarget_ = snap_.radios[static_cast<std::size_t>(installForIndex_)].radio.installTarget;
            installForOther_ = snap_.verdict == Verdict::Ready || snap_.verdict == Verdict::NoSignal;
            snap_.installNote.clear();
            phase_ = Phase::Install;
        }
        installForIndex_ = -1;
        phase = phase_;
        flag = flagToSet_;
        flagToSet_ = -1;
    }
    if (flag >= 0 && h_.persistNotReady) { h_.persistNotReady(flag == 1); }
    switch (phase) {
    case Phase::Idle:
    case Phase::Finished: return;
    case Phase::Run:
        if (h_.platform == Platform::Linux) { runLinuxCheck(); } else { runCheck(); }
        break;
    case Phase::Install: doInstall(); break;
    case Phase::Retest: doRetest(); break;
    case Phase::Watch: {
        const std::int64_t now = h_.nowMs ? h_.nowMs() : 0;
        bool force = false;
        {
            std::lock_guard<std::mutex> lk(m_);
            force = changed_;
            if (!force && now - lastPoll_ < kWatchIntervalMs) { return; }
            lastPoll_ = now;
        }
        std::string sig;
        if (h_.platform == Platform::Linux) {
            LinuxInventory li;
            if (h_.linuxInventory) { li = h_.linuxInventory(); }
            sig = signatureOf(li);
        } else {
            rs::Inventory inv;
            if (h_.inventory) { inv = h_.inventory(); }
            sig = signatureOf(inv);
        }
        std::lock_guard<std::mutex> lk(m_);
        if (force || sig != lastSignature_) { phase_ = Phase::Run; }
        break;
    }
    }
    // A flag a run itself decided (a ready radio clears it).
    int after = -1;
    {
        std::lock_guard<std::mutex> lk(m_);
        after = flagToSet_;
        flagToSet_ = -1;
    }
    if (after >= 0 && h_.persistNotReady) { h_.persistNotReady(after == 1); }
}

}  // namespace cascade::core::setupcheck
