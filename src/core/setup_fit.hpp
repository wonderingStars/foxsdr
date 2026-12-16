// setup_fit.hpp - which plugins fit a person's radio and antennas, for the first-run setup's Plugins step (0.99.121, lane SM1).
//
// THE QUESTION. After the Radio and Antennas steps the setup says "N plugins work with your setup" and offers them in one click. This is the model behind that sentence:
// inputs are the radio's tunable ranges (and the fastest sample rate it can do), the antennas the person ticked (any number; the ranges they serve are UNITED), and the
// plugin catalogue; the output is every offered plugin in one of four groups, each with a one-line reason a beginner understands.
//
//   Works   the radio reaches the plugin's band AND a ticked antenna serves that band well.
//   Weak    the radio reaches only part of the band, or the antennas serve it only weakly, or FoxSDR cannot tell what the radio reaches.
//   Needs   the radio cannot tune the band (or cannot sample fast enough), or no ticked antenna suits it, or there is no radio.
//   Choose  the manifest names no frequency, or the plugin needs the person's own software or only works from recordings: never part of "Install all".
//
// WHERE THE DATA COMES FROM. The catalogue has no band or frequency field. Two data files in resources/setup/ (installed beside the program, like resources/bandplans) fill the gap:
//   plugin-bands.json   for EVERY catalogue id: the frequency ranges it listens on, read from the plugin's own manifest or source, with the pointer written beside each row;
//   antenna-reach.json  for each antenna card: the ranges it serves well and weakly. ENGINEERING JUDGEMENT, marked "estimate".
// OPTIONAL CATALOGUE FIELDS THAT WIN OVER THE FILE (the site can add them later; nothing in the plugin repository or the site was changed):
//   "setupBands": [[lowHz, highHz], ...]   the ranges the plugin listens on (a point is [f, f]); makes the plugin a band plugin
//   "setupBandFree": true                  the plugin needs no radio band (map tools, meters): it always fits
//   "setupNeedsLocation": true             part of what it shows needs the receiver position
// (PluginCatalogEntry::setupBandsHz / setupBandsGiven / setupBandFree / setupNeedsLocation, read by core/plugin_repo.cpp readShopFields.)
//
// NEVER OFFERED (owner, 11 Dec): fpv-detector, ble-advertising (Drone Tracking), tetra-decoder. Experimental plugins are listed but NEVER ticked to start. "Install all N" counts
// only the Works group's ticked plugins (so, no experimental ones). A plugin with a legalNotice carries it in its row.
//
// NOTHING IS SENT ANYWHERE and nothing is downloaded here: this is arithmetic over files already on the PC.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_SETUP_FIT_HPP
#define CASCADE_CORE_SETUP_FIT_HPP

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "core/plugin_repo_data.hpp"

namespace cascade::core::setup {

struct HzRange {
    double lo = 0.0;
    double hi = 0.0;
};

// ---- the six antenna cards of the mock-up ----------------------------------------------------------------------------------------------------------------------------
enum class Antenna : std::uint8_t { BoxWhip, TelescopicRods, LongWire, RoofScanner, AircraftStick, DontKnow };
inline constexpr int kAntennaCount = 6;
const char* antennaId(Antenna a);                       // "box-whip", "telescopic-rods", "long-wire", "roof-scanner", "aircraft-stick", "dont-know"
bool antennaFromId(const std::string& id, Antenna& out);
const char* antennaLabel(Antenna a);                    // English, through FOX_TR_NOOP: draw with tr()
const char* antennaBlurb(Antenna a);

// The ticked set. Ticking "I don't know" clears the others; ticking any other clears "I don't know". Any number of the five real ones may be ticked together.
class AntennaSet {
public:
    bool has(Antenna a) const { return set_.count(a) != 0; }
    bool empty() const { return set_.empty(); }
    std::size_t size() const { return set_.size(); }
    const std::set<Antenna>& items() const { return set_; }
    void toggle(Antenna a);                             // flips one card, with the "I don't know" rule
    bool set(Antenna a, bool on);                       // true when it changed anything
    void clear() { set_.clear(); }
    std::vector<std::string> ids() const;               // in card order
    static AntennaSet fromIds(const std::vector<std::string>& ids);   // lenient: unknown ids are dropped, the rule is applied
    bool operator==(const AntennaSet& o) const { return set_ == o.set_; }

private:
    std::set<Antenna> set_;
};

enum class Grade : std::uint8_t { No = 0, Weak = 1, Well = 2 };

struct AntennaReach {
    std::vector<HzRange> well, weak;
    std::string label, blurb, reasoning;
};

// ---- the data files ----------------------------------------------------------------------------------------------------------------------------------------------------
enum class BandKind : std::uint8_t { Bands, Free, AnyTuned, ChooseOnly, Unknown };
struct BandRow {
    BandKind kind = BandKind::Unknown;
    std::vector<HzRange> bands;
    double minSampleRateHz = 0.0;     // 0: not stated
    bool needsLocation = false;
    std::string why, source, note;
};

class SetupData {
public:
    // "<directory of the running executable>/resources/setup" (the same rule as BandPlan::defaultDir; the installer ships resources\setup beside the program).
    static std::string defaultDir();
    bool loadBandsText(const std::string& json, std::string& error);
    bool loadReachText(const std::string& json, std::string& error);
    bool loadDir(const std::string& dir, std::string& error);     // plugin-bands.json and antenna-reach.json: both must load
    const BandRow* band(const std::string& pluginId) const;
    const AntennaReach& reach(Antenna a) const { return reach_[static_cast<int>(a)]; }
    bool reachLoaded() const { return reachLoaded_; }
    const std::string& reachStatus() const { return reachStatus_; }   // "estimate"
    std::size_t bandRows() const { return bands_.size(); }
    std::vector<std::string> bandIds() const;

private:
    struct Entry { std::string id; BandRow row; };
    std::vector<Entry> bands_;
    AntennaReach reach_[kAntennaCount];
    bool reachLoaded_ = false;
    std::string reachStatus_;
};

// ---- the radio ----------------------------------------------------------------------------------------------------------------------------------------------------------
struct RadioProfile {
    std::string name;
    std::vector<HzRange> ranges;       // what it can tune (RK1 passes the opened radio's own); several for a radio with a gap
    double maxSampleRateHz = 0.0;      // 0: not known, so the rate is not judged
    bool present = true;               // false: no radio (the "I don't have a radio yet" path)
    bool rangeKnown = true;            // false: a radio FoxSDR has no range for (a SoapySDR or network radio): band plugins are "may work weakly"
};
// The tree's own per-driver numbers (core/patch_quickstart.hpp radioFit: the drivers' own constants). `driver` is the config's source kind: "rtlsdr", "airspy", "airspyhf",
// "hackrf", "rx888", "mirisdr", "sdrplay", "hydrasdr". An unknown driver gives rangeKnown = false.
RadioProfile radioProfileForDriver(const std::string& driver);
RadioProfile noRadioProfile();

// ---- the fit ------------------------------------------------------------------------------------------------------------------------------------------------------------
enum class Group : std::uint8_t { Works, Weak, Needs, Choose };

struct FitRow {
    std::string id, name, summary, category;
    Group group = Group::Choose;
    std::string reason;                // one plain English line (already through tr())
    bool experimental = false;
    bool hasLegalNotice = false;
    std::string legalNotice;
    bool needsLocation = false;        // part of it needs the receiver position (A4): installed all the same, flagged
    bool ticked = false;               // the default tick: Works and not experimental
    bool ownSoftware = false;   // needs another program or a recording, whatever the radio (BandKind::ChooseOnly)
};

struct FitResult {
    std::vector<FitRow> rows;          // Works first, then Weak, Needs, Choose; by name within a group. Held plugins are not in it.
    std::size_t count(Group g) const;
    std::size_t installAllCount() const;                  // the ticked Works rows: what "Install all N" means
    std::vector<std::string> installAllIds() const;
    const FitRow* find(const std::string& id) const;
};

// The three plugins setup never offers.
bool isHeldFromSetup(const std::string& pluginId);

FitResult computeFit(const SetupData& data, const RadioProfile& radio, const AntennaSet& antennas, const std::vector<PluginCatalogEntry>& catalogue);

// The grade a set of antennas gives one range, judged at its WORST point (the ranges of a plugin are chosen so that this is the honest question), the radio's own coverage
// of it: 2 = all, 1 = part, 0 = none. Exposed for the tests and the owner's table.
Grade antennaGradeForRange(const SetupData& data, const AntennaSet& antennas, HzRange r);
int radioCoverageOfRange(const RadioProfile& radio, HzRange r);

// Whether the plugin needs the receiver position for part of what it shows (the file, or the catalogue's field).
bool pluginNeedsLocation(const SetupData& data, const PluginCatalogEntry& e);

// ---- installing ---------------------------------------------------------------------------------------------------------------------------------------------------------
struct InstallResult {
    bool ok = false;
    bool offline = false;              // the plugin store could not be reached at all (no internet)
    std::string error;
};
class PluginInstallPort {
public:
    virtual ~PluginInstallPort() = default;
    virtual InstallResult install(const PluginCatalogEntry& entry, const std::string& pluginsDir) = 0;
};

struct InstallReport {
    std::vector<std::string> installed, failed;
    bool offline = false;
    std::string line;                  // ONE line for the screen ("" when everything installed): says so and that setup goes on
};
// Installs `ids` one after the other into `pluginsDir`. The first OFFLINE result stops the loop (every later one would fail the same way): the line says so and setup goes on.
// A single failed plugin never stops the others. Never throws.
InstallReport installPlugins(PluginInstallPort& port, const std::vector<PluginCatalogEntry>& catalogue, const std::vector<std::string>& ids, const std::string& pluginsDir);

// THE FOLDER setup installs into: the plugin folder of the account that runs it. Because setup ALWAYS runs as the ordinary user who will use FoxSDR (never elevated: A6), this is
// PluginHost::defaultPluginDir() of that account; `choosePluginsDir` is the same rule with its inputs as arguments so it can be tested for any user.
std::string choosePluginsDir(const std::string& exeDir, const std::string& userDir, bool exeDirWritable, bool packaged);

}  // namespace cascade::core::setup

#endif  // CASCADE_CORE_SETUP_FIT_HPP
