// setup_host.cpp - see setup_host.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_host.hpp"
#include "core/setup_look.hpp"
#include "core/thread_beats.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>

#include "core/config.hpp"
#include "core/countries.hpp"
#include "core/first_sound.hpp"   // systemCountry: where the country list opens
#include "core/i18n.hpp"
#include "core/package_identity.hpp"
#include "core/plugin_repo.hpp"
#include "core/utf8_text.hpp"
#include "core/window_handover.hpp"

namespace cascade::core::setup {

namespace {

using cascade::i18n::tr;
namespace sc = cascade::core::setupcheck;
namespace fs = std::filesystem;

// THE TWO SENTENCES OF THE LOCATION SCREEN that are drafts the owner has not read. The privacy line is SM1's kLocationPrivacyDraft (the one place the approved text goes); this is the other.
const char* locationSubtitleDraft() { return tr("So FoxSDR can show aircraft near you, your local airport and satellite pass times."); }

// A small drawing set the window knows by number.
enum Icon { kNone = 0, kDown = 1, kWarn = 2, kUsb = 3, kAnt = 4, kLock = 5, kRing = 6, kSpk = 7, kPin = 8, kCheck = 9 };

std::string fmt1(const char* f, int a) {
    std::string out;
    cascade::core::formatUtf8(out, f, a);
    return out;
}
std::string fmt2(const char* f, int a, int c) {
    std::string out;
    cascade::core::formatUtf8(out, f, a, c);
    return out;
}
std::string fmtS(const char* f, const std::string& a) {
    std::string out;
    cascade::core::formatUtf8(out, f, a.c_str());
    return out;
}

bool isLink(sc::Button b) {
    return b == sc::Button::DontHaveRadio || b == sc::Button::OpenWithoutRadio || b == sc::Button::CarryOn || b == sc::Button::NotNow;
}

int rowStateOf(sc::RowState s) {
    switch (s) {
    case sc::RowState::Waiting: return 0;
    case sc::RowState::Testing: return 1;
    case sc::RowState::Good: return 2;
    case sc::RowState::NeedsAction: return 3;
    case sc::RowState::Failed: return 4;
    }
    return 0;
}

int toneOfEntry(sc::EntryStatus s) {
    switch (s) {
    case sc::EntryStatus::Ready: return 1;
    case sc::EntryStatus::NoSignal:
    case sc::EntryStatus::NeedsFoxSdrDriver:
    case sc::EntryStatus::NeedsMakerSoftware:
    case sc::EntryStatus::NeedsStep:
    case sc::EntryStatus::Busy: return 2;
    case sc::EntryStatus::OpenFailed:
    case sc::EntryStatus::NotListed: return 3;
    }
    return 2;
}

std::string lowerOf(std::string s) {
    for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    return s;
}

// What a recorded install answers when the flow asks again: the same answers the worker got, in the same order.
class ReplayPort : public PluginInstallPort {
public:
    explicit ReplayPort(const std::map<std::string, InstallResult>& r) : r_(r) {}
    InstallResult install(const PluginCatalogEntry& e, const std::string&) override {
        const auto it = r_.find(e.id);
        if (it != r_.end()) { return it->second; }
        InstallResult miss;
        miss.error = "not attempted";
        return miss;
    }
private:
    const std::map<std::string, InstallResult>& r_;
};

}  // namespace

const char* screenName(Screen s) {
    switch (s) {
    case Screen::Welcome: return "welcome";
    case Screen::Blocked: return "blocked";
    case Screen::Radio: return "radio";
    case Screen::Radios: return "radios";
    case Screen::Sound: return "sound";
    case Screen::Antennas: return "antennas";
    case Screen::Location: return "location";
    case Screen::PluginsAsk: return "plugins-ask";
    case Screen::PluginsChoose: return "plugins-choose";
    case Screen::PluginsInstall: return "plugins-install";
    case Screen::Look: return "look";
    case Screen::Privacy: return "privacy";
    case Screen::Done: return "done";
    case Screen::FixAsk: return "fix-ask";
    }
    return "?";
}

// ---- the join of the two radio models ----------------------------------------------------------------------------------------------------------------------------------------
RadioVerdict mapVerdict(sc::Verdict v) {
    switch (v) {
    case sc::Verdict::Ready: return RadioVerdict::Ready;
    case sc::Verdict::NoRadio: return RadioVerdict::NoRadio;
    case sc::Verdict::DriverNeeded: return RadioVerdict::DriverMissing;
    case sc::Verdict::InstallFailed: return RadioVerdict::DriverInstallFailed;
    case sc::Verdict::MakerSoftware: return RadioVerdict::NeedsMakerSoftware;
    case sc::Verdict::LinuxStep: return RadioVerdict::NeedsMakerSoftware;
    case sc::Verdict::Busy: return RadioVerdict::Busy;
    case sc::Verdict::NoSignal: return RadioVerdict::NoSignal;
    case sc::Verdict::OpenFailed: return RadioVerdict::OpenFailed;
    case sc::Verdict::CannotCheck: return RadioVerdict::OpenFailed;
    case sc::Verdict::Checking:
    case sc::Verdict::Installing:
    case sc::Verdict::Retesting: return RadioVerdict::NotChecked;
    }
    return RadioVerdict::NotChecked;
}

std::string driverWordForFamily(const std::string& family) {
    if (family == "usrp" || family == "lime") { return "soapy"; }
    return family;   // rtlsdr, airspy, airspyhf, hackrf, sdrplay, hydrasdr, mirisdr, aor, icr8600: the radiosetup families are the config's source kinds
}

std::vector<std::string> radioIdsFor(const std::vector<sc::RadioEntry>& radios) {
    std::vector<std::string> ids;
    std::map<std::string, int> seen;
    for (const sc::RadioEntry& e : radios) {
        char base[96];
        std::snprintf(base, sizeof(base), "%s:%04x:%04x", e.radio.family.c_str(), static_cast<unsigned>(e.radio.vid), static_cast<unsigned>(e.radio.pid));
        const int n = seen[base]++;
        ids.push_back(std::string(base) + ":" + std::to_string(n));
    }
    return ids;
}

RadioStatus statusFromSnapshot(const sc::Snapshot& s) {
    RadioStatus st;
    st.verdict = mapVerdict(s.verdict);
    if (s.verdict == sc::Verdict::Busy) {
        for (const sc::RadioEntry& e : s.radios) {
            if (e.status == sc::EntryStatus::Busy) { st.holder = e.text; break; }
        }
    }
    const std::vector<std::string> ids = radioIdsFor(s.radios);
    for (std::size_t i = 0; i < s.radios.size(); ++i) {
        const sc::RadioEntry& e = s.radios[i];
        RadioCandidate c;
        c.id = ids[i];
        c.name = e.radio.name;
        c.driver = driverWordForFamily(e.radio.family);
        c.usable = e.usable();
        c.profile = c.driver.empty() ? noRadioProfile() : radioProfileForDriver(c.driver);
        if (!c.profile.present) { c.profile.present = true; }
        st.radios.push_back(std::move(c));
    }
    if (s.selected >= 0 && s.selected < static_cast<int>(ids.size())) { st.selectedId = ids[static_cast<std::size_t>(s.selected)]; }
    return st;
}

// Place mode with no engine: the position into the settings file.
static bool savePositionToFile(const std::string& configPath, double latDeg, double lonDeg) {
    AppConfig cfg;
    std::string err;
    if (!ConfigStore::load(configPath, cfg, err)) { cfg = AppConfig{}; err.clear(); }
    cfg.rxPositionSet = true;
    cfg.rxLatDeg = latDeg;
    cfg.rxLonDeg = lonDeg;
    return ConfigStore::save(configPath, cfg, err);
}

// ---- the end ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------
FinishResult applyFinish(const SetupOutcome& o, const FinishPorts& ports) {
    FinishResult r;
    r.done = true;
    r.look = o.look;
    const LaunchTarget t = launchTargetFor(o.look, ports.storePackage);
    r.program = t.program;
    r.lookHonoured = t.lookHonoured;
    r.classic = t.program == handover::programName(handover::Window::Legacy);
    r.playing = o.radio == RadioOutcome::Working || o.radio == RadioOutcome::WorkingNoSignal;

    // the settings: the running engine's own way when the program has one; else the file beside it
    if (ports.applyToEngine) {
        r.configSaved = ports.applyToEngine(o);
    } else if (!ports.configPath.empty() && !o.applyUsageReports && !o.applyRadio && !o.location.positionSet) {
        r.configSaved = true;   // an existing person who changed nothing: their file is left exactly as it is
    } else if (!ports.configPath.empty()) {
        AppConfig cfg;
        std::string err;
        if (!ConfigStore::load(ports.configPath, cfg, err)) { cfg = AppConfig{}; err.clear(); }   // a new profile has no file yet: the defaults, with the answers on top
        applyOutcomeToConfig(o, &cfg);
        r.configSaved = ConfigStore::save(ports.configPath, cfg, err);
    }
    if (!r.configSaved && (ports.applyToEngine || !ports.configPath.empty())) { r.note = tr("Your answers could not be saved. FoxSDR opens with its usual settings."); }

    // the look: ONE writer for its three stores (core/setup_look.hpp): AppConfig::uiLook, SV1's saved Simple choice, and the hand-over's remembered window (Classic = Legacy)
    LookPorts lp;
    lp.configPath = ports.configPath;
    lp.saveUiLook = ports.saveUiLook;
    lp.saveViewChoice = ports.saveViewChoice;
    lp.saveWindowChoice = ports.saveWindowChoice;
    const bool keptAnywhere = o.applyLook && (!ports.configPath.empty() || ports.saveUiLook || ports.saveViewChoice);   // a hermetic run keeps nothing and says nothing
    r.faceSaved = o.applyLook ? setLook(o.look, lp).ok() : true;   // the look they already have stays as it is stored
    if (keptAnywhere && !r.faceSaved && r.note.empty()) { r.note = tr("Your look could not be kept. FoxSDR opens in its usual window."); }
    return r;
}

bool fixSheetDue(const fs::path& settingsDir, const sc::FixOfferInputs& in) {
    if (setupNeed(settingsDir) != SetupNeed::NotNeeded) { return false; }   // a profile that still needs the whole setup has no sheet
    return sc::shouldOfferFix(in);
}

namespace {
// What the Radio step calls a saved radio, from the config's source kind alone: never the saved arguments, which can hold a serial number or an address.
std::string savedRadioName(const std::string& kind) {
    struct N { const char* kind; const char* name; };
    static constexpr N kNames[] = {{"rtlsdr", "RTL-SDR"}, {"airspy", "Airspy"}, {"airspyhf", "Airspy HF+"}, {"hackrf", "HackRF"}, {"sdrplay", "SDRplay"}, {"hydrasdr", "HydraSDR"},
                                   {"mirisdr", "Mirics"}, {"aor", "AOR"}, {"icr8600", "Icom IC-R8600"}, {"rtltcp", "rtl_tcp"}, {"hpsdr", "openHPSDR"}, {"soapy", "SoapySDR"}};
    for (const N& n : kNames) { if (kind == n.kind) { return n.name; } }
    if (kind == "file") { return tr("Recording"); }
    if (kind == "soundcard") { return tr("Sound card"); }
    return kind;
}
}  // namespace

bool readCurrentSettings(const std::string& configPath, const std::string& pluginsDir, const std::function<bool(const std::string&)>& simpleViewOn, bool handedFromClassic,
                         CurrentSettings& out) {
    out = CurrentSettings{};
    if (configPath.empty()) { return false; }
    AppConfig cfg;
    std::string err;
    if (!ConfigStore::load(configPath, cfg, err)) {   // a file that cannot be read says nothing about their choice: shown as off, and nothing is written over it
        cfg = AppConfig{};
        cfg.telemetryEnabled = false;
    }
    if (cfg.sourceKind != "siggen") { out.sourceKind = cfg.sourceKind; }
    out.radioName = out.sourceKind.empty() ? std::string() : savedRadioName(out.sourceKind);
    out.positionSet = cfg.rxPositionSet && validPosition(cfg.rxLatDeg, cfg.rxLonDeg);
    if (out.positionSet) { out.latDeg = cfg.rxLatDeg; out.lonDeg = cfg.rxLonDeg; }
    out.usageReports = cfg.telemetryEnabled;
    if (handedFromClassic || handover::readChoice(configPath) == handover::Window::Legacy) { out.look = Look::Classic; }
    else if (simpleViewOn && simpleViewOn(cfg.view3d)) { out.look = Look::Simple; }
    else { out.look = Look::Standard; }
    if (!pluginsDir.empty()) {
        PluginInventory inv;
        (void)PluginRepo::loadInventory(pluginsDir, inv, err, nullptr);   // reads only
        for (const InstalledPlugin& p : inv.plugins) { if (!p.missingFromDisk) { out.installedIds.push_back(p.id); } }
        out.unmanagedFiles = inv.unmanaged;
    }
    return true;
}

void SetupHost::noteClosed() {
    if (mode_ == Mode::Setup && offering()) { (void)markSetupOffered(p_.settingsDir); }
    else { keepLookOnClose(); }
}

// A NEW PERSON WHO CLOSES THE SETUP still gets a main window: in the look the Look page offers (flow_.look(): Simple until another is picked there). Nothing is written over a look chosen since by
// other means (the window's own mode key, between two starts), and nothing for Classic: that is another program's window, the next start would open it, and the setup would never resume.
void SetupHost::keepLookOnClose() {
    if (mode_ != Mode::Setup || flow_.origin() != Origin::NewProfile || flow_.blocked() || flow_.finished() || flow_.look() == Look::Classic) { return; }
    const std::string& path = p_.finish.configPath;
    if (!lookPicked_ && !path.empty() && !readLookStoresFromFiles(path).uiLook.empty()) { return; }
    LookPorts lp;
    lp.configPath = path;
    lp.saveUiLook = p_.finish.saveUiLook;
    lp.saveViewChoice = p_.finish.saveViewChoice;
    lp.saveWindowChoice = p_.finish.saveWindowChoice;
    (void)setLook(flow_.look(), lp);
}

bool SetupHost::radioToRestore() const {
    if (flow_.current() == nullptr || !checkRan_) { return false; }
    if (!flow_.finished()) { return true; }
    const SetupOutcome o = flow_.outcome();
    return !(o.applyRadio && (o.radio == RadioOutcome::Working || o.radio == RadioOutcome::WorkingNoSignal) && !o.radioId.empty());
}

void SetupHost::dropCheck() {
    std::lock_guard<std::mutex> lk(cm_);
    check_.reset();
}

// ---- the host ------------------------------------------------------------------------------------------------------------------------------------------------------------------------
// ---- the sound page's rows ------------------------------------------------------------------------------------------------------------------------------------------
namespace {

// The default row chooses what follows Windows' default (the old interface's mapper), so the mapper needs no row of its own. false: the default row pins the device that was
// the default, and the mapper keeps its row.
constexpr bool kDefaultRowFollows = true;
constexpr std::size_t kOldNameLetters = 31;   // the old interface's longest name (UTF-16 units: MAXPNAMELEN less its end)

std::size_t utf16Units(const std::string& utf8) {
    std::size_t n = 0;
    for (const unsigned char c : utf8) {
        if ((c & 0xC0u) != 0x80u) { n += c >= 0xF0u ? 2u : 1u; }
    }
    return n;
}

// A name shorter than the limit is the whole name; one at the limit may be the start of a longer one.
bool sameOutput(const std::string& old, const std::string& whole) {
    return utf16Units(old) >= kOldNameLetters ? whole.compare(0, old.size(), old) == 0 : whole == old;
}

}  // namespace

SoundRows soundRowsFor(const SoundPort::Outputs& o) {
    const int n = static_cast<int>(o.names.size());
    const auto iface = [&](int i) { return o.iface.size() == o.names.size() ? o.iface[static_cast<std::size_t>(i)] : SoundPort::kSoundOther; };
    const auto name = [&](int i) -> const std::string& { return o.names[static_cast<std::size_t>(i)]; };
    const int mapper = o.mapper >= 0 && o.mapper < n ? o.mapper : -1;
    std::vector<int> wholeOf(static_cast<std::size_t>(n), -1);   // old-interface device -> its newer twin
    std::vector<int> claims(static_cast<std::size_t>(n), 0);
    for (int i = 0; i < n; ++i) {
        if (i == mapper || iface(i) != SoundPort::kSoundOld) { continue; }
        int fits = 0, found = -1;
        for (int w = 0; w < n; ++w) {
            if (iface(w) == SoundPort::kSoundNew && sameOutput(name(i), name(w))) { ++fits; found = w; }
        }
        if (fits == 1) {
            wholeOf[static_cast<std::size_t>(i)] = found;
            ++claims[static_cast<std::size_t>(found)];
        }
    }
    for (int i = 0; i < n; ++i) {   // two old names that fit one whole name: neither is it
        int& w = wholeOf[static_cast<std::size_t>(i)];
        if (w >= 0 && claims[static_cast<std::size_t>(w)] > 1) { w = -1; }
    }
    const int def = o.windowsDefault >= 0 && o.windowsDefault < n ? o.windowsDefault : -1;
    const bool follows = kDefaultRowFollows && mapper >= 0 && def >= 0 && def != mapper && iface(def) == SoundPort::kSoundOld;
    std::vector<bool> shown(static_cast<std::size_t>(n), false);
    for (int i = 0; i < n; ++i) {
        if (const int w = wholeOf[static_cast<std::size_t>(i)]; w >= 0) { shown[static_cast<std::size_t>(w)] = true; }   // shown by its old twin's row
    }
    SoundRows out;
    for (int i = 0; i < n; ++i) {
        if (shown[static_cast<std::size_t>(i)] || (follows && i == mapper)) { continue; }
        const int w = wholeOf[static_cast<std::size_t>(i)];
        SoundRow row{w >= 0 ? name(w) : name(i), name(i), i};
        if (i == def) {
            out.windowsDefault = static_cast<int>(out.rows.size());
            if (follows) {
                row.apply = name(mapper);
                row.play = mapper;
            }
        }
        out.rows.push_back(std::move(row));
    }
    return out;
}

SetupHost::SetupHost(HostPorts ports, Mode mode)
    : p_(std::move(ports)), mode_(mode), flow_(p_.settingsDir, p_.origin == Origin::NewProfile && mode == Mode::Sheet ? Origin::Rerun : p_.origin, p_.guard) {
    if (mode_ == Mode::Sheet) {
        valid_ = true;
        sheetAsk_ = true;
        check_ = std::make_shared<sc::RadioCheck>(p_.radioHooks, sc::RadioCheck::Mode::Sheet);
        if (!p_.settingsDir.empty()) { (void)sc::markFixAsked(p_.settingsDir, p_.today); }   // asked: at most once a day, whatever the answer
        return;
    }
    if (mode_ == Mode::Place) {
        // the place entry alone: the flow is only the holder of the country / town / position answers (prefilled from the last setup); no step is shown, none is finished
        valid_ = SetupFlow::open(p_.settingsDir, Origin::Rerun, RunGuard::Ok, flow_);
        flow_.keepNothing();
        return;
    }
    valid_ = SetupFlow::open(p_.settingsDir, p_.origin, p_.guard, flow_);
    if (!valid_) { return; }
    if (flow_.blocked()) { return; }
    if (p_.current && p_.origin != Origin::NewProfile) {
        flow_.startFrom(*p_.current);
        // nothing is written while they look: the check's "not ready" flag is held until they finish
        persistNotReady_ = p_.radioHooks.persistNotReady;
        p_.radioHooks.persistNotReady = [this](bool b) { notReady_ = b ? 1 : 0; };
    }
    if (!p_.loadCatalogue) {
        flow_.setPluginData(p_.data, p_.catalogue, p_.catalogueAvailable);
        catalogueApplied_ = true;
    }
    welcome_ = p_.origin != Origin::Rerun && !flow_.resumed();
    if (!welcome_) { syncStep(); }
}

SetupHost::~SetupHost() {
    if (installThread_.joinable()) { installThread_.join(); }
    if (p_.sound) { p_.sound->stopTune(); }
}

std::shared_ptr<sc::RadioCheck> SetupHost::cur() const {
    std::lock_guard<std::mutex> lk(cm_);
    return check_;
}

void SetupHost::startCheck() {
    auto fresh = std::make_shared<sc::RadioCheck>(p_.radioHooks, mode_ == Mode::Sheet ? sc::RadioCheck::Mode::Sheet : sc::RadioCheck::Mode::Setup);
    fedRuns_ = 0;
    installPending_ = false;
    preselected_ = false;
    checkRan_ = true;
    adapter_ = RadioCheckAdapter();
    fresh->start();
    {
        std::lock_guard<std::mutex> lk(cm_);
        check_ = std::move(fresh);
    }
}

// The one place every screen is entered from (where counting would hook in; nothing is counted or sent).
void SetupHost::syncStep() {
    const Step now = flow_.step();
    if (stepSeen_ && now == lastStep_) { return; }
    const Step before = lastStep_;
    const bool seen = stepSeen_;
    lastStep_ = now;
    stepSeen_ = true;
    if (seen && before == Step::Sound && p_.sound) { p_.sound->stopTune(); }
    if (now == Step::Radio && !flow_.radioKept()) { startCheck(); }
    if (now == Step::Plugins && p_.loadCatalogue && !catalogueApplied_ && catState_.load() == 0) { catState_ = 1; }
    if (now == Step::Sound && p_.sound) {
        soundRows_ = soundRowsFor(p_.sound->outputs());
        windowsDefault_ = soundRows_.windowsDefault;
        std::vector<std::string> titles;
        for (const SoundRow& r : soundRows_.rows) { titles.push_back(r.title); }
        flow_.setSoundOutputs(titles, windowsDefault_);
        soundTried_ = false;
        soundMoved_ = false;
        if (!flow_.soundOutputs().empty() && !flow_.soundHeard() && !flow_.soundKept()) { playRow(flow_.soundIndex()); }
    }
    ++gen_;
}

void SetupHost::step() {
    if (auto c = cur()) { c->step(); }
}

std::string SetupHost::soundApplyName(const std::string& title) {
    // A run resumed past the Sound step has not listed the outputs yet.
    if (soundRows_.rows.empty() && p_.sound) { soundRows_ = soundRowsFor(p_.sound->outputs()); }
    const int at = flow_.soundIndex();
    if (at >= 0 && at < static_cast<int>(soundRows_.rows.size()) && soundRows_.rows[static_cast<std::size_t>(at)].title == title) { return soundRows_.rows[static_cast<std::size_t>(at)].apply; }
    for (const SoundRow& r : soundRows_.rows) {
        if (r.title == title) { return r.apply; }
    }
    return title;
}

void SetupHost::playRow(int row) {
    if (p_.sound && row >= 0 && row < static_cast<int>(soundRows_.rows.size())) { p_.sound->playTune(soundRows_.rows[static_cast<std::size_t>(row)].play); }
}

void SetupHost::deviceChanged() {
    if (auto c = cur()) { c->deviceChanged(); }
}

void SetupHost::runCatalogueLoad() {
    int expected = 1;
    if (!p_.loadCatalogue || !catState_.compare_exchange_strong(expected, 2)) { return; }
    std::vector<PluginCatalogEntry> got;
    bool ok = false;
    try { ok = p_.loadCatalogue(got); } catch (...) { ok = false; }
    {
        std::lock_guard<std::mutex> lk(im_);
        loaded_ = std::move(got);
        loadedOk_ = ok;
    }
    catState_ = 3;
}

void SetupHost::feedFlow() {
    const auto chk = cur();
    if (!chk) { return; }
    sc::Snapshot s = chk->snapshot();
    if (s.settledRuns == fedRuns_) { return; }
    fedRuns_ = s.settledRuns;
    // the radio they have is the one selected when it is among those found
    if (const CurrentSettings* now = flow_.current(); now && now->hasRadio() && !preselected_ && !s.radios.empty()) {
        for (std::size_t i = 0; i < s.radios.size(); ++i) {
            if (s.radios[i].usable() && driverWordForFamily(s.radios[i].radio.family) == now->sourceKind) {
                (void)chk->selectRadio(static_cast<int>(i));
                s = chk->snapshot();
                preselected_ = true;
                break;
            }
        }
    }
    adapter_.settle(s);
    ++gen_;
    if (mode_ != Mode::Setup || flow_.step() != Step::Radio) { return; }
    const RadioVerdict last = flow_.radioStatus().verdict;
    if (installPending_ && (last == RadioVerdict::DriverMissing || last == RadioVerdict::DriverInstallFailed)) {
        (void)flow_.runDriverInstall(adapter_);
    } else {
        (void)flow_.runRadioCheck(adapter_);
    }
    installPending_ = false;
}

void SetupHost::poll() {
    feedFlow();
    if (catState_.load() == 3 && !catalogueApplied_) {
        std::vector<PluginCatalogEntry> got;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lk(im_);
            got = loaded_;
            ok = loadedOk_;
        }
        flow_.setPluginData(p_.data, std::move(got), ok);
        catalogueApplied_ = true;
        ++gen_;
    }
    if (installFinished_.load() && installStarted_ && !flow_.pluginsInstalledDone()) {
        if (installThread_.joinable()) { installThread_.join(); }
        std::map<std::string, InstallResult> results;
        {
            std::lock_guard<std::mutex> lk(im_);
            results = results_;
        }
        ReplayPort replay(results);
        (void)flow_.installChosen(replay, p_.pluginsDir);
        installRunning_ = false;
        ++gen_;
    }
    syncStep();
}

std::vector<std::string> SetupHost::chosenPluginIds() {
    std::vector<std::string> ids;
    if (flow_.pluginChoice() == PluginChoice::InstallAll) { ids = flow_.fit().installAllIds(); }
    else if (flow_.pluginChoice() == PluginChoice::Choose) { ids = flow_.tickedPlugins(); }
    // What they already have is theirs: never downloaded again (0.99.122). This list is what the download worker takes.
    ids.erase(std::remove_if(ids.begin(), ids.end(), [this](const std::string& id) { return flow_.isInstalled(id); }), ids.end());
    return ids;
}

namespace {
// Records every answer the real port gives and the progress, so the window can draw it and the flow can be told it afterwards.
class RecordingPort : public PluginInstallPort {
public:
    RecordingPort(PluginInstallPort& real, std::function<void(const std::string& id, int state, const InstallResult*)> note) : real_(real), note_(std::move(note)) {}
    InstallResult install(const PluginCatalogEntry& e, const std::string& dir) override {
        note_(e.id, 1, nullptr);
        InstallResult r = real_.install(e, dir);
        note_(e.id, r.ok ? 2 : 3, &r);
        return r;
    }
private:
    PluginInstallPort& real_;
    std::function<void(const std::string&, int, const InstallResult*)> note_;
};
}  // namespace

void SetupHost::startPluginInstall() {
    if (installStarted_ || !p_.plugins) { return; }
    const std::vector<std::string> ids = chosenPluginIds();
    installStarted_ = true;
    installFinished_ = false;
    installRunning_ = true;
    {
        std::lock_guard<std::mutex> lk(im_);
        progress_.clear();
        results_.clear();
        for (const std::string& id : ids) {
            InstallProgress pr;
            pr.id = id;
            for (const PluginCatalogEntry& c : p_.catalogue) { if (c.id == id) { pr.name = c.name; } }
            if (pr.name.empty()) { pr.name = id; }
            progress_.push_back(pr);
        }
    }
    const std::vector<PluginCatalogEntry> catalogue = p_.catalogue;
    const std::string dir = p_.pluginsDir;
    std::shared_ptr<PluginInstallPort> real = p_.plugins;
    installThread_ = std::thread([this, ids, catalogue, dir, real] {
        // THE HEARTBEAT (core/thread_beats.hpp): this worker loops over the ticked plugins and each install waits on the network and the disk, so it is a worker the watchdog
        // names if it stops. The install kind is used (budget ten minutes): a plugin's download on a slow line is legitimately long, and a beat comes at every state change.
        cascade::core::beats::Registration beat(cascade::core::beats::kThreadDriverInstall);
        beat.beat("plugin-install");
        RecordingPort rec(*real, [this, &beat](const std::string& id, int state, const InstallResult* r) {
            beat.beat("plugin-install");
            std::lock_guard<std::mutex> lk(im_);
            for (InstallProgress& pr : progress_) { if (pr.id == id) { pr.state = state; } }
            if (r != nullptr) { results_[id] = *r; }
        });
        (void)installPlugins(rec, catalogue, ids, dir);
        installFinished_ = true;
    });
}

bool SetupHost::tryWayOn(RadioWay way) {
    if (flow_.takeWayOn(way)) { return true; }
    // The model did not accept a way the check offered. The person must never be trapped by two models counting differently: tell the flow once more what the check settled on (one more
    // completed check), and ask again. (A test holds that this is never needed: the two agree on every verdict.)
    (void)flow_.runRadioCheck(adapter_);
    return flow_.takeWayOn(way);
}

std::string SetupHost::chosenRadioId() const {
    if (flow_.current() != nullptr) { return std::string(); }   // an existing person's radio is put back, never replaced by what the check tried
    const auto chk = cur();
    if (!chk) { return std::string(); }
    const sc::Snapshot s = chk->snapshot();
    if (s.verdict != sc::Verdict::Ready && s.verdict != sc::Verdict::NoSignal) { return std::string(); }
    const std::vector<std::string> ids = radioIdsFor(s.radios);
    if (s.selected < 0 || s.selected >= static_cast<int>(ids.size())) { return std::string(); }
    return ids[static_cast<std::size_t>(s.selected)];
}

bool SetupHost::radiosListed() const {
    if (flow_.radioKept()) { return false; }
    const auto chk = cur();
    return chk && chk->snapshot().radios.size() >= 2;
}

Screen SetupHost::screen() const {
    if (mode_ == Mode::Place) { return Screen::Location; }
    if (mode_ == Mode::Sheet) { return sheetAsk_ ? Screen::FixAsk : (radiosListed() ? Screen::Radios : Screen::Radio); }
    if (flow_.blocked()) { return Screen::Blocked; }
    if (welcome_) { return Screen::Welcome; }
    switch (flow_.step()) {
    case Step::Radio: return radiosListed() ? Screen::Radios : Screen::Radio;
    case Step::Sound: return Screen::Sound;
    case Step::Antennas: return Screen::Antennas;
    case Step::Location: return Screen::Location;
    case Step::Plugins:
        if (installStarted_ || (flow_.pluginsInstalledDone() && flow_.pluginChoice() != PluginChoice::None)) { return Screen::PluginsInstall; }
        return flow_.pluginChoice() == PluginChoice::Choose ? Screen::PluginsChoose : Screen::PluginsAsk;
    case Step::Look: return Screen::Look;
    case Step::Privacy: return Screen::Privacy;
    case Step::Done: return Screen::Done;
    }
    return Screen::Welcome;
}

ViewButton SetupHost::button(const std::string& id, const std::string& label, int kind, bool enabled) const {
    ViewButton b;
    b.id = id;
    b.label = label;
    b.kind = kind;
    b.enabled = enabled;
    return b;
}

// ---- the views -------------------------------------------------------------------------------------------------------------------------------------------------------------------------
// Every step, in one list: what setup will do for a new person, what they have now for an existing one.
void SetupHost::buildWelcome(SetupView& v) {
    const CurrentSettings* now = offering() ? flow_.current() : nullptr;
    v.title = now ? tr("FoxSDR now has a setup") : tr("Welcome to FoxSDR");
    v.subtitle = now ? tr("Your settings are already filled in. Look through them, or skip and keep everything as it is.")
                     : tr("A few quick steps and you'll be listening. It takes about two minutes.");
    auto row = [&v](const char* id, const char* title, const std::string& sub, int icon) {
        ViewItem it;
        it.id = id;
        it.title = tr(title);
        it.sub = sub;
        it.icon = icon;
        v.items.push_back(std::move(it));
    };
    std::string place = tr("Not set yet");
    if (now && now->positionSet) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%.2f, %.2f", now->latDeg, now->lonDeg);
        place = buf;
    }
    const Look l = flow_.look();
    row("radio", FOX_TR_NOOP("Your radio"), now ? (now->hasRadio() ? now->radioName : std::string(tr("No radio yet"))) : std::string(tr("We check it and fix the driver")), kUsb);
    row("sound", FOX_TR_NOOP("Sound"), now ? tr("The Windows default") : tr("Can you hear the test sound?"), kSpk);
    row("ant", FOX_TR_NOOP("Your antennas"), now ? tr("Not set yet") : tr("Tick the ones that look like yours"), kAnt);
    row("loc", FOX_TR_NOOP("Location"), now ? place : std::string(tr("Roughly where are you?")), kPin);
    row("plug", FOX_TR_NOOP("Your plugins"), now ? fmt1(tr("%d installed"), now->installedCount()) : std::string(tr("Everything that fits, in one click")), kDown);
    row("look", FOX_TR_NOOP("Look"), now ? tr(l == Look::Simple ? FOX_TR_NOOP("Simple") : l == Look::Standard ? FOX_TR_NOOP("Standard") : FOX_TR_NOOP("Classic")) : tr("How should FoxSDR look?"), kRing);
    row("privacy", FOX_TR_NOOP("Privacy"), now ? (now->usageReports ? tr("Usage reports are on") : tr("Usage reports are off")) : tr("Anonymous usage reports"), kLock);
    if (now) { v.buttons.push_back(button("skip", tr("Skip, keep my settings"), 1)); }
    v.buttons.push_back(button("welcome.start", tr("Get started"), 0));
}

// The radio an existing person has, left alone: no check until they ask for one.
void SetupHost::buildKeptRadio(SetupView& v) {
    v.title = tr("Your radio");
    v.subtitle = tr("FoxSDR keeps using this radio. Nothing changes here unless you choose another.");
    v.panel.shown = true;
    v.panel.icon = kUsb;
    v.panel.title = flow_.current()->radioName;
    v.buttons.push_back(button("radio.check", tr("Check or change radio"), 1));
    v.buttons.push_back(button("next", tr("Next"), 0));
}

// While an existing person checks: a way back to the radio they have, and taking a different one says so on the button.
void SetupHost::addKeepChoice(std::vector<ViewButton>& bs, const sc::Snapshot& s) {
    const CurrentSettings* now = flow_.current();
    if (mode_ != Mode::Setup || !now || !now->hasRadio()) { return; }
    const bool other = s.selected >= 0 && s.selected < static_cast<int>(s.radios.size()) && driverWordForFamily(s.radios[static_cast<std::size_t>(s.selected)].radio.family) != now->sourceKind;
    for (ViewButton& b : bs) {
        if (other && b.id == "radio:" + std::to_string(static_cast<int>(sc::Button::Next))) { b.label = tr("Use this radio"); }
    }
    bs.insert(bs.begin(), button("radio.keep", tr("Keep my saved radio"), 2));
}

void SetupHost::buildRadio(SetupView& v) {
    if (flow_.radioKept() && mode_ == Mode::Setup) {
        buildKeptRadio(v);
        return;
    }
    const auto chk = cur();
    if (!chk) { return; }
    const sc::Snapshot s = chk->snapshot();
    v.title = s.title;
    v.subtitle = s.subtitle;
    for (const sc::Row& r : s.rows) { v.rows.push_back({rowStateOf(r.state), r.label, r.text}); }
    if (!s.panelTitle.empty()) {
        v.panel.shown = true;
        v.panel.title = s.panelTitle;
        v.panel.text = s.panelText;
        switch (s.verdict) {
        case sc::Verdict::DriverNeeded: v.panel.tone = 1; v.panel.icon = kDown; break;
        case sc::Verdict::InstallFailed: v.panel.tone = 2; v.panel.icon = kWarn; break;
        case sc::Verdict::MakerSoftware: v.panel.tone = 1; v.panel.icon = kDown; break;
        case sc::Verdict::NoRadio: v.panel.tone = 0; v.panel.icon = kUsb; break;
        case sc::Verdict::NoSignal: v.panel.tone = 1; v.panel.icon = kAnt; break;
        case sc::Verdict::Busy: v.panel.tone = 1; v.panel.icon = kLock; break;
        default: v.panel.tone = 1; v.panel.icon = kWarn; break;
        }
    }
    if (!s.undoLine.empty()) { v.notes.push_back(s.undoLine); }
    if (!s.detail.empty()) { v.notes.push_back(s.detail); }
    if (!s.copyText.empty()) { v.notes.push_back(s.copyText); }
    if (!s.waitingLine.empty()) { v.notes.push_back(s.waitingLine); }
    v.busy = s.verdict == sc::Verdict::Checking || s.verdict == sc::Verdict::Installing || s.verdict == sc::Verdict::Retesting;
    bool hasDont = false;
    for (const sc::Offer& o : s.offers) { hasDont = hasDont || o.button == sc::Button::DontHaveRadio; }
    bool firstPrimary = true;
    std::vector<ViewButton> bs;
    for (const sc::Offer& o : s.offers) {
        int kind = 0;
        if (isLink(o.button)) {
            kind = 2;
        } else if (o.button == sc::Button::CheckAgain && hasDont) {
            kind = 1;
        } else if (!firstPrimary) {
            kind = 1;
        } else {
            firstPrimary = false;
        }
        bs.push_back(button("radio:" + std::to_string(static_cast<int>(o.button)), o.label, kind));
    }
    std::stable_sort(bs.begin(), bs.end(), [](const ViewButton& a, const ViewButton& b) { return a.kind > b.kind; });
    addKeepChoice(bs, s);
    v.buttons = bs;
}

void SetupHost::buildRadios(SetupView& v) {
    const auto chk = cur();
    if (!chk) { return; }
    const sc::Snapshot s = chk->snapshot();
    const std::vector<std::string> ids = radioIdsFor(s.radios);
    int ready = 0;
    for (std::size_t i = 0; i < s.radios.size(); ++i) {
        const sc::RadioEntry& e = s.radios[i];
        ViewItem it;
        it.id = std::to_string(i);
        it.title = e.radio.name.empty() ? std::string(tr("A radio FoxSDR lists")) : e.radio.name;
        it.state = e.text;
        it.tone = toneOfEntry(e.status);
        it.selected = static_cast<int>(i) == s.selected;
        it.enabled = e.usable();
        it.icon = kUsb;
        if (e.usable()) { ++ready; }
        if (e.status == sc::EntryStatus::NeedsFoxSdrDriver && !e.radio.installTarget.empty() && p_.radioHooks.canInstallDriver) {
            it.actionId = "radios.install:" + std::to_string(i);
            it.actionLabel = tr("Install driver");
        }
        v.items.push_back(std::move(it));
    }
    if (s.verdict == sc::Verdict::Ready) {
        v.title = tr("You have more than one radio");
        v.subtitle = tr("Pick the one FoxSDR should use first. You can use the others at any time.");
    } else {
        v.title = s.title;
        v.subtitle = s.subtitle;
    }
    if (!s.installNote.empty()) { v.notes.push_back(s.installNote); }
    if (!s.undoLine.empty() && s.verdict == sc::Verdict::DriverNeeded) { v.notes.push_back(s.undoLine); }
    v.busy = s.verdict == sc::Verdict::Checking || s.verdict == sc::Verdict::Installing || s.verdict == sc::Verdict::Retesting;
    v.footNote = fmt2(tr("%d of %d radios ready"), ready, static_cast<int>(s.radios.size()));
    bool firstPrimary = true;
    std::vector<ViewButton> bs;
    for (const sc::Offer& o : s.offers) {
        if (o.button == sc::Button::InstallDriver) { continue; }   // each radio that needs it has its own
        int kind = 0;
        if (isLink(o.button)) { kind = 2; }
        else if (!firstPrimary) { kind = 1; }
        else { firstPrimary = false; }
        bs.push_back(button("radio:" + std::to_string(static_cast<int>(o.button)), o.label, kind));
    }
    std::stable_sort(bs.begin(), bs.end(), [](const ViewButton& a, const ViewButton& b) { return a.kind > b.kind; });
    addKeepChoice(bs, s);
    v.buttons = bs;
}

void SetupHost::buildPlugins(SetupView& v) {
    if (p_.loadCatalogue && !catalogueApplied_) {   // the catalogue is being read (the worker): nothing to press yet
        v.title = tr("Looking for plugins that fit your setup");
        v.subtitle = tr("This takes a moment.");
        v.busy = true;
        v.canBack = true;
        return;
    }
    const FitResult& fit = flow_.fit();
    const Screen scr = screen();
    if (scr == Screen::PluginsAsk || scr == Screen::PluginsChoose || flow_.pluginChoice() == PluginChoice::Unavailable) {   // what comes by itself, one line each
        if (flow_.streetMapsIncluded()) { v.includedLine = tr("Street maps: included"); }
        if (flow_.aircraftDecoderIncluded()) {
            if (!v.includedLine.empty()) { v.includedLine += "\n"; }
            v.includedLine += tr("Aircraft decoder: included");
        }
    }
    if (flow_.pluginChoice() == PluginChoice::Unavailable) {
        v.title = tr("Plugins");
        v.subtitle = tr("FoxSDR could not reach the plugin store, so there is nothing to install now. You can add plugins later from the plugin store.");
        v.canBack = true;
        v.buttons.push_back(button("next", tr("Next"), 0, flow_.canNext()));
        return;
    }
    if (scr == Screen::PluginsAsk) {
        v.pluginCount = static_cast<int>(fit.installAllCount());
        // THE NUMBER INSIDE THE SENTENCE (0.99.121 join, hand change f): one key holds it ("%d plugins work with your setup"; "%d plugin works with your setup" for one), so a language that changes the word by the number can.
        v.title = v.pluginCount == 1 ? fmt1(tr("%d plugin works with your setup"), v.pluginCount) : fmt1(tr("%d plugins work with your setup"), v.pluginCount);
        const SetupOutcome oc = flow_.outcome();
        const std::string radio = flow_.radioOutcome() == RadioOutcome::None || oc.radioName.empty() ? std::string(tr("No radio yet")) : oc.radioName;
        std::string joined;
        for (const Antenna a : flow_.antennas().items()) { joined += (joined.empty() ? "" : ", ") + std::string(tr(antennaLabel(a))); }
        v.setupLine = joined.empty() ? radio : radio + " - " + joined;
        const bool existing = flow_.current() != nullptr;
        if (existing && v.pluginCount == 0) { v.title = tr("Your plugins"); }
        for (const FitRow& r : fit.rows) {   // what they have comes first
            if (!flow_.isInstalled(r.id)) { continue; }
            ViewItem it;
            it.id = r.id;
            it.title = r.name;
            it.state = tr("Installed");
            it.ticked = true;
            it.tone = 1;
            v.items.push_back(std::move(it));
        }
        for (const FitRow& r : fit.rows) {
            if (flow_.isInstalled(r.id) || (r.group != Group::Works && r.group != Group::Weak)) { continue; }
            if (r.group == Group::Works && !r.ticked) { continue; }   // "Install all" leaves an experimental one out, so it is not listed with a tick
            ViewItem it;
            it.id = r.id;
            it.title = r.name;
            it.group = r.group == Group::Works ? std::string() : std::string(tr("May work weakly"));
            it.dim = r.group == Group::Weak;
            it.ticked = r.ticked;
            v.items.push_back(std::move(it));
        }
        bool notice = false;
        for (const FitRow& r : fit.rows) { notice = notice || r.hasLegalNotice; }
        v.legalLine = tr("What you may listen to differs by country. Each plugin shows its own notice under \"Let me choose\".");
        (void)notice;
        v.canBack = true;
        int n = 0;   // what "Install all" would download: what they have is never downloaded again
        for (const std::string& id : fit.installAllIds()) { n += flow_.isInstalled(id) ? 0 : 1; }
        const std::string all = n == 1 ? std::string(tr("Install all 1")) : fmt1(tr("Install all %d"), n);
        // "0 plugins work with your setup" reads as a fault: a radio and antennas that suit none, or no radio, are not one (0.99.122).
        if (!existing && v.pluginCount == 0) {
            v.title = tr("Choose your plugins");
            v.subtitle = tr("You can add plugins now, or later from the plugin store.");
        }
        if (existing) {
            v.buttons.push_back(button("plug.choose", tr("Let me choose"), 1));
            if (n > 0) { v.buttons.push_back(button("plug.all", all, 1)); }
            v.buttons.push_back(button("next", tr("Next"), 0));
            return;
        }
        if (n == 0) {   // never an "Install all" of nothing: "No plugins" is the main key
            v.buttons.push_back(button("plug.choose", tr("Let me choose"), 1));
            v.buttons.push_back(button("plug.none", tr("No plugins"), 0));
            return;
        }
        v.buttons.push_back(button("plug.none", tr("No plugins"), 2));
        v.buttons.push_back(button("plug.choose", tr("Let me choose"), 1));
        v.buttons.push_back(button("plug.all", all, 0));
        return;
    }
    if (scr == Screen::PluginsChoose) {
        v.title = tr("Choose your plugins");
        v.subtitle = tr("Tick what you want. You can add more later from the plugin store.");
        const auto addRow = [&](const FitRow& r, const std::string& head, bool withReason) {
            ViewItem it;
            it.id = r.id;
            it.title = r.name;
            it.sub = r.summary;
            it.group = head;
            it.ticked = std::find(flow_.tickedPlugins().begin(), flow_.tickedPlugins().end(), r.id) != flow_.tickedPlugins().end();
            if (flow_.isInstalled(r.id)) {
                it.ticked = true;
                it.enabled = false;
                it.state = tr("Installed");
            }
            if (r.hasLegalNotice) { it.tag = tr("Notice"); }
            else if (r.experimental) { it.tag = tr("Experimental"); }
            else if (withReason) { it.tag = r.reason; }
            if (r.needsLocation && it.tag.empty()) { it.tag = tr("Needs your location"); }
            v.items.push_back(std::move(it));
        };
        // THE DATA FILE COULD NOT BE READ: nothing is known about any plugin, so one neutral heading and no reasons (0.99.122).
        const bool judged = p_.data != nullptr && !p_.data->bandIds().empty() && p_.data->reachLoaded();
        if (!judged) {
            std::vector<std::pair<std::string, const FitRow*>> all;
            for (const FitRow& r : fit.rows) { all.emplace_back(lowerOf(r.name), &r); }
            std::stable_sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (const auto& p : all) { addRow(*p.second, tr("Plugins"), false); }
        } else {
            const Group order[] = {Group::Works, Group::Weak, Group::Needs, Group::Choose};
            for (const Group g : order) {
                std::string head;
                switch (g) {
                case Group::Works: head = tr("Works with your antennas"); break;
                case Group::Weak: head = tr("May work weakly"); break;
                case Group::Needs: head = tr("Needs something you don't have yet"); break;
                case Group::Choose: head = tr("Needs your own software or a recording"); break;
                }
                // a plugin whose frequencies are not known needs no software of the person's own: it has a heading of its own, before that one
                if (g == Group::Choose) {
                    for (const FitRow& r : fit.rows) {
                        if (r.group == g && !r.ownSoftware) { addRow(r, tr("Other plugins"), true); }
                    }
                }
                for (const FitRow& r : fit.rows) {
                    if (r.group == g && (g != Group::Choose || r.ownSoftware)) { addRow(r, head, g != Group::Works); }
                }
            }
        }
        const int total = static_cast<int>(fit.rows.size());
        const int sel = static_cast<int>(flow_.tickedPlugins().size());
        v.footNote = fmt2(tr("%d of %d ticked"), sel, total);
        v.canBack = true;
        if (flow_.current() != nullptr && sel == 0) {
            v.buttons.push_back(button("next", tr("Next"), 0));
            return;
        }
        if (sel == 0) {
            v.buttons.push_back(button("plug.none", tr("No plugins"), 0));
            return;
        }
        v.buttons.push_back(button("plug.install", sel == 1 ? std::string(tr("Install 1 selected")) : fmt1(tr("Install %d selected"), sel), 0));
        return;
    }
    // installing / installed
    std::vector<InstallProgress> pr;
    {
        std::lock_guard<std::mutex> lk(im_);
        pr = progress_;
    }
    const bool done = flow_.pluginsInstalledDone();
    const int total = static_cast<int>(pr.size());
    int finished = 0;
    for (const InstallProgress& p : pr) {
        ViewItem it;
        it.id = p.id;
        it.title = p.name;
        if (p.state >= 2) { ++finished; }
        switch (p.state) {
        case 0: it.state = tr("Waiting"); it.icon = kRing; break;
        case 1: it.state = tr("Downloading..."); it.icon = kDown; break;
        case 2: it.state = tr("Installed"); it.tone = 1; it.icon = kCheck; break;
        default: it.state = tr("Could not be installed"); it.tone = 3; it.icon = kWarn; break;
        }
        v.items.push_back(std::move(it));
    }
    v.progress = total > 0 ? static_cast<double>(finished) / total : 1.0;
    if (!done) {
        v.title = total == 1 ? std::string(tr("Installing 1 plugin")) : fmt1(tr("Installing %d plugins"), total);
        v.subtitle = tr("This can take a minute.");
        v.busy = true;
    } else {
        v.title = tr("Your plugins are in place");
        v.subtitle = flow_.installReport().line;
        v.canBack = true;
        v.buttons.push_back(button("next", tr("Next"), 0, flow_.canNext()));
    }
}

SetupView SetupHost::view() {
    SetupView v;
    v.windowTitle = tr("FoxSDR setup");
    v.screen = screen();
    v.generation = gen_;
    v.stepNumber = 0;
    static const char* const kNames[] = {FOX_TR_NOOP("Radio"), FOX_TR_NOOP("Sound"), FOX_TR_NOOP("Antennas"), FOX_TR_NOOP("Location"), FOX_TR_NOOP("Plugins"), FOX_TR_NOOP("Look"), FOX_TR_NOOP("Privacy")};
    if (mode_ == Mode::Setup && !flow_.blocked() && !welcome_ && flow_.step() != Step::Done) {
        v.stepNumber = flow_.stepNumber();
        v.stepName = tr(kNames[v.stepNumber - 1]);
        v.stepLine = fmt2(tr("Step %d of %d"), v.stepNumber, v.stepCount) + ": " + v.stepName;
    }
    v.backLabel = tr("Back");
    v.canBack = mode_ == Mode::Setup && !flow_.blocked() && !welcome_ && flow_.step() != Step::Radio && flow_.step() != Step::Done;

    switch (v.screen) {
    case Screen::Welcome:
        buildWelcome(v);
        break;
    case Screen::Blocked:
        v.title = tr("Setup cannot run here");
        v.subtitle = flow_.blockedLine();
        v.panel.shown = true;
        v.panel.tone = 2;
        v.panel.icon = kLock;
        v.panel.title = tr("Nothing was changed");
        v.panel.text = tr("FoxSDR will open without the setup. You can run it again from the menu.");
        v.buttons.push_back(button("close", tr("Close"), 0));
        break;
    case Screen::FixAsk:
        v.title = sc::fixOfferQuestion();
        v.subtitle = tr("FoxSDR can check your radio again and fix what it can.");
        if (const auto chk = cur()) {   // the four things the check looks at, still waiting: what "yes" does, where 0.99.121 showed an empty page
            for (const sc::Row& r : chk->snapshot().rows) { v.rows.push_back({0, r.label, std::string()}); }   // 0: waiting
        }
        v.buttons.push_back(button("fix.no", sc::fixOfferNo(), 2));
        v.buttons.push_back(button("fix.yes", sc::fixOfferYes(), 0));
        break;
    case Screen::Radio:
        buildRadio(v);
        break;
    case Screen::Radios:
        buildRadios(v);
        break;
    case Screen::Sound: {
        v.title = tr("Can you hear the test sound?");
        v.subtitle = tr("A short tune is playing now. Pick where the sound should come out.");
        const std::vector<std::string>& names = flow_.soundOutputs();
        for (std::size_t i = 0; i < names.size(); ++i) {
            ViewItem it;
            it.id = std::to_string(i);
            it.title = names[i];
            it.selected = static_cast<int>(i) == flow_.soundIndex();
            it.icon = kSpk;
            if (static_cast<int>(i) == windowsDefault_) { it.tag = tr("Windows default"); }
            v.items.push_back(std::move(it));
        }
        if (names.empty()) {
            v.subtitle = tr("FoxSDR found no sound output on this computer. You can carry on and choose one later.");
            v.buttons.push_back(button("next", tr("Next"), 0, flow_.canNext()));
        } else if (flow_.soundKept() && !flow_.soundHeard() && !soundTried_) {
            v.title = tr("Sound");
            v.subtitle = tr("FoxSDR plays through the Windows default output. Press Next to keep it, or pick another.");
            v.buttons.push_back(button("sound.play", tr("Play a test sound"), 1));
            v.buttons.push_back(button("next", tr("Next"), 0, flow_.canNext()));
        } else if (flow_.soundExhausted()) {
            v.subtitle = tr("None of the outputs played a sound you could hear. Check that the volume is up and the speaker or headphone cable is plugged in, then pick an output to try it again. You can also press Next to carry on without sound.");
            v.buttons.push_back(button("next", tr("Next"), 0, flow_.canNext()));
        } else if (flow_.soundHeard()) {
            v.buttons.push_back(button("sound.no", tr("No, I can't hear it"), 1));
            v.buttons.push_back(button("next", tr("Next"), 0, flow_.canNext()));
        } else {
            v.buttons.push_back(button("sound.no", tr("No, I can't hear it"), 1));
            v.buttons.push_back(button("sound.yes", tr("Yes, I can hear it"), 0));
        }
        // after "No": say where the tune went (the highlight alone tells a beginner nothing)
        if (soundMoved_ && !flow_.soundExhausted() && !flow_.soundHeard() && flow_.soundIndex() >= 0 && flow_.soundIndex() < static_cast<int>(names.size())) {
            v.subtitle = fmtS(tr("The tune now plays on %s."), names[static_cast<std::size_t>(flow_.soundIndex())].c_str());
        }
        break;
    }
    case Screen::Antennas: {
        v.title = tr("Which antennas do you have?");
        v.subtitle = tr("Tick every one that looks like yours. You can change this later.");
        for (int i = 0; i < kAntennaCount; ++i) {
            const Antenna a = static_cast<Antenna>(i);
            ViewItem it;
            it.id = std::to_string(i);
            it.title = tr(antennaLabel(a));
            it.sub = tr(antennaBlurb(a));
            it.ticked = flow_.antennas().has(a);
            it.icon = kAnt;
            v.items.push_back(std::move(it));
        }
        const int n = flow_.antennaCount();
        v.footNote = n == 0 ? std::string(flow_.current() ? tr("Leave them empty if you are not sure.") : tr("Tick at least one")) : (n == 1 ? std::string(tr("1 antenna ticked")) : fmt1(tr("%d antennas ticked"), n));
        v.buttons.push_back(button("next", tr("Next"), 0, flow_.canNext()));
        break;
    }
    case Screen::Location: {
        v.title = tr("Roughly where are you?");
        v.subtitle = locationSubtitleDraft();
        for (const Country& c : countries()) { v.countries.push_back(tr(c.name)); }
        const LocationAnswer& l = flow_.location();
        int idx = -1;
        {
            int i = 0;
            for (const Country& c : countries()) {
                if (l.countryCode == c.code) { idx = i; break; }
                ++i;
            }
        }
        v.countryIndex = idx;
        v.countryShowAt = idx;
        if (idx < 0) {   // nothing chosen: the list opens at the country Windows is set to, shown and not chosen
            const std::string here = firstsound::systemCountry();
            int i = 0;
            for (const Country& c : countries()) {
                if (here == c.code) { v.countryShowAt = i; break; }
                ++i;
            }
        }
        v.town = l.town;
        v.privacyLine = tr(kLocationPrivacyDraft);
        if (l.declined) { v.notes.push_back(tr("You chose not to say. Some plugins will ask for your place when they need it.")); }
        const CurrentSettings* have = mode_ == Mode::Setup ? flow_.current() : nullptr;
        if (have && have->positionSet) {
            char buf[48];
            std::snprintf(buf, sizeof(buf), "%.2f, %.2f", have->latDeg, have->lonDeg);
            v.notes.push_back(fmtS(tr("FoxSDR already has your position (%s). It stays unless you pick another place."), buf));
        }
        if (!l.countryCode.empty() && !l.declined) {
            const std::string typed = lowerOf(l.town);
            int shown = 0;
            for (const Place& p : placesForCountry(l.countryCode)) {
                if (!typed.empty() && lowerOf(p.name).find(typed) == std::string::npos) { continue; }
                if (typed.empty() && shown >= 5) { break; }
                if (shown >= 5) { break; }
                ViewItem it;
                it.id = std::to_string(shown);
                it.title = p.name;
                it.selected = l.positionSet && l.town == p.name;
                it.icon = kPin;
                v.items.push_back(std::move(it));
                ++shown;
            }
        }
        if (mode_ == Mode::Place) {
            v.buttons.push_back(button("place.cancel", tr("Not now"), 2));
            v.buttons.push_back(button("place.save", tr("Save"), 0, flow_.location().positionSet));
            break;
        }
        if (!(have && have->positionSet)) { v.buttons.push_back(button("loc.decline", tr("I'd rather not say"), 2)); }
        v.buttons.push_back(button("next", tr("Next"), 0, flow_.canNext()));
        break;
    }
    case Screen::PluginsAsk:
    case Screen::PluginsChoose:
    case Screen::PluginsInstall:
        buildPlugins(v);
        break;
    case Screen::Look: {
        v.title = tr("How should FoxSDR look?");
        v.subtitle = tr("Pick one. You can switch at any time from the menu.");
        struct L { Look look; const char* t; const char* a; const char* b; };
        const L ls[] = {{Look::Simple, FOX_TR_NOOP("Simple"), FOX_TR_NOOP("New to this? Start here."), FOX_TR_NOOP("Big buttons, one thing at a time.")},
                        {Look::Standard, FOX_TR_NOOP("Standard"), FOX_TR_NOOP("The full receiver."), FOX_TR_NOOP("Spectrum, waterfall, every control.")},
                        {Look::Classic, FOX_TR_NOOP("Classic"), FOX_TR_NOOP("Like a vintage receiver."), FOX_TR_NOOP("Knobs, meters and glowing digits.")}};
        for (const L& l : ls) {
            ViewItem it;
            it.id = lookWord(l.look);
            it.title = tr(l.t);
            it.sub = tr(l.a);
            it.tag = tr(l.b);   // the small third line
            it.selected = flow_.look() == l.look;
            it.icon = kNone;
            if (l.look == Look::Simple) { it.state = tr("Easiest"); }
            v.items.push_back(std::move(it));
        }
        const LaunchTarget t = launchTargetFor(flow_.look(), p_.finish.storePackage);
        if (!t.lookHonoured) { v.notes.push_back(tr("This version of FoxSDR opens in the classic window.")); }
        const char* use = flow_.look() == Look::Simple ? tr("Use Simple") : flow_.look() == Look::Standard ? tr("Use Standard") : tr("Use Classic");
        v.buttons.push_back(button("next", use, 0, flow_.canNext()));
        break;
    }
    case Screen::Privacy:
        v.title = tr("Anonymous usage reports");
        v.panel.shown = true;
        v.panel.title = tr("Send anonymous usage reports");
        v.panel.text = tr("FoxSDR can send anonymous usage reports: how often it is used and which features. They never contain what you listen to, your position or anything that names you. You can change this at any time under Usage reporting.");
        v.usageReports = flow_.usageReports();
        v.buttons.push_back(button("finish", tr("Done"), 0));   // the switch shows the choice; pressing Done accepts it (0.99.121 kept Done grey until the switch was touched, and said nothing)
        break;
    case Screen::Done: {
        v.title = tr("You're all set");
        const CurrentSettings* have = flow_.current();
        v.subtitle = have ? tr("Press Open FoxSDR to start.") : result_.playing ? tr("Press Open FoxSDR to start. It then plays the strongest station it finds.") : tr("Press Open FoxSDR to start. Plug in a radio and it is tested again by itself.");
        const SetupOutcome o = flow_.outcome();
        auto row = [&](const char* t, const std::string& s) {
            ViewItem it;
            it.title = tr(t);
            it.sub = s;
            v.items.push_back(std::move(it));
        };
        std::string radio = o.radio == RadioOutcome::None || o.radioName.empty() ? std::string(tr("No radio yet")) : o.radioName;
        if (have && have->hasRadio() && !o.applyRadio) { radio = have->radioName; }
        row(FOX_TR_NOOP("Radio"), radio);
        row(FOX_TR_NOOP("Sound"), o.soundOutput.empty() ? std::string(tr("The Windows default")) : o.soundOutput);
        row(FOX_TR_NOOP("Antennas"), have && o.antennas.empty() ? std::string(tr("Not set yet"))
                                     : o.antennas.size() == 1 ? std::string(tr("1 antenna ticked")) : fmt1(tr("%d antennas ticked"), static_cast<int>(o.antennas.size())));
        row(FOX_TR_NOOP("Plugins"), fmt1(tr("%d installed"), static_cast<int>(o.pluginsInstalled.size()) + (have ? have->installedCount() : 0)));
        row(FOX_TR_NOOP("Look"), tr(o.look == Look::Simple ? FOX_TR_NOOP("Simple") : o.look == Look::Standard ? FOX_TR_NOOP("Standard") : FOX_TR_NOOP("Classic")));
        if (!result_.note.empty()) { v.notes.push_back(result_.note); }
        v.buttons.push_back(button("done.open", tr("Open FoxSDR"), 0));
        break;
    }
    }
    return v;
}

// ---- the actions -----------------------------------------------------------------------------------------------------------------------------------------------------------------------
// ids (the window sends nothing else): welcome.start, close, back, next, finish, done.open, fix.yes, fix.no, radio:<Button as int>, radios.select (arg = row), radios.install (arg = row),
// sound.yes, sound.no, sound.pick (arg = output), ant.toggle (arg = card), loc.country (arg = index), loc.town (text), loc.place (arg = suggestion), loc.decline, plug.all, plug.choose,
// plug.none, plug.tick (text = id, arg 0/1), plug.tickall, plug.clear, plug.install, look (text = word), privacy (arg 0/1).
bool SetupHost::act(const std::string& idIn, int arg, const std::string& text) {
    std::string id = idIn;
    // "radio:3" and "radios.install:1" carry their number in the id (a button's own)
    const std::size_t colon = id.find(':');
    if (colon != std::string::npos) {
        arg = std::atoi(id.c_str() + colon + 1);
        id = id.substr(0, colon);
    }
    ++gen_;
    if (id == "close") {
        closed_ = true;
        openFoxSdr_ = true;
        return true;
    }
    if (mode_ == Mode::Place) {
        if (id == "place.cancel") { closed_ = true; return true; }
        if (id == "place.save") {
            const LocationAnswer& l = flow_.location();
            if (!l.positionSet) { return false; }
            bool ok = false;
            if (p_.finish.setPosition) {
                ok = p_.finish.setPosition(l.latDeg, l.lonDeg);
            } else if (!p_.finish.configPath.empty()) {
                ok = savePositionToFile(p_.finish.configPath, l.latDeg, l.lonDeg);
            }
            result_.done = true;
            result_.configSaved = ok;
            if (!ok) { result_.note = tr("Your place could not be kept."); }
            closed_ = true;
            return true;
        }
        if (id.rfind("loc.", 0) != 0 || id == "loc.decline") { return false; }   // nothing of the setup's other steps exists here
    }
    if (mode_ == Mode::Sheet) {
        if (id == "fix.no") { closed_ = true; return true; }
        if (id == "fix.yes") { sheetAsk_ = false; sheetFix_ = true; startCheck(); return true; }
    }
    if (flow_.blocked() && mode_ == Mode::Setup) { return false; }
    if (id == "skip") {
        if (!welcome_ || !offering()) { return false; }
        noteClosed();
        closed_ = true;
        openFoxSdr_ = true;
        return true;
    }
    if (id == "radio.keep") {
        if (mode_ != Mode::Setup || flow_.step() != Step::Radio) { return false; }
        flow_.keepRadio();
        if (!flow_.radioKept()) { return false; }
        dropCheck();
        const bool ok = flow_.next();
        syncStep();
        return ok;
    }
    if (id == "radio.check") {
        if (mode_ != Mode::Setup || flow_.step() != Step::Radio || !flow_.radioKept()) { return false; }
        flow_.checkRadioAgain();
        startCheck();
        return true;
    }
    if (id == "sound.play") {
        if (flow_.step() != Step::Sound || !p_.sound || flow_.soundOutputs().empty()) { return false; }
        soundTried_ = true;
        playRow(flow_.soundIndex());
        return true;
    }
    if (id == "welcome.start") {
        if (!welcome_) { return false; }
        welcome_ = false;
        syncStep();
        return true;
    }
    if (id == "back") {
        const bool ok = flow_.back();
        syncStep();
        return ok;
    }
    if (id == "next") {
        // an existing person pressing Next on the plugins page installs nothing: what they have stays
        if (flow_.current() != nullptr && flow_.step() == Step::Plugins && !flow_.pluginsInstalledDone() && !installStarted_) { (void)flow_.chooseNoPlugins(); }
        const bool ok = flow_.next();
        syncStep();
        return ok;
    }
    if (id == "finish") {
        if (flow_.step() == Step::Privacy && !flow_.privacySeen()) { flow_.choosePrivacy(flow_.usageReports()); }   // Done accepts what the switch shows
        if (!flow_.finish()) { return false; }
        if (const int held = notReady_.exchange(-1); held >= 0 && persistNotReady_) { persistNotReady_(held != 0); }
        auto outcome = flow_.outcome();
        if (outcome.soundHeard) { outcome.soundOutput = soundApplyName(outcome.soundOutput); }
        result_ = applyFinish(outcome, p_.finish);
        if (p_.sound) { p_.sound->stopTune(); }
        syncStep();
        return true;
    }
    if (id == "done.open") {
        if (!flow_.finished()) { return false; }
        closed_ = true;
        openFoxSdr_ = true;
        return true;
    }
    if (id == "radio") {
        const auto chk = cur();
        if (!chk) { return false; }
        const sc::Button b = static_cast<sc::Button>(arg);
        const sc::Snapshot s = chk->snapshot();
        bool offered = false;
        for (const sc::Offer& o : s.offers) { offered = offered || o.button == b; }
        if (!offered) { return false; }
        switch (b) {
        case sc::Button::OpenDownloadPage:
            if (p_.openUrl && !s.url.empty()) { (void)p_.openUrl(s.url); }
            break;
        case sc::Button::Copy:
            if (p_.copyText && !s.copyText.empty()) { p_.copyText(s.copyText); }
            break;
        case sc::Button::InstallDriver:
        case sc::Button::TryAgain: installPending_ = true; break;
        default: break;
        }
        sc::RadioCheck& check = *chk;   // (named, so the plugin-call scan - which looks for the text "->press(" - does not mistake the setup's own radio check for a plugin's table)
        check.press(b);
        if (mode_ == Mode::Sheet) {
            if (b == sc::Button::NotNow || b == sc::Button::Next) { closed_ = true; }
            return true;
        }
        switch (b) {
        case sc::Button::Next: { const bool ok = flow_.next(); syncStep(); return ok; }
        case sc::Button::CarryOn: { const bool ok = tryWayOn(RadioWay::CarryOnAnyway); syncStep(); return ok; }
        case sc::Button::DontHaveRadio:
        case sc::Button::OpenWithoutRadio: { const bool ok = tryWayOn(RadioWay::WithoutRadio); syncStep(); return ok; }
        default: return true;
        }
    }
    if (id == "radios.select") {
        const auto chk = cur();
        if (!chk) { return false; }
        const sc::Snapshot s = chk->snapshot();
        const std::vector<std::string> ids = radioIdsFor(s.radios);
        if (arg < 0 || arg >= static_cast<int>(ids.size())) { return false; }
        if (!chk->selectRadio(arg)) { return false; }
        if (mode_ == Mode::Setup && flow_.chooseRadio(ids[static_cast<std::size_t>(arg)])) { flow_.radioPicked(); }
        return true;
    }
    if (id == "radios.install") {
        const auto chk = cur();
        return chk && chk->installFor(arg);
    }
    if (id == "sound.yes") {
        const bool ok = flow_.soundYes();
        if (ok && p_.sound) { p_.sound->stopTune(); }
        if (ok) { (void)flow_.next(); }
        syncStep();
        return ok;
    }
    if (id == "sound.no") {
        const bool more = flow_.soundNo();
        soundMoved_ = more;
        if (p_.sound) { p_.sound->stopTune(); if (more) { playRow(flow_.soundIndex()); } }
        return true;
    }
    if (id == "sound.pick") {
        const bool ok = flow_.chooseSoundOutput(arg);
        if (ok) { soundMoved_ = false; }
        if (ok && p_.sound) { soundTried_ = true; playRow(flow_.soundIndex()); }
        return ok;
    }
    if (id == "ant.toggle") {
        if (arg < 0 || arg >= kAntennaCount) { return false; }
        flow_.toggleAntenna(static_cast<Antenna>(arg));
        return true;
    }
    if (id == "loc.country") {
        const auto cs = countries();
        if (arg < 0 || arg >= static_cast<int>(cs.size())) { return false; }
        return flow_.setCountry(cs[static_cast<std::size_t>(arg)].code);
    }
    if (id == "loc.town") {
        flow_.setTown(text);
        return true;
    }
    if (id == "loc.place") {
        const LocationAnswer& l = flow_.location();
        const std::string typed = lowerOf(l.town);
        int shown = 0;
        for (const Place& p : placesForCountry(l.countryCode)) {
            if (!typed.empty() && lowerOf(p.name).find(typed) == std::string::npos) { continue; }
            if (shown >= 5) { break; }
            if (shown == arg) { return flow_.pickPlace(p); }
            ++shown;
        }
        return false;
    }
    if (id == "loc.decline") {   // a key at the foot of the page, not a choice on it: one press keeps nothing about the place and goes on
        if (flow_.step() != Step::Location) { return false; }
        flow_.declineLocation();
        const bool ok = flow_.next();
        syncStep();
        return ok;
    }
    if (id == "plug.all") {
        if (!flow_.chooseInstallAll()) { return false; }
        startPluginInstall();
        return true;
    }
    if (id == "plug.choose") { return flow_.chooseCustom(); }
    if (id == "plug.none") {
        if (!flow_.chooseNoPlugins()) { return false; }
        const bool ok = flow_.next();
        syncStep();
        return ok;
    }
    if (id == "plug.tick") { return flow_.tickPlugin(text, arg != 0); }
    if (id == "plug.tickall" || id == "plug.clear") {
        bool any = false;
        for (const FitRow& r : flow_.fit().rows) {
            if (id == "plug.tickall" && r.group != Group::Works) { continue; }
            any = flow_.tickPlugin(r.id, id == "plug.tickall") || any;
        }
        return any;
    }
    if (id == "plug.install") {
        if (flow_.pluginChoice() != PluginChoice::Choose || flow_.tickedPlugins().empty()) { return false; }
        startPluginInstall();
        return true;
    }
    if (id == "look") {
        Look l;
        if (!lookFromWord(text, l)) { return false; }
        flow_.chooseLook(l);
        lookPicked_ = true;
        return true;
    }
    if (id == "privacy") {
        flow_.choosePrivacy(arg != 0);
        return true;
    }
    return false;
}

}  // namespace cascade::core::setup
