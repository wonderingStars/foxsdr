// Tests for core/setup_fit.hpp: which plugins fit a radio and the ticked antennas, the data files that decide it, the ticking rules and the install loop.
// Reads resources/setup/*.json and tests/fixtures/setup_catalogue_20261208.json from the source tree (CASCADE_SOURCE_ROOT). No network, no radio, no window.
//
//   test_setup_fit --owner-table <file>   writes the plugin-by-antenna table for the owner (fix121/ANTENNA-PLUGIN-TABLE-FOR-OWNER.md) from the real functions, and exits.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/plugin_repo.hpp"
#include "core/setup_fit.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using nlohmann::json;
using namespace cascade::core;
using namespace cascade::core::setup;

namespace {

fs::path root() { return fs::path(CASCADE_SOURCE_ROOT); }
std::string slurp(const fs::path& p) { std::ifstream f(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()); }

SetupData& realData() {
    static SetupData d;
    static bool loaded = false;
    if (!loaded) {
        std::string err;
        const bool ok = d.loadDir((root() / "resources" / "setup").string(), err);
        if (!ok) { std::printf("cannot load resources/setup: %s\n", err.c_str()); }
        CHECK(ok);
        loaded = true;
    }
    return d;
}

std::vector<PluginCatalogEntry> realCatalogue() {
    std::vector<PluginCatalogEntry> out;
    const json j = json::parse(slurp(root() / "tests" / "fixtures" / "setup_catalogue_20261208.json"));
    for (const json& pj : j["plugins"]) {
        PluginCatalogEntry e;
        e.id = pj["id"].get<std::string>();
        e.name = pj["name"].get<std::string>();
        e.summary = pj["summary"].get<std::string>();
        e.category = pj["category"].get<std::string>();
        e.experimental = pj["experimental"].get<bool>();
        if (pj.contains("legalNotice")) { e.legalNotice = pj["legalNotice"].get<std::string>(); }
        out.push_back(e);
    }
    return out;
}

AntennaSet ants(std::initializer_list<Antenna> l) { AntennaSet s; for (Antenna a : l) { s.set(a, true); } return s; }
RadioProfile wideRadio() { return radioProfileForDriver("rx888"); }   // 10 kHz to 1750 MHz: HF through L band
Group groupOf(const FitResult& r, const char* id) { const FitRow* f = r.find(id); CHECK(f != nullptr); return f != nullptr ? f->group : Group::Choose; }

// ---------------------------------------------------------------------------------------------------------------------------------------------------
void testDataCoversEveryCatalogueId() {
    SetupData& d = realData();
    const auto cat = realCatalogue();
    CHECK(cat.size() == 112);
    std::size_t missing = 0;
    for (const auto& e : cat) {
        const BandRow* r = d.band(e.id);
        if (r == nullptr) { ++missing; std::printf("  no plugin-bands row for %s\n", e.id.c_str()); continue; }
        // a row is one of five kinds and says where it was read from
        CHECK(!r->source.empty());
        if (r->kind == BandKind::Bands) { CHECK(!r->bands.empty()); }
        if (r->kind == BandKind::Unknown) { CHECK(r->bands.empty()); }
        for (const HzRange& b : r->bands) { CHECK(b.lo > 0.0 && b.lo <= b.hi); }
    }
    CHECK(missing == 0);
    CHECK(d.bandRows() == cat.size());
    // and the live catalogue, when the plugin repository is on this machine: none new, none missing from the file. WHERE it is comes from FOXSDR_LIVE_PLUGIN_INDEX (the full path of the
    // repository's index.json); a path of one person's machine does not belong in a public tree (0.99.121 join). Unset: this part is SKIPPED, and says so.
    const char* liveEnv = std::getenv("FOXSDR_LIVE_PLUGIN_INDEX");
    const fs::path live = liveEnv != nullptr ? fs::path(liveEnv) : fs::path();
    std::error_code ec;
    if (liveEnv == nullptr || *liveEnv == '\0') {
        std::printf("  SKIP live catalogue: FOXSDR_LIVE_PLUGIN_INDEX is not set (only the trimmed copy was walked)\n");
    } else if (fs::exists(live, ec)) {
        const json j = json::parse(slurp(live));
        std::size_t n = 0;
        for (const json& pj : j["plugins"]) { ++n; CHECK(d.band(pj["id"].get<std::string>()) != nullptr); }
        std::printf("  live catalogue: %zu ids checked against plugin-bands.json\n", n);
    } else {
        CHECK(false);   // the variable names a file that is not there: a wrong setting must not pass as a skip
        std::printf("  FOXSDR_LIVE_PLUGIN_INDEX names a file that does not exist\n");
    }
    // the antenna table is marked an estimate, and every card has a row with its reasoning
    CHECK(d.reachLoaded() && d.reachStatus() == "estimate");
    for (int i = 0; i < kAntennaCount; ++i) {
        const AntennaReach& r = d.reach(static_cast<Antenna>(i));
        CHECK(!r.well.empty() && !r.reasoning.empty());
    }
}

void testDataLoaderRefusals() {
    SetupData d;
    std::string err;
    CHECK(!d.loadBandsText("not json", err) && !err.empty());
    CHECK(!d.loadBandsText(R"({"plugins":{"x":{"kind":"sideways"}}})", err));
    CHECK(!d.loadBandsText(R"({"plugins":{"x":{"kind":"bands","bands":[]}}})", err));                    // a band plugin with no band
    CHECK(!d.loadBandsText(R"({"plugins":{"x":{"kind":"bands","bands":[[5,1]]}}})", err));               // low above high
    CHECK(!d.loadBandsText(R"({"plugins":{"x":{"kind":"bands","bands":[["a",1]]}}})", err));
    CHECK(d.bandRows() == 0);                                                                              // a refusal leaves nothing half loaded
    CHECK(d.loadBandsText(R"({"plugins":{"x":{"kind":"free"}}})", err) && d.bandRows() == 1);
    CHECK(!d.loadReachText(R"({"antennas":{"box-whip":{}}})", err));                                      // all six cards are required
    CHECK(!d.loadDir((root() / "no-such-dir").string(), err));
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------
void testAntennaSet() {
    AntennaSet s;
    CHECK(s.empty());
    s.toggle(Antenna::TelescopicRods);
    s.toggle(Antenna::LongWire);
    CHECK(s.size() == 2 && s.has(Antenna::TelescopicRods) && s.has(Antenna::LongWire));      // more than one may be ticked
    s.toggle(Antenna::RoofScanner);
    CHECK(s.size() == 3);
    s.toggle(Antenna::DontKnow);                                                               // "I don't know" clears the others
    CHECK(s.size() == 1 && s.has(Antenna::DontKnow));
    s.toggle(Antenna::BoxWhip);                                                                // and ticking a real one clears "I don't know"
    CHECK(s.size() == 1 && s.has(Antenna::BoxWhip) && !s.has(Antenna::DontKnow));
    s.toggle(Antenna::BoxWhip);
    CHECK(s.empty());                                                                          // unticking the last leaves nothing: Next needs one
    // ids round-trip, in card order, and a hand-edited file cannot break the rule
    const AntennaSet two = ants({Antenna::LongWire, Antenna::BoxWhip});
    CHECK((two.ids() == std::vector<std::string>{"box-whip", "long-wire"}));
    CHECK(AntennaSet::fromIds(two.ids()) == two);
    const AntennaSet mixed = AntennaSet::fromIds({"long-wire", "dont-know", "nonsense", "box-whip"});
    CHECK(mixed.size() >= 1 && !(mixed.has(Antenna::DontKnow) && mixed.size() > 1));
    for (int i = 0; i < kAntennaCount; ++i) {
        Antenna a;
        CHECK(antennaFromId(antennaId(static_cast<Antenna>(i)), a) && a == static_cast<Antenna>(i));
        CHECK(std::strlen(antennaLabel(static_cast<Antenna>(i))) > 0);
    }
    CHECK(std::strcmp(antennaLabel(Antenna::DontKnow), "I don't know") == 0);
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------
void testFitEachAntennaAlone() {
    SetupData& d = realData();
    const auto cat = realCatalogue();
    const RadioProfile rtl = radioProfileForDriver("rtlsdr");     // 24 to 1766 MHz
    CHECK(rtl.rangeKnown && rtl.ranges.size() == 1 && rtl.ranges[0].lo == 24.0e6 && rtl.ranges[0].hi == 1766.0e6);
    // 1090 MHz: the aircraft stick is made for it, the small rod hears it weakly, a long wire does not suit it
    CHECK(groupOf(computeFit(d, rtl, ants({Antenna::AircraftStick}), cat), "adsb-decoder") == Group::Works);
    CHECK(groupOf(computeFit(d, rtl, ants({Antenna::BoxWhip}), cat), "adsb-decoder") == Group::Weak);
    CHECK(groupOf(computeFit(d, rtl, ants({Antenna::LongWire}), cat), "adsb-decoder") == Group::Needs);
    CHECK(groupOf(computeFit(d, rtl, ants({Antenna::RoofScanner}), cat), "adsb-decoder") == Group::Works);
    CHECK(groupOf(computeFit(d, rtl, ants({Antenna::TelescopicRods}), cat), "adsb-decoder") == Group::Works);
    // airband-side VHF: the small rod and the rods work, the aircraft stick does not
    CHECK(groupOf(computeFit(d, rtl, ants({Antenna::BoxWhip}), cat), "acars-decoder") == Group::Works);
    CHECK(groupOf(computeFit(d, rtl, ants({Antenna::AircraftStick}), cat), "acars-decoder") == Group::Needs);
    // "I don't know" is judged as the safe small antenna
    CHECK(groupOf(computeFit(d, rtl, ants({Antenna::DontKnow}), cat), "aprs-decoder") == Group::Works);
    CHECK(groupOf(computeFit(d, rtl, ants({Antenna::DontKnow}), cat), "adsb-decoder") == Group::Weak);
    // nothing ticked is judged the same way (Next is not allowed then, but the fit never crashes)
    CHECK(groupOf(computeFit(d, rtl, AntennaSet(), cat), "aprs-decoder") == Group::Works);
    // every row has a reason a person can read
    for (const FitRow& r : computeFit(d, rtl, ants({Antenna::BoxWhip}), cat).rows) { CHECK(!r.reason.empty() && r.reason.size() < 140); }
}

void testFitUnionOfAntennas() {
    // SYNTHETIC DATA, so the union is the only thing that can make this pass: two antennas that cover different halves of one range, neither alone.
    SetupData d;
    std::string err;
    CHECK(d.loadBandsText(R"({"plugins":{"half":{"kind":"bands","bands":[[150000000,250000000]],"source":"s"}}})", err));
    CHECK(d.loadReachText(R"({"antennas":{
      "box-whip":{"well":[[100000000,200000000]],"weak":[]},"telescopic-rods":{"well":[[200000000,300000000]],"weak":[]},
      "long-wire":{"well":[[1,2]],"weak":[]},"roof-scanner":{"well":[[1,2]],"weak":[]},"aircraft-stick":{"well":[[1,2]],"weak":[]},"dont-know":{"well":[[1,2]],"weak":[]}}})", err));
    PluginCatalogEntry e;
    e.id = "half";
    e.name = "Half";
    const RadioProfile radio = wideRadio();
    CHECK(groupOf(computeFit(d, radio, ants({Antenna::BoxWhip}), {e}), "half") == Group::Needs);
    CHECK(groupOf(computeFit(d, radio, ants({Antenna::TelescopicRods}), {e}), "half") == Group::Needs);
    CHECK(groupOf(computeFit(d, radio, ants({Antenna::BoxWhip, Antenna::TelescopicRods}), {e}), "half") == Group::Works);
    // and on the real tables: a long wire plus rods fit more than either alone (HF FT8 from the wire, VHF from the rods)
    SetupData& real = realData();
    const auto cat = realCatalogue();
    const auto wireAndRods = computeFit(real, wideRadio(), ants({Antenna::LongWire, Antenna::TelescopicRods}), cat);
    const auto wire = computeFit(real, wideRadio(), ants({Antenna::LongWire}), cat);
    const auto rods = computeFit(real, wideRadio(), ants({Antenna::TelescopicRods}), cat);
    CHECK(wireAndRods.count(Group::Works) >= wire.count(Group::Works));
    CHECK(wireAndRods.count(Group::Works) >= rods.count(Group::Works));
    CHECK(wireAndRods.count(Group::Works) > wire.count(Group::Works) && wireAndRods.count(Group::Works) > rods.count(Group::Works));
    CHECK(groupOf(wire, "ft8-decoder") == Group::Works && groupOf(wire, "aprs-decoder") != Group::Works && groupOf(rods, "aprs-decoder") == Group::Works);
}

void testFitRadioLimits() {
    SetupData& d = realData();
    const auto cat = realCatalogue();
    const RadioProfile rtl = radioProfileForDriver("rtlsdr");
    // HF is out of an RTL-SDR's range: the reason says the RADIO, not the antenna
    const auto onRtl = computeFit(d, rtl, ants({Antenna::LongWire}), cat);
    CHECK(groupOf(onRtl, "wefax-decoder") == Group::Needs);
    CHECK(onRtl.find("wefax-decoder")->reason.find("radio") != std::string::npos);
    // the same antenna with an HF-capable radio fits
    CHECK(groupOf(computeFit(d, wideRadio(), ants({Antenna::LongWire}), cat), "wefax-decoder") == Group::Works);
    // a radio that reaches only PART of what the plugin listens to is "may work weakly" (FT8: HF presets plus 2 m; an RTL-SDR reaches 28 MHz upward)
    CHECK(groupOf(onRtl, "ft8-decoder") == Group::Weak);
    // a sample rate the radio cannot reach: Wi-Fi occupancy needs 8 MS/s, an RTL-SDR tops out at 3.2
    const auto rtlAnyAntenna = computeFit(d, rtl, ants({Antenna::RoofScanner}), cat);
    CHECK(groupOf(rtlAnyAntenna, "wifi-occupancy") == Group::Needs);
    CHECK(rtlAnyAntenna.find("wifi-occupancy")->reason.find("fast") != std::string::npos);
    // a HackRF reaches 2.4 GHz and 20 MS/s: only the antenna stands in the way, and the reason says so
    const RadioProfile hackrf = radioProfileForDriver("hackrf");
    CHECK(hackrf.rangeKnown && hackrf.maxSampleRateHz == 20.0e6);
    const auto hk = computeFit(d, hackrf, ants({Antenna::RoofScanner}), cat);
    CHECK(groupOf(hk, "wifi-occupancy") == Group::Needs && hk.find("wifi-occupancy")->reason.find("antenna") != std::string::npos);
    // a radio with a gap in its range (Airspy HF+: 9 kHz to 31 MHz, 64 to 260 MHz): 1090 MHz is out, HF FT8 in
    const RadioProfile hf = radioProfileForDriver("airspyhf");
    CHECK(hf.ranges.size() == 2);
    const auto onHf = computeFit(d, hf, ants({Antenna::LongWire, Antenna::RoofScanner}), cat);
    CHECK(groupOf(onHf, "adsb-decoder") == Group::Needs && groupOf(onHf, "wefax-decoder") == Group::Works);
    // a radio the tree has no range for: band plugins are "may work weakly" (never "needs"), the ones with no band still fit
    RadioProfile unknown = radioProfileForDriver("soapy-something");
    CHECK(!unknown.rangeKnown);
    const auto onUnknown = computeFit(d, unknown, ants({Antenna::LongWire}), cat);
    CHECK(groupOf(onUnknown, "adsb-decoder") == Group::Weak && groupOf(onUnknown, "antenna-calculators") == Group::Works);
    // NO radio at all (the "I don't have a radio yet" path): only what needs no radio fits
    const auto none = computeFit(d, noRadioProfile(), ants({Antenna::LongWire}), cat);
    CHECK(groupOf(none, "antenna-calculators") == Group::Works && groupOf(none, "ft8-decoder") == Group::Needs && groupOf(none, "survey-engine") == Group::Needs);
    // the driver table is the tree's own: each of these is the number in the driver's header
    CHECK(radioProfileForDriver("airspy").ranges[0].lo == 24.0e6 && radioProfileForDriver("rx888").ranges[0].lo == 10.0e3 && radioProfileForDriver("hackrf").ranges[0].hi == 6.0e9);
}

void testGroupsAndRows() {
    SetupData& d = realData();
    const auto cat = realCatalogue();
    const auto fit = computeFit(d, wideRadio(), ants({Antenna::LongWire, Antenna::RoofScanner}), cat);
    // THE THREE HELD PLUGINS ARE NEVER OFFERED, whatever the radio and antennas
    for (const char* held : {"fpv-detector", "ble-advertising", "tetra-decoder"}) { CHECK(fit.find(held) == nullptr && isHeldFromSetup(held)); }
    CHECK(cat.size() - fit.rows.size() == 2);                              // fpv-detector and ble-advertising are in the catalogue; tetra-decoder is not
    PluginCatalogEntry tetra;
    tetra.id = "tetra-decoder";
    tetra.name = "TETRA";
    auto withTetra = cat;
    withTetra.push_back(tetra);
    CHECK(computeFit(d, wideRadio(), ants({Antenna::LongWire}), withTetra).find("tetra-decoder") == nullptr);
    // EXPERIMENTAL IS NEVER TICKED TO START, even when it fits
    std::size_t experimentalWorks = 0, tickedExperimental = 0;
    for (const FitRow& r : fit.rows) {
        if (r.group == Group::Works && r.experimental) { ++experimentalWorks; }
        if (r.ticked && r.experimental) { ++tickedExperimental; }
        if (r.group != Group::Works) { CHECK(!r.ticked); }               // nothing outside Works is ticked
    }
    CHECK(experimentalWorks > 0 && tickedExperimental == 0);
    // "INSTALL ALL N" COUNTS ONLY THE TICKED WORKS ROWS
    std::size_t works = fit.count(Group::Works), ticked = 0;
    for (const FitRow& r : fit.rows) { if (r.group == Group::Works && !r.experimental) { ++ticked; } }
    CHECK(fit.installAllCount() == ticked && fit.installAllCount() < works && fit.installAllIds().size() == ticked);
    CHECK(fit.installAllCount() > 0);
    // PLUGINS KEPT OUT OF THE ONE-CLICK INSTALL land in Choose with a reason, and are never ticked: companions (another program), apt (recordings only), dvb (no frequency named)
    for (const char* id : {"companion-multimon", "apt-decoder", "dvb-receiver", "freedv-rx", "nrsc5-radio-dynamic"}) {
        CHECK(groupOf(fit, id) == Group::Choose && !fit.find(id)->ticked && !fit.find(id)->reason.empty());
    }
    // A LEGAL NOTICE shows that it has one, and carries it
    const FitRow* pocsag = fit.find("pocsag-decoder");
    CHECK(pocsag != nullptr && pocsag->hasLegalNotice && !pocsag->legalNotice.empty());
    const FitRow* aprs = fit.find("aprs-decoder");
    CHECK(aprs != nullptr && !aprs->hasLegalNotice);
    // the four groups come out in order, Works first, and by name within a group
    Group last = Group::Works;
    for (const FitRow& r : fit.rows) { CHECK(static_cast<int>(r.group) >= static_cast<int>(last)); last = r.group; }
    // the plugins that need no radio band always fit, with a radio or without one
    for (const char* id : {"antenna-calculators", "openmaptiles-basemap", "satellites"}) {
        CHECK(groupOf(fit, id) == Group::Works);
        CHECK(groupOf(computeFit(d, noRadioProfile(), ants({Antenna::DontKnow}), cat), id) == Group::Works);
    }
}

void testLocationFlag() {
    SetupData& d = realData();
    const auto cat = realCatalogue();
    const auto fit = computeFit(d, wideRadio(), ants({Antenna::RoofScanner}), cat);
    // A4: a plugin that needs the position is still offered and installed, and flagged
    for (const char* id : {"adsb-decoder", "satellites", "propagation-tools", "solar-system-view"}) {
        const FitRow* r = fit.find(id);
        CHECK(r != nullptr && r->needsLocation);
    }
    CHECK(!fit.find("aprs-decoder")->needsLocation && !fit.find("antenna-calculators")->needsLocation);
    // the catalogue's own field can add it too
    PluginCatalogEntry e;
    e.id = "aprs-decoder";
    e.name = "APRS";
    e.setupNeedsLocation = true;
    CHECK(pluginNeedsLocation(d, e));
}

void testCatalogueFieldsWin() {
    SetupData& d = realData();
    // the optional catalogue fields, read by the real parser (and a wrong type costs the field only)
    const std::string good = R"({"schemaVersion":1,"plugins":[
      {"id":"aprs-decoder","name":"APRS","version":"1.0.0","abiVersion":)" + std::to_string(CASCADE_PLUGIN_ABI_VERSION) + R"(,"platforms":[],
       "setupBands":[[1000000,2000000],[3000000,3000000]],"setupNeedsLocation":true},
      {"id":"adsb-decoder","name":"ADSB","version":"1.0.0","abiVersion":)" + std::to_string(CASCADE_PLUGIN_ABI_VERSION) + R"(,"platforms":[],"setupBandFree":true},
      {"id":"cw-decoder","name":"CW","version":"1.0.0","abiVersion":)" + std::to_string(CASCADE_PLUGIN_ABI_VERSION) + R"(,"platforms":[],
       "setupBands":"nope","setupBandFree":"yes","setupNeedsLocation":5}]})";
    std::vector<PluginCatalogEntry> entries;
    std::string err;
    std::vector<std::string> report;
    CHECK(PluginRepo::parseIndex(good, entries, err, &report) && entries.size() == 3);
    if (entries.size() == 3) {
        CHECK(entries[0].setupBandsGiven && entries[0].setupBandsHz.size() == 2 && entries[0].setupNeedsLocation);
        CHECK(entries[1].setupBandFree && !entries[1].setupBandsGiven);
        CHECK(!entries[2].setupBandsGiven && !entries[2].setupBandFree && !entries[2].setupNeedsLocation && report.size() >= 3);   // dropped, said why
        // the catalogue's band field WINS over the file: APRS now listens at 1-2 MHz, which an RTL-SDR does not reach (the file says 144 MHz, which it does)
        const RadioProfile rtl = radioProfileForDriver("rtlsdr");
        CHECK(groupOf(computeFit(d, rtl, ants({Antenna::RoofScanner}), {entries[0]}), "aprs-decoder") == Group::Needs);
        // and "band free" makes the ADS-B decoder (1090 MHz in the file) fit a radio that cannot reach it, antennas aside
        CHECK(groupOf(computeFit(d, radioProfileForDriver("airspyhf"), ants({Antenna::LongWire}), {entries[1]}), "adsb-decoder") == Group::Works);
        // without the field the file decides
        PluginCatalogEntry plain;
        plain.id = "aprs-decoder";
        plain.name = "APRS";
        CHECK(groupOf(computeFit(d, rtl, ants({Antenna::RoofScanner}), {plain}), "aprs-decoder") == Group::Works);
    }
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------
class StandInInstaller : public PluginInstallPort {
public:
    std::set<std::string> failIds;
    std::string offlineAt;
    std::vector<std::pair<std::string, std::string>> calls;
    InstallResult install(const PluginCatalogEntry& e, const std::string& dir) override {
        calls.emplace_back(e.id, dir);
        InstallResult r;
        if (!offlineAt.empty() && e.id == offlineAt) { r.offline = true; r.error = "no route to host"; return r; }
        if (failIds.count(e.id) != 0) { r.error = "hash mismatch"; return r; }
        r.ok = true;
        return r;
    }
};

void testInstall() {
    const auto cat = realCatalogue();
    {   // all go in, to the folder given, in order
        StandInInstaller port;
        const InstallReport rep = installPlugins(port, cat, {"aprs-decoder", "cw-decoder", "ft8-decoder"}, "D:/scratch/user-a/plugins");
        CHECK(rep.installed.size() == 3 && rep.failed.empty() && !rep.offline && rep.line.empty());
        CHECK(port.calls.size() == 3 && port.calls[0].second == "D:/scratch/user-a/plugins" && port.calls[2].first == "ft8-decoder");
    }
    {   // one failed download never stops the others, and the line says how many
        StandInInstaller port;
        port.failIds = {"cw-decoder"};
        const InstallReport rep = installPlugins(port, cat, {"aprs-decoder", "cw-decoder", "ft8-decoder"}, "d");
        CHECK(rep.installed.size() == 2 && rep.failed.size() == 1 && rep.failed[0] == "cw-decoder" && !rep.offline);
        CHECK(rep.line.find("1 plugins") != std::string::npos && rep.line.find("plugin store") != std::string::npos);
    }
    {   // NO INTERNET: the loop stops at the first, says so in ONE line, and setup goes on (nothing throws)
        StandInInstaller port;
        port.offlineAt = "aprs-decoder";
        const InstallReport rep = installPlugins(port, cat, {"aprs-decoder", "cw-decoder", "ft8-decoder"}, "d");
        CHECK(rep.offline && rep.installed.empty() && rep.failed.size() == 3 && port.calls.size() == 1);
        CHECK(!rep.line.empty() && rep.line.find('\n') == std::string::npos && rep.line.find("plugin store") != std::string::npos);
    }
    {   // a held plugin or an unknown id is never handed to the installer
        StandInInstaller port;
        const InstallReport rep = installPlugins(port, cat, {"fpv-detector", "ble-advertising", "no-such-plugin"}, "d");
        CHECK(rep.installed.empty() && rep.failed.size() == 3 && port.calls.empty());
    }
    {   // an installer that throws is a failed install, not a crash
        struct Throwing : PluginInstallPort { InstallResult install(const PluginCatalogEntry&, const std::string&) override { throw 1; } } port;
        const InstallReport rep = installPlugins(port, cat, {"aprs-decoder"}, "d");
        CHECK(rep.failed.size() == 1);
    }
}

void testPluginFolder() {
    // THE RIGHT USER'S FOLDER. Setup always runs as the ordinary user (A6), so the choice is the plugin host's own rule for THAT account: a program folder only the installer can write
    // is not used; the user's own per-user folder is.
    const std::string progFiles = "C:/Program Files/FoxSDR", userA = "C:/Users/alice/AppData/Local/foxsdr/plugins", userB = "C:/Users/bob/AppData/Local/foxsdr/plugins";
    CHECK(choosePluginsDir(progFiles, userA, false, false) == userA);        // an ordinary user: Program Files is not writable
    CHECK(choosePluginsDir(progFiles, userB, false, false) == userB);        // another account gets its own
    CHECK(choosePluginsDir("D:/portable/FoxSDR/plugins", userA, true, false) == "D:/portable/FoxSDR/plugins");   // a copy the user owns keeps its plugins beside the program
    CHECK(choosePluginsDir(progFiles, userA, true, true) == userA);          // inside a Store package the per-user folder is always used
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------
void writeOwnerTable(const char* path) {
    SetupData& d = realData();
    const auto cat = realCatalogue();
    const RadioProfile wide = wideRadio();     // a radio that reaches every band: the table answers "does the ANTENNA suit it"
    std::vector<FitResult> per;
    for (int i = 0; i < kAntennaCount; ++i) { per.push_back(computeFit(d, wide, ants({static_cast<Antenna>(i)}), cat)); }
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << "| plugin | experimental |";
    for (int i = 0; i < kAntennaCount; ++i) { f << " " << d.reach(static_cast<Antenna>(i)).label << " |"; }
    f << "\n|---|---|";
    for (int i = 0; i < kAntennaCount; ++i) { f << "---|"; }
    f << "\n";
    for (const PluginCatalogEntry& e : cat) {
        if (isHeldFromSetup(e.id)) { continue; }
        f << "| " << e.name << " (`" << e.id << "`) | " << (e.experimental ? "yes" : "") << " |";
        for (int i = 0; i < kAntennaCount; ++i) {
            const FitRow* r = per[static_cast<std::size_t>(i)].find(e.id);
            const char* w = "?";
            if (r != nullptr) {
                switch (r->group) {
                    case Group::Works: w = "works"; break;
                    case Group::Weak: w = "weak"; break;
                    case Group::Needs: w = "no"; break;
                    case Group::Choose: w = "not judged"; break;
                }
            }
            f << " " << w << " |";
        }
        f << "\n";
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--owner-table") == 0) { writeOwnerTable(argv[2]); return 0; }
    testDataCoversEveryCatalogueId();
    testDataLoaderRefusals();
    testAntennaSet();
    testFitEachAntennaAlone();
    testFitUnionOfAntennas();
    testFitRadioLimits();
    testGroupsAndRows();
    testLocationFlag();
    testCatalogueFieldsWin();
    testInstall();
    testPluginFolder();
    return testSummary("test_setup_fit");
}
