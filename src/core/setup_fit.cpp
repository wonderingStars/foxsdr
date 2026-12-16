// setup_fit.cpp - see setup_fit.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_fit.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "core/i18n.hpp"
#include "core/patch_quickstart.hpp"
#include "core/plugin_host.hpp"

namespace fs = std::filesystem;
using nlohmann::json;
using cascade::i18n::tr;

namespace cascade::core::setup {
namespace {

// ---- the words (every one through tr(); tools/i18n_keys.py reads FOX_TR_NOOP) -------------------------------------------------------------------------------------------
constexpr const char* kAntLabels[kAntennaCount] = {FOX_TR_NOOP("Small antenna from the box"), FOX_TR_NOOP("Two telescopic rods"), FOX_TR_NOOP("Long wire"),
                                                   FOX_TR_NOOP("Roof or scanner antenna"), FOX_TR_NOOP("Aircraft antenna"), FOX_TR_NOOP("I don't know")};
constexpr const char* kAntBlurbs[kAntennaCount] = {FOX_TR_NOOP("Short rod on a magnetic base"), FOX_TR_NOOP("The kit with a small tripod"), FOX_TR_NOOP("Metres of wire, indoors or out"),
                                                   FOX_TR_NOOP("Outdoor, on a mast or the roof"), FOX_TR_NOOP("A short stick made for 1090 MHz"), FOX_TR_NOOP("We'll pick the safe choices")};
constexpr const char* kAntIds[kAntennaCount] = {"box-whip", "telescopic-rods", "long-wire", "roof-scanner", "aircraft-stick", "dont-know"};

constexpr const char* kWorks = FOX_TR_NOOP("Your radio and your antennas suit this.");
constexpr const char* kWorksFree = FOX_TR_NOOP("It needs no radio band, so it works with any setup.");
constexpr const char* kWorksTuned = FOX_TR_NOOP("It works on whatever you tune to.");
constexpr const char* kWeakPart = FOX_TR_NOOP("Your radio reaches only part of where this listens.");
constexpr const char* kWeakAerial = FOX_TR_NOOP("Your antennas hear this weakly. A better antenna would help.");
constexpr const char* kWeakUnknownRadio = FOX_TR_NOOP("FoxSDR can't yet tell what this radio can tune, so this may or may not work.");
constexpr const char* kNeedsRadio = FOX_TR_NOOP("Your radio can't tune where this listens.");
constexpr const char* kNeedsAerial = FOX_TR_NOOP("None of your antennas suits this. It needs a different antenna.");
constexpr const char* kNeedsRate = FOX_TR_NOOP("Your radio can't take in a signal fast enough for this.");
constexpr const char* kNeedsARadio = FOX_TR_NOOP("This needs a radio, and you don't have one yet.");
constexpr const char* kChooseUnknown = FOX_TR_NOOP("We can't tell which frequencies this uses, so it is up to you.");
constexpr const char* kChooseDefault = FOX_TR_NOOP("This is up to you: it is not part of the one-click install.");
// The reasons the data file gives for a plugin kept out of "Install all" (plugin-bands.json "why"): listed so the string tools see them.
constexpr const char* kWhyStrings[] = {
    FOX_TR_NOOP("Needs the Codec 2 library, which you add yourself."),
    FOX_TR_NOOP("Needs another program that you install yourself."),
    FOX_TR_NOOP("Needs a library that you install yourself."),
    FOX_TR_NOOP("Works only from a recording: the satellites it listened to are switched off."),
    FOX_TR_NOOP("Works only from old recordings."),
    FOX_TR_NOOP("A developer sample, not a real decoder."),
};
constexpr const char* kLineOffline = FOX_TR_NOOP("FoxSDR could not reach the plugin store, so no plugins were installed. You can add them later from the plugin store.");
constexpr const char* kLineSome = FOX_TR_NOOP("%zu plugins could not be installed. You can add them later from the plugin store.");

std::string trWhy(const std::string& why) {
    if (why.empty()) { return tr(kChooseDefault); }
    for (const char* k : kWhyStrings) { if (why == k) { return tr(k); } }
    return why;
}

// ---- intervals -----------------------------------------------------------------------------------------------------------------------------------------------------------
std::vector<HzRange> mergeRanges(std::vector<HzRange> v) {
    std::sort(v.begin(), v.end(), [](const HzRange& a, const HzRange& b) { return a.lo < b.lo; });
    std::vector<HzRange> out;
    for (const HzRange& r : v) {
        if (!out.empty() && r.lo <= out.back().hi) { out.back().hi = std::max(out.back().hi, r.hi); } else { out.push_back(r); }
    }
    return out;
}
bool coveredBy(const std::vector<HzRange>& merged, HzRange r) {
    for (const HzRange& m : merged) { if (r.lo >= m.lo && r.hi <= m.hi) { return true; } }
    return false;
}
// The parts of `r` inside the merged ranges.
std::vector<HzRange> intersect(const std::vector<HzRange>& merged, HzRange r) {
    std::vector<HzRange> out;
    for (const HzRange& m : merged) {
        const double lo = std::max(m.lo, r.lo), hi = std::min(m.hi, r.hi);
        if (lo <= hi) { out.push_back({lo, hi}); }
    }
    return out;
}
std::vector<HzRange> radioMerged(const RadioProfile& radio) { return mergeRanges(radio.ranges); }

std::string lower(std::string s) { for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); } return s; }

bool readRange(const json& j, HzRange& out) {
    if (!j.is_array() || j.size() != 2 || !j[0].is_number() || !j[1].is_number()) { return false; }
    out.lo = j[0].get<double>();
    out.hi = j[1].get<double>();
    return std::isfinite(out.lo) && std::isfinite(out.hi) && out.lo >= 0.0 && out.lo <= out.hi;
}
bool readRanges(const json& j, const char* key, std::vector<HzRange>& out, std::string& error, const std::string& where) {
    out.clear();
    const auto it = j.find(key);
    if (it == j.end()) { return true; }
    if (!it->is_array()) { error = where + ": \"" + std::string(key) + "\" is not an array"; return false; }
    for (const json& rj : *it) {
        HzRange r;
        if (!readRange(rj, r)) { error = where + ": \"" + std::string(key) + "\" holds a range that is not [low, high] in Hz"; return false; }
        out.push_back(r);
    }
    return true;
}

bool bandKindFromWord(const std::string& w, BandKind& k) {
    if (w == "bands") { k = BandKind::Bands; return true; }
    if (w == "free") { k = BandKind::Free; return true; }
    if (w == "any-tuned") { k = BandKind::AnyTuned; return true; }
    if (w == "choose-only") { k = BandKind::ChooseOnly; return true; }
    if (w == "unknown") { k = BandKind::Unknown; return true; }
    return false;
}

constexpr const char* kHeld[] = {"fpv-detector", "ble-advertising", "tetra-decoder"};

int groupOrder(Group g) { return static_cast<int>(g); }

}  // namespace

// ============================================================ antennas ============================================================
const char* antennaId(Antenna a) { return kAntIds[static_cast<int>(a)]; }
const char* antennaLabel(Antenna a) { return kAntLabels[static_cast<int>(a)]; }
const char* antennaBlurb(Antenna a) { return kAntBlurbs[static_cast<int>(a)]; }
bool antennaFromId(const std::string& id, Antenna& out) {
    for (int i = 0; i < kAntennaCount; ++i) { if (id == kAntIds[i]) { out = static_cast<Antenna>(i); return true; } }
    return false;
}

bool AntennaSet::set(Antenna a, bool on) {
    if (!on) { return set_.erase(a) != 0; }
    if (a == Antenna::DontKnow) {
        const bool changed = set_.size() != 1 || set_.count(a) == 0;
        set_.clear();
        set_.insert(a);
        return changed;
    }
    bool changed = set_.erase(Antenna::DontKnow) != 0;
    changed = set_.insert(a).second || changed;
    return changed;
}
void AntennaSet::toggle(Antenna a) { set(a, !has(a)); }
std::vector<std::string> AntennaSet::ids() const {
    std::vector<std::string> out;
    for (int i = 0; i < kAntennaCount; ++i) { if (set_.count(static_cast<Antenna>(i)) != 0) { out.push_back(kAntIds[i]); } }
    return out;
}
AntennaSet AntennaSet::fromIds(const std::vector<std::string>& ids) {
    AntennaSet s;
    for (const std::string& id : ids) {
        Antenna a;
        if (antennaFromId(id, a)) { s.set(a, true); }
    }
    return s;
}

// ============================================================ the data files ============================================================
std::string SetupData::defaultDir() {
    fs::path exe;
#ifdef _WIN32
    char buf[MAX_PATH];
    const DWORD n = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    if (n > 0 && n < sizeof(buf)) { exe = fs::path(std::string(buf, n)); }
#else
    std::error_code ec;
    const fs::path link = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) { exe = link; }
#endif
    const fs::path dir = exe.empty() ? fs::path() : exe.parent_path();
    return (dir / "resources" / "setup").string();
}

bool SetupData::loadBandsText(const std::string& text, std::string& error) {
    json doc;
    try { doc = json::parse(text); } catch (const std::exception& e) { error = std::string("plugin-bands.json: ") + e.what(); return false; }
    if (!doc.is_object() || !doc.contains("plugins") || !doc["plugins"].is_object()) { error = "plugin-bands.json: no \"plugins\" object"; return false; }
    std::vector<Entry> rows;
    for (auto it = doc["plugins"].begin(); it != doc["plugins"].end(); ++it) {
        const json& pj = it.value();
        const std::string where = "plugin-bands.json \"" + it.key() + "\"";
        if (!pj.is_object()) { error = where + " is not an object"; return false; }
        Entry e;
        e.id = it.key();
        const std::string kind = pj.value("kind", std::string());
        if (!bandKindFromWord(kind, e.row.kind)) { error = where + ": unknown kind \"" + kind + "\""; return false; }
        if (!readRanges(pj, "bands", e.row.bands, error, where)) { return false; }
        if (e.row.kind == BandKind::Bands && e.row.bands.empty()) { error = where + ": kind \"bands\" with no bands"; return false; }
        e.row.minSampleRateHz = pj.value("minSampleRateHz", 0.0);
        e.row.needsLocation = pj.value("needsLocation", false);
        e.row.why = pj.value("why", std::string());
        e.row.source = pj.value("source", std::string());
        e.row.note = pj.value("note", std::string());
        rows.push_back(std::move(e));
    }
    bands_ = std::move(rows);
    return true;
}

bool SetupData::loadReachText(const std::string& text, std::string& error) {
    json doc;
    try { doc = json::parse(text); } catch (const std::exception& e) { error = std::string("antenna-reach.json: ") + e.what(); return false; }
    if (!doc.is_object() || !doc.contains("antennas") || !doc["antennas"].is_object()) { error = "antenna-reach.json: no \"antennas\" object"; return false; }
    AntennaReach loaded[kAntennaCount];
    for (int i = 0; i < kAntennaCount; ++i) {
        const auto it = doc["antennas"].find(kAntIds[i]);
        if (it == doc["antennas"].end() || !it->is_object()) { error = std::string("antenna-reach.json: no row for \"") + kAntIds[i] + "\""; return false; }
        const std::string where = std::string("antenna-reach.json \"") + kAntIds[i] + "\"";
        if (!readRanges(*it, "well", loaded[i].well, error, where) || !readRanges(*it, "weak", loaded[i].weak, error, where)) { return false; }
        loaded[i].label = it->value("label", std::string());
        loaded[i].blurb = it->value("blurb", std::string());
        loaded[i].reasoning = it->value("reasoning", std::string());
    }
    for (int i = 0; i < kAntennaCount; ++i) { reach_[i] = std::move(loaded[i]); }
    reachStatus_ = doc.value("status", std::string());
    reachLoaded_ = true;
    return true;
}

bool SetupData::loadDir(const std::string& dir, std::string& error) {
    const auto slurp = [](const fs::path& p, std::string& out) {
        std::ifstream f(p, std::ios::binary);
        if (!f) { return false; }
        std::ostringstream ss;
        ss << f.rdbuf();
        out = ss.str();
        return true;
    };
    std::string bandsText, reachText;
    if (!slurp(fs::path(dir) / "plugin-bands.json", bandsText)) { error = "cannot read " + (fs::path(dir) / "plugin-bands.json").string(); return false; }
    if (!slurp(fs::path(dir) / "antenna-reach.json", reachText)) { error = "cannot read " + (fs::path(dir) / "antenna-reach.json").string(); return false; }
    return loadBandsText(bandsText, error) && loadReachText(reachText, error);
}

const BandRow* SetupData::band(const std::string& id) const {
    for (const Entry& e : bands_) { if (e.id == id) { return &e.row; } }
    return nullptr;
}
std::vector<std::string> SetupData::bandIds() const {
    std::vector<std::string> out;
    for (const Entry& e : bands_) { out.push_back(e.id); }
    return out;
}

// ============================================================ the radio ============================================================
RadioProfile radioProfileForDriver(const std::string& driver) {
    RadioProfile p;
    p.name = driver;
    if (driver == "airspyhf") {
        // Two bands with a real gap between them (core/patch_quickstart.hpp radioFit, from airspyhf_protocol.hpp).
        p.ranges = {{9.0e3, 31.0e6}, {64.0e6, 260.0e6}};
        return p;
    }
    const patch::FitAnswer a = patch::radioFit(driver + "|", 0.0, 0.0);
    if (a.why == patch::FitWhy::RangeUnknown || a.hiHz <= 0.0) {
        p.rangeKnown = false;
        return p;
    }
    p.ranges = {{a.loHz, a.hiHz}};
    if (driver == "rtlsdr") { p.maxSampleRateHz = 3.2e6; }     // the RTL2832U's top rate: patch_quickstart.hpp radioFit "rateHz > 3.2e6"
    if (driver == "hackrf") { p.maxSampleRateHz = 20.0e6; }    // patch_quickstart.hpp kRanges
    return p;
}
RadioProfile noRadioProfile() {
    RadioProfile p;
    p.present = false;
    p.rangeKnown = false;
    return p;
}

int radioCoverageOfRange(const RadioProfile& radio, HzRange r) {
    const std::vector<HzRange> m = radioMerged(radio);
    if (coveredBy(m, r)) { return 2; }
    return intersect(m, r).empty() ? 0 : 1;
}

Grade antennaGradeForRange(const SetupData& data, const AntennaSet& antennas, HzRange r) {
    std::vector<HzRange> well, weak;
    for (Antenna a : antennas.items()) {
        const AntennaReach& ar = data.reach(a);
        well.insert(well.end(), ar.well.begin(), ar.well.end());
        weak.insert(weak.end(), ar.weak.begin(), ar.weak.end());
    }
    const std::vector<HzRange> mw = mergeRanges(well);
    if (coveredBy(mw, r)) { return Grade::Well; }
    std::vector<HzRange> any = well;
    any.insert(any.end(), weak.begin(), weak.end());
    return coveredBy(mergeRanges(any), r) ? Grade::Weak : Grade::No;
}

bool isHeldFromSetup(const std::string& id) {
    for (const char* h : kHeld) { if (id == h) { return true; } }
    return false;
}

bool pluginNeedsLocation(const SetupData& data, const PluginCatalogEntry& e) {
    if (e.setupNeedsLocation) { return true; }
    const BandRow* r = data.band(e.id);
    return r != nullptr && r->needsLocation;
}

// ============================================================ the fit ============================================================
std::size_t FitResult::count(Group g) const {
    std::size_t n = 0;
    for (const FitRow& r : rows) { if (r.group == g) { ++n; } }
    return n;
}
std::size_t FitResult::installAllCount() const {
    std::size_t n = 0;
    for (const FitRow& r : rows) { if (r.ticked) { ++n; } }
    return n;
}
std::vector<std::string> FitResult::installAllIds() const {
    std::vector<std::string> out;
    for (const FitRow& r : rows) { if (r.ticked) { out.push_back(r.id); } }
    return out;
}
const FitRow* FitResult::find(const std::string& id) const {
    for (const FitRow& r : rows) { if (r.id == id) { return &r; } }
    return nullptr;
}

FitResult computeFit(const SetupData& data, const RadioProfile& radio, const AntennaSet& antennasIn, const std::vector<PluginCatalogEntry>& catalogue) {
    // Nothing ticked is judged as "I don't know": the safe choices.
    AntennaSet antennas = antennasIn;
    if (antennas.empty()) { antennas.set(Antenna::DontKnow, true); }

    FitResult out;
    for (const PluginCatalogEntry& e : catalogue) {
        if (isHeldFromSetup(e.id)) { continue; }
        FitRow r;
        r.id = e.id;
        r.name = e.name;
        r.summary = e.summary;
        r.category = e.category;
        r.experimental = e.experimental;
        r.hasLegalNotice = !e.legalNotice.empty();
        r.legalNotice = e.legalNotice;
        r.needsLocation = pluginNeedsLocation(data, e);

        // The row to judge by: the catalogue's own field wins over the file.
        BandRow row;
        if (const BandRow* f = data.band(e.id)) { row = *f; } else { row.kind = BandKind::Unknown; }
        if (e.setupBandFree) {
            row.kind = BandKind::Free;
        } else if (e.setupBandsGiven && !e.setupBandsHz.empty()) {
            row.kind = BandKind::Bands;
            row.bands.clear();
            for (const auto& b : e.setupBandsHz) { row.bands.push_back({b.first, b.second}); }
        }

        switch (row.kind) {
            case BandKind::Free:
                r.group = Group::Works;
                r.reason = tr(kWorksFree);
                break;
            case BandKind::AnyTuned:
                if (!radio.present) { r.group = Group::Needs; r.reason = tr(kNeedsARadio); } else { r.group = Group::Works; r.reason = tr(kWorksTuned); }
                break;
            case BandKind::Unknown:
                r.group = Group::Choose;
                r.reason = tr(kChooseUnknown);
                break;
            case BandKind::ChooseOnly:
                r.group = Group::Choose;
                r.ownSoftware = true;
                r.reason = trWhy(row.why);
                break;
            case BandKind::Bands: {
                if (!radio.present) { r.group = Group::Needs; r.reason = tr(kNeedsARadio); break; }
                if (!radio.rangeKnown) { r.group = Group::Weak; r.reason = tr(kWeakUnknownRadio); break; }
                if (row.minSampleRateHz > 0.0 && radio.maxSampleRateHz > 0.0 && radio.maxSampleRateHz < row.minSampleRateHz) {
                    r.group = Group::Needs;
                    r.reason = tr(kNeedsRate);
                    break;
                }
                bool anyRadio = false, works = false, weak = false, partial = false;
                const std::vector<HzRange> merged = radioMerged(radio);
                for (const HzRange& b : row.bands) {
                    const int cov = radioCoverageOfRange(radio, b);
                    if (cov == 0) { continue; }
                    anyRadio = true;
                    if (cov == 2) {
                        const Grade g = antennaGradeForRange(data, antennas, b);
                        if (g == Grade::Well) { works = true; } else if (g == Grade::Weak) { weak = true; }
                    } else {
                        Grade best = Grade::No;
                        for (const HzRange& piece : intersect(merged, b)) { best = std::max(best, antennaGradeForRange(data, antennas, piece)); }
                        if (best != Grade::No) { weak = true; partial = true; }
                    }
                }
                if (works) { r.group = Group::Works; r.reason = tr(kWorks); }
                else if (weak) { r.group = Group::Weak; r.reason = tr(partial ? kWeakPart : kWeakAerial); }
                else if (!anyRadio) { r.group = Group::Needs; r.reason = tr(kNeedsRadio); }
                else { r.group = Group::Needs; r.reason = tr(kNeedsAerial); }
                break;
            }
        }
        r.ticked = r.group == Group::Works && !r.experimental;
        out.rows.push_back(std::move(r));
    }
    std::stable_sort(out.rows.begin(), out.rows.end(), [](const FitRow& a, const FitRow& b) {
        if (a.group != b.group) { return groupOrder(a.group) < groupOrder(b.group); }
        return lower(a.name) < lower(b.name);
    });
    return out;
}

// ============================================================ installing ============================================================
InstallReport installPlugins(PluginInstallPort& port, const std::vector<PluginCatalogEntry>& catalogue, const std::vector<std::string>& ids, const std::string& pluginsDir) {
    InstallReport rep;
    for (const std::string& id : ids) {
        const PluginCatalogEntry* entry = nullptr;
        for (const PluginCatalogEntry& e : catalogue) { if (e.id == id) { entry = &e; break; } }
        if (entry == nullptr || isHeldFromSetup(id)) { rep.failed.push_back(id); continue; }
        InstallResult res;
        try { res = port.install(*entry, pluginsDir); } catch (...) { res.ok = false; res.error = "install failed"; }
        if (res.ok) { rep.installed.push_back(id); continue; }
        rep.failed.push_back(id);
        if (res.offline) {   // every later one would fail the same way: they are not tried, and are counted as not installed
            rep.offline = true;
            for (std::size_t k = rep.installed.size() + rep.failed.size(); k < ids.size(); ++k) { rep.failed.push_back(ids[k]); }
            break;
        }
    }
    if (rep.offline) {
        rep.line = tr(kLineOffline);
    } else if (!rep.failed.empty()) {
        std::string line = tr(kLineSome);
        const std::size_t at = line.find("%zu");
        if (at != std::string::npos) { line.replace(at, 3, std::to_string(rep.failed.size())); }
        rep.line = line;
    }
    return rep;
}

std::string choosePluginsDir(const std::string& exeDir, const std::string& userDir, bool exeDirWritable, bool packaged) {
    return PluginHost::choosePluginDir(exeDir, userDir, exeDirWritable, packaged);
}

}  // namespace cascade::core::setup
