// simple_view_logic.cpp - THE SIMPLE VIEW'S PURE RULES (simple_view_logic.hpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "simple_view_logic.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <cctype>
#include <map>

#include "core/utf8_text.hpp"
#include "core/i18n.hpp"
#include "core/plugin_run.hpp"

namespace foxsdr::simpleview {

namespace cc = cascade::core;
using slintkit::PluginRow;
using slintkit::Section;

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kDeg = kPi / 180.0;
constexpr double kEarthKm = 6371.0;
constexpr double kStationNearHz = 50e3;   // a tuned frequency this close to a station is on it
constexpr double kGridHz = 100e3;         // the FM look's grid (core/first_sound.cpp kGridHz)
}  // namespace

// ---- the saved choice ----
bool simpleOfSaved(const std::string& body) { return body == "1"; }
std::string savedOfSimple(bool simple) { return simple ? "1" : std::string(); }

// ---- the rail ----
std::string railIdOf(const std::string& file) { return "plugin:" + file; }

bool isPluginId(const std::string& id, std::string* file) {
    const std::string prefix = "plugin:";
    if (id.size() <= prefix.size() || id.compare(0, prefix.size(), prefix) != 0) { return false; }
    if (file != nullptr) { *file = id.substr(prefix.size()); }
    return true;
}

bool hasFace(const PluginRow& r) {
    if (!r.loaded) { return false; }
    for (const Section s : slintkit::sectionsOf(r, false)) { if (s != Section::About && s != Section::Settings) { return true; } }
    return false;
}

FaceKind faceKindOf(const PluginRow& r) {
    std::string id = !r.runId.empty() ? r.runId : r.file;
    std::transform(id.begin(), id.end(), id.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return id.rfind("adsb", 0) == 0 ? FaceKind::Aircraft : FaceKind::Generic;
}

// A MAP ONLY WHERE POSITIONS ARE THE RESULT (0.99.122; a map came first for anything that declared one, so DAB, ACARS, POCSAG and FT8 showed an empty world). It declares a map, does not turn audio into
// text, draw an instrument or a picture or play sound, and the catalogue does not file it under paging and meters or broadcast (no record: the declarations decide).
static bool positionsFirst(const PluginRow& r) {
    constexpr std::uint32_t kElsewise = CASCADE_CAP_DECODER | CASCADE_CAP_INSTRUMENT | CASCADE_CAP_IMAGE_DECODER | CASCADE_CAP_AUDIO_OUT;
    return (r.caps & CASCADE_CAP_TRACK_SOURCE) != 0u && (r.caps & kElsewise) == 0u && r.category != "meters-paging" && r.category != "broadcast";
}

std::string simpleLookNote(const std::string& standard) {
    if (standard != cascade::i18n::tr("The chosen source cannot look for stations. Choose a radio that receives FM, then look again.")) { return standard; }
    return cascade::core::formatText(cascade::i18n::tr("No radio that receives FM is ready. Connect one, or press \"%s\" and choose it there."), cascade::i18n::tr("Show all controls"));
}

SourceFace sourceFace(SourceKind kind) {
    SourceFace f;
    if (kind == SourceKind::Test || kind == SourceKind::StandIn) {
        // The test radio is meant to be audible: the line says where the sound and the picture come from. No station is offered on it.
        f.note = kind == SourceKind::Test ? cascade::i18n::tr("No radio is in use. What you see and hear is FoxSDR's own test signal, not a real station.")
                                          : cascade::i18n::tr("Your radio did not open. What you see and hear is FoxSDR's own test signal, not a real station.");
        f.key = cascade::i18n::tr("Set up a radio");
        f.playing = cascade::i18n::tr("Playing the test signal");
        f.stations = f.search = f.steps = false;
    } else if (kind == SourceKind::Recording || kind == SourceKind::SoundCard) {
        f.note = kind == SourceKind::Recording ? cascade::i18n::tr("This is a recording played from a file, not a live radio.")
                                               : cascade::i18n::tr("The signal comes from your PC's sound card.");
        f.search = false;
    }
    return f;
}

Section faceSectionOf(const PluginRow& r) {
    const std::vector<Section> have = slintkit::sectionsOf(r, false);
    const auto has = [&](Section s) { return std::find(have.begin(), have.end(), s) != have.end(); };
    if (positionsFirst(r) && has(Section::Map)) { return Section::Map; }
    // something a person listens to (DAB, DMR, HD Radio) is its list of stations or calls; any other: its picture, instrument or table, else its decoded lines, else whatever map it has
    if ((r.caps & CASCADE_CAP_AUDIO_OUT) != 0u && has(Section::Table)) { return Section::Table; }
    for (const Section want : {Section::Picture, Section::Instrument, Section::Table, Section::Output, Section::Map}) {
        if (has(want)) { return want; }
    }
    return Section::About;
}

// ---- the short list (lane SV2) ----
namespace {
std::string lowered(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
std::string trimmed(const std::string& s) {
    const std::size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
bool endsWith(const std::string& s, const std::string& tail) { return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0; }

// THE ACTIVITIES A BEGINNER KNOWS, in the order they are offered: by the catalogue's plugin id.
constexpr const char* kBeginnerIds[] = {"adsb-decoder", "ais-decoder", "dab", "radiosonde-decoder", "apt-decoder", "lrpt-decoder", "satellites", "goes"};
constexpr int kBeginners = static_cast<int>(sizeof(kBeginnerIds) / sizeof(kBeginnerIds[0]));
int beginnerRank(const std::string& runId) {   // kBeginners for one that is not among them
    const std::string id = lowered(runId);
    for (int i = 0; i < kBeginners; ++i) { if (id == kBeginnerIds[i]) { return i; } }
    return kBeginners;
}
// The names that are friendlier than anything cut from the catalogue's; "" for every other plugin.
std::string friendlyName(const std::string& runId) {
    const std::string id = lowered(runId);
    if (id == "adsb-decoder") { return cascade::i18n::tr("Aircraft"); }
    if (id == "ais-decoder") { return cascade::i18n::tr("Ships"); }
    return std::string();
}
}  // namespace

std::vector<RailItem> railOf(const std::vector<PluginRow>& rows) {
    std::vector<RailItem> out;
    RailItem radio;
    radio.id = kRadioId;
    radio.label = everydayRadio();
    radio.kind = FaceKind::Radio;
    out.push_back(std::move(radio));
    std::vector<RailItem> plugins;
    for (const PluginRow& r : rows) {
        if (!hasFace(r)) { continue; }
        RailItem it;
        it.id = railIdOf(r.file);
        it.full = r.name.empty() ? r.file : r.name;
        it.runId = r.runId.empty() ? r.file : r.runId;
        const std::string friendly = friendlyName(it.runId);
        it.label = !friendly.empty() ? friendly : shortPluginName(it.full);
        it.kind = faceKindOf(r);
        it.file = r.file;
        // "running" is a plugin the person STARTED (Start pins it, run mode 1). One merely awake on Auto is not in use: a manual tune wakes the audio decoders for 30 s
        it.running = r.runMode == 1 && slintkit::simpleKey(r) == slintkit::SimpleKey::Stop && cascade::core::pluginCapsHaveLifecycle(r.caps);
        // a tool has no signal of its own to show or sound (uploaders, effects, calculators): the short list is for what a person listens to or watches
        it.tool = (r.caps & (CASCADE_CAP_DECODER | CASCADE_CAP_IQ_DECODER | CASCADE_CAP_IMAGE_DECODER | CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_AUDIO_OUT)) == 0u;
        plugins.push_back(std::move(it));
    }
    // two keys never read the same: plugins whose short names collide keep their whole names
    std::map<std::string, int> said;
    for (const RailItem& p : plugins) { ++said[lowered(p.label)]; }
    for (RailItem& p : plugins) { if (said[lowered(p.label)] > 1) { p.label = p.full; } }
    std::stable_sort(plugins.begin(), plugins.end(), [](const RailItem& a, const RailItem& b) {
        std::string x = a.label, y = b.label;
        std::transform(x.begin(), x.end(), x.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::transform(y.begin(), y.end(), y.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return x < y;
    });
    for (RailItem& p : plugins) { out.push_back(std::move(p)); }
    return out;
}

std::string shortPluginName(const std::string& name) {
    std::string s = name;
    // every "(...)" group, nested ones with their outer one
    for (std::size_t open = s.find('('); open != std::string::npos; open = s.find('(', open)) {
        int depth = 0;
        std::size_t close = open;
        for (; close < s.size(); ++close) {
            if (s[close] == '(') { ++depth; }
            if (s[close] == ')' && --depth == 0) { break; }
        }
        if (close >= s.size()) { break; }
        s.erase(open, close - open + 1);
    }
    // " - rtl_433 companion": the other program's name is for the tooltip
    if (endsWith(trimmed(s), " companion")) {
        const std::size_t dash = s.rfind(" - ");
        if (dash != std::string::npos && dash > 0) { s.erase(dash); }
    }
    s = trimmed(s);
    if (endsWith(s, " Decoder")) { s = trimmed(s.substr(0, s.size() - 8)); }
    for (std::size_t two = s.find("  "); two != std::string::npos; two = s.find("  ")) { s.erase(two, 1); }
    return s.empty() ? name : s;
}

std::vector<RailItem> shortRailOf(const std::vector<RailItem>& all, const std::string& chosen, const std::vector<std::string>& recent) {
    std::vector<RailItem> plugins, out;
    for (const RailItem& it : all) {
        if (it.kind == FaceKind::Radio) { out.push_back(it); } else { plugins.push_back(it); }
    }
    std::vector<std::size_t> take;
    const auto add = [&](std::size_t i) { if (take.size() < kShortList && std::find(take.begin(), take.end(), i) == take.end()) { take.push_back(i); } };
    const auto listed = [&](std::size_t i) { return !plugins[i].tool; };
    if (static_cast<std::size_t>(std::count_if(plugins.begin(), plugins.end(), [](const RailItem& it) { return !it.tool; })) <= kShortList) {
        for (std::size_t i = 0; i < plugins.size(); ++i) { if (listed(i) || plugins[i].id == chosen) { add(i); } }
    } else {
        for (std::size_t i = 0; i < plugins.size(); ++i) { if (plugins[i].id == chosen) { add(i); } }
        for (std::size_t i = 0; i < plugins.size(); ++i) { if (plugins[i].running && listed(i)) { add(i); } }
        for (const std::string& id : recent) {
            for (std::size_t i = 0; i < plugins.size(); ++i) { if (plugins[i].runId == id && listed(i)) { add(i); } }
        }
        for (int rank = 0; rank < kBeginners; ++rank) {
            for (std::size_t i = 0; i < plugins.size(); ++i) { if (beginnerRank(plugins[i].runId) == rank) { add(i); } }
        }
    }
    // a STABLE order, whatever put a key there: the beginner's activities in their order, then by name. A press never makes the keys jump.
    std::sort(take.begin(), take.end(), [&](std::size_t a, std::size_t b) {
        const int ra = beginnerRank(plugins[a].runId), rb = beginnerRank(plugins[b].runId);
        return ra != rb ? ra < rb : a < b;
    });
    for (const std::size_t i : take) { out.push_back(plugins[i]); }
    if (take.size() < plugins.size()) {
        RailItem more;
        more.id = kMoreId;
        more.label = cascade::i18n::tr("More");
        more.full = more.label;
        out.push_back(std::move(more));
    }
    return out;
}

std::vector<RailItem> searchRail(const std::vector<RailItem>& all, const std::string& typed) {
    const std::string want = lowered(trimmed(typed));
    if (want.empty()) { return all; }
    std::vector<RailItem> out;
    for (const RailItem& it : all) {
        if (lowered(it.label).find(want) != std::string::npos || lowered(it.full).find(want) != std::string::npos) { out.push_back(it); }
    }
    return out;
}

// ---- what Simple remembers on this PC ----
namespace {
std::vector<std::string> splitOn(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::size_t from = 0;
    while (from <= s.size()) {
        std::size_t at = s.find(sep, from);
        if (at == std::string::npos) { at = s.size(); }
        out.push_back(s.substr(from, at - from));
        from = at + 1;
    }
    return out;
}
bool goodRunId(const std::string& s) {
    if (s.empty() || s.size() > 64) { return false; }
    return std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isalnum(c) != 0 || c == '-' || c == '_' || c == '.'; });
}
bool wholeNumber(const std::string& s, long long& out) {
    if (s.empty() || s.size() > 14 || !std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) { return false; }
    out = std::stoll(s);
    return true;
}
constexpr std::size_t kStartedKept = 8;
constexpr std::size_t kGainsKept = 12;
constexpr std::size_t kMemoryChars = 1024;   // config.cpp drops a longer "simpleMemory" whole
// a gain stage's name as it can be kept in this text
bool goodStage(const std::string& s) { return !s.empty() && s.size() <= 32 && s.find_first_of(";:,=") == std::string::npos; }
std::string tenths(double db) { return std::to_string(std::llround(db * 10.0)); }
bool tenthsOf(const std::string& s, double& db) {
    long long v = 0;
    const bool negative = !s.empty() && s.front() == '-';
    if (!wholeNumber(negative ? s.substr(1) : s, v) || v > 100000) { return false; }
    db = (negative ? -v : v) / 10.0;
    return true;
}
}  // namespace

std::string memoryText(const Memory& m) {
    std::string out;
    const auto part = [&](const std::string& p) { if (!out.empty()) { out += ';'; } out += p; };
    std::string list;
    for (const std::string& id : m.recent) { if (goodRunId(id)) { list += (list.empty() ? "" : ",") + id; } }
    if (!list.empty()) { part("recent=" + list); }
    list.clear();
    for (const Started& s : m.started) {
        if (goodRunId(s.runId)) { list += (list.empty() ? "" : ",") + s.runId + ":" + std::to_string(s.modeBefore) + ":" + (s.hadSound ? "2" : (s.wasRunning ? "1" : "0")); }
    }
    if (!list.empty()) { part("started=" + list); }
    if (m.haveRadio) {
        part("radio=" + std::to_string(std::llround(m.tunedHz)) + "," + std::to_string(std::llround(m.centreHz)) + "," + std::to_string(std::llround(m.bandwidthHz)) + "," + std::to_string(m.demod));
    }
    if (m.gainHeld && goodStage(m.gainHeld->stage)) {
        part("gainheld=" + std::to_string(m.gainHeld->radio) + ":" + m.gainHeld->stage + ":" + (m.gainHeld->was.autoOn ? "1" : "0") + ":" + tenths(m.gainHeld->was.db));
    }
    // the gains last, newest first, and only as many as the config file takes
    list.clear();
    for (const simplegain::Choice& g : m.gains) {
        if (!goodRunId(g.page) || !goodStage(g.stage)) { continue; }
        const std::string one = g.page + ":" + g.stage + ":" + (g.set.autoOn ? std::string("a") : tenths(g.set.db));
        if (out.size() + list.size() + one.size() + 8 > kMemoryChars) { break; }
        list += (list.empty() ? "" : ",") + one;
    }
    if (!list.empty()) { part("gain=" + list); }
    return out;
}

Memory memoryOf(const std::string& text) {
    Memory m;
    for (const std::string& entry : splitOn(text, ';')) {
        const std::size_t eq = entry.find('=');
        if (eq == std::string::npos) { continue; }
        const std::string name = entry.substr(0, eq), body = entry.substr(eq + 1);
        if (name == "recent") {
            for (const std::string& id : splitOn(body, ',')) { if (goodRunId(id) && m.recent.size() < kShortList) { m.recent.push_back(id); } }
        } else if (name == "started") {
            for (const std::string& one : splitOn(body, ',')) {
                const std::vector<std::string> f = splitOn(one, ':');
                if (f.size() != 3 || !goodRunId(f[0]) || (f[1] != "0" && f[1] != "2") || m.started.size() >= kStartedKept) { continue; }
                m.started.push_back({f[0], f[1] == "2" ? 2 : 0, f[2] == "1" || f[2] == "2", f[2] == "2"});
            }
        } else if (name == "radio") {
            const std::vector<std::string> f = splitOn(body, ',');
            long long tuned = 0, centre = 0, width = 0, demod = 0;
            if (f.size() == 4 && wholeNumber(f[0], tuned) && wholeNumber(f[1], centre) && wholeNumber(f[2], width) && wholeNumber(f[3], demod) && tuned > 0 && demod < 32) {
                m.haveRadio = true;
                m.tunedHz = static_cast<double>(tuned);
                m.centreHz = static_cast<double>(centre);
                m.bandwidthHz = static_cast<double>(width);
                m.demod = static_cast<unsigned>(demod);
            }
        } else if (name == "gain") {
            for (const std::string& one : splitOn(body, ',')) {
                const std::vector<std::string> f = splitOn(one, ':');
                simplegain::Choice g;
                if (f.size() != 3 || !goodRunId(f[0]) || !goodStage(f[1]) || m.gains.size() >= kGainsKept) { continue; }
                g.page = f[0];
                g.stage = f[1];
                g.set.autoOn = f[2] == "a";
                if (!g.set.autoOn && !tenthsOf(f[2], g.set.db)) { continue; }
                m.gains.push_back(g);
            }
        } else if (name == "gainheld") {
            const std::vector<std::string> f = splitOn(body, ':');
            long long radio = 0;
            simplegain::Held h;
            if (f.size() == 4 && wholeNumber(f[0], radio) && radio >= 1 && radio <= 64 && goodStage(f[1]) && (f[2] == "0" || f[2] == "1") && tenthsOf(f[3], h.was.db)) {
                h.radio = static_cast<int>(radio);
                h.stage = f[1];
                h.was.autoOn = f[2] == "1";
                m.gainHeld = h;
            }
        }
    }
    return m;
}

void noteRecent(Memory& m, const std::string& runId) {
    if (!goodRunId(runId)) { return; }
    m.recent.erase(std::remove(m.recent.begin(), m.recent.end(), runId), m.recent.end());
    m.recent.insert(m.recent.begin(), runId);
    if (m.recent.size() > kShortList) { m.recent.resize(kShortList); }
}

std::optional<simplegain::Page> gainPageOf(const std::string& chosenId, const PluginRow* row, SourceKind source) {
    if (chosenId == kMoreId) { return std::nullopt; }
    simplegain::Page none;
    if (source != SourceKind::Radio) { return none; }   // the test signal, a recording and the sound card have no gain of a radio
    if (chosenId == kRadioId) { return simplegain::Page{kRadioId, false}; }
    // a plugin's page has a gain when the plugin is fed by the radio: it decodes its sound, its samples or its pictures
    if (row == nullptr || !row->loaded || !(faceKindOf(*row) == FaceKind::Aircraft || row->decoder)) { return none; }
    return simplegain::Page{row->runId.empty() ? row->file : row->runId, faceKindOf(*row) == FaceKind::Aircraft};
}

void noteGain(Memory& m, const simplegain::Choice& choice) {
    if (!goodRunId(choice.page) || !goodStage(choice.stage)) { return; }
    m.gains.erase(std::remove_if(m.gains.begin(), m.gains.end(), [&](const simplegain::Choice& g) { return g.page == choice.page; }), m.gains.end());
    m.gains.insert(m.gains.begin(), choice);
    if (m.gains.size() > kGainsKept) { m.gains.resize(kGainsKept); }
}

// ---- the keys of a plugin's page ----
FaceKeys faceKeysOf(const slintkit::PluginRow& r, double centreHz, double tunedHz) {
    FaceKeys out;
    if (!r.loaded) { return out; }
    for (std::size_t i = 0; i < r.presets.size(); ++i) {
        out.keys.push_back({r.presets[i].label, slintkit::presetLit(r.presets[i], centreHz, tunedHz), true, static_cast<int>(i)});
    }
    if (r.stopped) { return out; }   // a stopped plugin has no keys of its own (as on its Standard page)
    const std::vector<cascade::core::HostCommand> plate = cascade::core::plateCommands(r.commands);
    for (std::size_t i = 0; i < plate.size(); ++i) { out.keys.push_back({plate[i].label, false, false, static_cast<int>(i)}); }
    out.askTune = !plate.empty() && (r.caps & CASCADE_CAP_HOST_CLIENT) != 0u && !r.tuneAllowed;
    return out;
}

double faceRateToSet(const slintkit::PluginRow& r, const std::vector<double>& offeredHz) {
    if (!(r.wantRateHz > 0.0)) { return 0.0; }
    for (const double hz : offeredHz) { if (std::fabs(hz - r.wantRateHz) <= 1.0) { return r.wantRateHz; } }
    return 0.0;
}

// ---- switching ----
void runSwitch(const SwitchPlan& plan, const SwitchSteps& steps) {
    if (steps.closePages) {
        steps.closePages();
        if (steps.reportPages) { steps.reportPages(); }   // BEFORE any stop or hand-back below
    }
    if (steps.act && !plan.first.empty()) { steps.act(plan.first); }
    for (const PluginOp& op : plan.ops) { if (steps.run) { steps.run(op); } }
    if (steps.act && !plan.last.empty()) { steps.act(plan.last); }
}
SwitchPlan planSwitch(Memory& m, const std::vector<PluginRow>& rows, const std::vector<std::string>& muteFiles, const RadioIn& radio, const std::string& toId) {
    SwitchPlan plan;
    std::string toFile;
    const PluginRow* to = nullptr;
    if (isPluginId(toId, &toFile)) {
        for (const PluginRow& r : rows) { if (r.file == toFile) { to = &r; break; } }
    }
    const std::string toRun = to == nullptr ? std::string() : (to->runId.empty() ? to->file : to->runId);
    const auto rowOf = [&](const std::string& runId) -> const PluginRow* {
        for (const PluginRow& r : rows) { if ((r.runId.empty() ? r.file : r.runId) == runId) { return &r; } }
        return nullptr;
    };
    // 1. everything SIMPLE started goes back as it was (the one being chosen stays)
    std::vector<Started> kept;
    for (const Started& s : m.started) {
        if (!toRun.empty() && s.runId == toRun) { kept.push_back(s); continue; }
        const PluginRow* r = rowOf(s.runId);
        if (r == nullptr || !r->loaded) { continue; }
        const bool muting = std::find(muteFiles.begin(), muteFiles.end(), r->file) != muteFiles.end();
        if (!s.wasRunning || (muting && !s.hadSound)) {
            plan.ops.push_back({PluginOpKind::Stop, r->file, 0, muting});
        }
        // AUTO is handed back; a plugin the person had STOPPED is left stopped by the stop above (or, if it was somehow running, stopped again)
        if (s.modeBefore == 0) { plan.ops.push_back({PluginOpKind::RunMode, r->file, 0, false}); }
        else if (s.wasRunning) { plan.ops.push_back({PluginOpKind::RunMode, r->file, 2, false}); }
    }
    m.started = std::move(kept);
    // 2. the plugin chosen is started (which also tunes the radio to it); what it was is remembered, unless the person had pinned it themselves
    if (to != nullptr && to->loaded && !to->switchedOff && cascade::core::pluginCapsHaveLifecycle(to->caps)) {
        const bool known = std::any_of(m.started.begin(), m.started.end(), [&](const Started& s) { return s.runId == toRun; });
        const bool runningNow = !to->stopped && !to->asleep;
        const bool soundNow = runningNow && std::find(muteFiles.begin(), muteFiles.end(), to->file) != muteFiles.end();
        if (!known && to->runMode != 1 && m.started.size() < kStartedKept) { m.started.push_back({toRun, to->runMode == 2 ? 2 : 0, runningNow, soundNow}); }
        if (!m.haveRadio && !to->presets.empty() && radio.tunedHz > 0.0) {
            m.haveRadio = true;
            m.tunedHz = radio.tunedHz;
            m.centreHz = radio.centreHz;
            m.bandwidthHz = radio.bandwidthHz;
            m.demod = radio.demod;
        }
        if (!radio.running) { plan.first.push_back({ActKind::Run, 1.0}); }
        plan.ops.push_back({PluginOpKind::Start, to->file, 0, false});
    }
    // 3. back to the radio: where it was before Simple first retuned it
    if (toId == kRadioId && m.haveRadio) {
        plan.last.push_back({ActKind::SetMode, static_cast<double>(m.demod)});
        if (m.bandwidthHz > 0.0) { plan.last.push_back({ActKind::SetBandwidth, m.bandwidthHz}); }
        if (m.centreHz > 0.0) { plan.last.push_back({ActKind::SetCentre, m.centreHz}); }
        plan.last.push_back({ActKind::Tune, m.tunedHz});
        m.haveRadio = false;
    }
    return plan;
}

std::string railChoiceAfter(const std::vector<RailItem>& rail, const std::string& chosen) {
    for (const RailItem& it : rail) { if (it.id == chosen) { return chosen; } }
    return kRadioId;
}

std::string everydayRadio() {
    const char* const key = FOX_TR_NOOP("Radio (listening)");   // its own key; English shows "Radio"
    const std::string said = cascade::i18n::tr(key);
    return said == key ? std::string("Radio") : said;
}

bool soundNoteWanted(const std::string& chosenRailId, const std::vector<std::string>& muteFiles) {
    std::string file;
    if (!isPluginId(chosenRailId, &file) || muteFiles.empty()) { return true; }
    return std::any_of(muteFiles.begin(), muteFiles.end(), [&](const std::string& f) { return f != file; });
}

bool faceNeedsPlace(FaceKind k, Section s) {
    if (k == FaceKind::Aircraft) { return true; }
    return k == FaceKind::Generic && s == Section::Map;
}

// ---- the Radio face ----
FrequencyText frequencyText(double hz) {
    FrequencyText out;
    if (!std::isfinite(hz) || hz <= 0.0) { return out; }
    char buf[64];
    if (hz < 1e6) {
        std::snprintf(buf, sizeof buf, "%.1f", hz / 1e3);
        out.unit = "kHz";
    } else {
        std::snprintf(buf, sizeof buf, "%.3f", hz / 1e6);
        out.unit = "MHz";
    }
    std::string v = buf;
    // trim trailing zeros but keep one decimal ("98.400" -> "98.4"); a whole number keeps none only when it is a thousand or more of a unit
    while (v.size() > 2 && v.back() == '0' && v[v.size() - 2] != '.') { v.pop_back(); }
    out.value = v;
    return out;
}

std::optional<double> channelSnrDb(const float* binsDb, std::size_t n, double centreHz, double spanHz, double tunedHz, double widthHz) {
    if (binsDb == nullptr || n < 64 || !(spanHz > 0.0) || !(widthHz > 0.0)) { return std::nullopt; }
    const double binHz = spanHz / static_cast<double>(n);
    const double firstHz = centreHz - spanHz / 2.0 + binHz / 2.0;
    const double half = std::max(widthHz / 2.0, 3000.0);
    if (!(std::fabs(tunedHz - centreHz) <= spanHz / 2.0 - half)) { return std::nullopt; }
    // the mean power of the bins from lo to hi, the radio's own centre spike left out
    const auto meanOf = [&](double lo, double hi) -> std::optional<double> {
        const double a = std::max(0.0, std::ceil((lo - firstHz) / binHz));
        const double b = std::min(static_cast<double>(n) - 1.0, std::floor((hi - firstHz) / binHz));
        double sum = 0.0;
        std::size_t count = 0;
        for (double x = a; x <= b; x += 1.0) {
            const std::size_t i = static_cast<std::size_t>(x);
            if (std::fabs(firstHz + x * binHz - centreHz) <= 6000.0 || !std::isfinite(binsDb[i])) { continue; }
            sum += std::pow(10.0, binsDb[i] / 10.0);
            ++count;
        }
        if (count < 2 || !(sum > 0.0)) { return std::nullopt; }
        return sum / static_cast<double>(count);
    };
    const double usable = 0.4 * spanHz;                  // of the capture either side of its centre: the filters roll off beyond it
    // there must be room for the channel three times over, or what is left to compare with may be all station (240 kS/s and FM)
    if (6.0 * half > 2.0 * usable) { return std::nullopt; }
    const std::optional<double> channel = meanOf(tunedHz - half, tunedHz + half);
    // narrow windows, so the gaps between neighbouring stations count; wide enough that noise alone does not read low
    const double side = std::max(8.0 * binHz, spanHz / 200.0);
    std::vector<double> windows;
    for (double lo = centreHz - usable; lo + 2.0 * side <= centreHz + usable + 1.0; lo += side) {
        if (const std::optional<double> m = meanOf(lo, lo + 2.0 * side)) { windows.push_back(*m); }
    }
    if (!channel || windows.size() < 4) { return std::nullopt; }
    const std::size_t k = windows.size() / 5;
    std::nth_element(windows.begin(), windows.begin() + static_cast<std::ptrdiff_t>(k), windows.end());
    return 10.0 * std::log10(*channel / windows[k]);
}

int signalBars(double sMeter01, bool playing) {
    if (!playing || !std::isfinite(sMeter01)) { return 0; }
    return static_cast<int>(std::lround(std::clamp(sMeter01, 0.0, 1.0) * kSignalBars));
}

int meterBars(const std::optional<double>& snrDb, double sMeter01, bool playing) {
    if (!playing) { return 0; }
    return snrDb ? signalBarsAbove(*snrDb, true) : std::max(1, signalBars(sMeter01, true));
}

bool frameFaceView(bool haveHome, double latDeg, double lonDeg, const std::vector<cascade::core::HostTrack>& heard, double aspect, double& centreLat, double& centreLon,
                   double& spanDeg) {
    if (haveHome) {
        centreLat = latDeg;
        centreLon = lonDeg;
        spanDeg = kFaceSpanHomeDeg;
        return true;
    }
    if (!foxsdr::slintkit::fitView(heard, centreLat, centreLon, spanDeg, aspect)) { return false; }
    spanDeg = std::max(spanDeg, kFaceSpanHeardDeg);
    return true;
}

int signalBarsAbove(double snrDb, bool playing) {
    if (!playing || !std::isfinite(snrDb)) { return 0; }
    return static_cast<int>(std::lround(std::clamp((snrDb - 2.0) / 3.5, 0.0, static_cast<double>(kSignalBars))));
}

int volumeStepsOf(double volume01) {
    if (!std::isfinite(volume01)) { return 0; }
    return static_cast<int>(std::lround(std::clamp(volume01, 0.0, 1.0) * kVolumeSteps));
}

double volumeAfter(double volume01, int stepDelta) {
    const int now = volumeStepsOf(volume01);
    const int next = std::clamp(now + stepDelta, 0, kVolumeSteps);
    return static_cast<double>(next) / kVolumeSteps;
}

void StationList::addFrame(const float* binsDb, std::size_t n, double centreHz, double spanHz, bool sweeping) {
    if (binsDb == nullptr || n < 16 || !(spanHz > 0.0)) { return; }
    const double lo = std::max(band_.loHz, centreHz - spanHz / 2.0);
    const double hi = std::min(band_.hiHz, centreHz + spanHz / 2.0);
    for (double f = std::ceil(lo / kGridHz) * kGridHz; f <= hi + 1.0; f += kGridHz) {
        // one channel at a time through the look's own judge: a band of one grid point
        cc::firstsound::Station one;
        cc::firstsound::Band single;
        single.loHz = f - 1000.0;
        single.hiHz = f + 1000.0;
        // the radio's own centre spike and the noise round it are wide enough to pass the judge: the channel the capture is centred on is not believed from that capture
        // (a look's centres sit half way between channels, so a station there is still found)
        if (std::fabs(f - centreHz) < kGridHz / 4.0) { continue; }
        // ...and, while only listening, neither is one at the very edge of the usable middle of the capture (0.4 of the span), where half its channel is already outside
        if (!sweeping && std::fabs(f - centreHz) > 0.4 * spanHz - 37500.0) { continue; }
        cc::firstsound::scoreFrame(binsDb, n, centreHz, spanHz, single, one);
        if (!one.found) { continue; }
        Station& s = seen_[static_cast<std::int64_t>(std::llround(f))];
        s.hz = f;
        s.snrDb = std::max(s.snrDb, one.snrDb);
        ++s.hits;
    }
}

std::vector<Station> StationList::listedAll() const {
    std::vector<Station> all;
    for (const auto& kv : seen_) {
        if (kv.second.hits < kMinHits) { continue; }
        // a station's skirt is not another station: of two found channels side by side only the stronger is listed (the lower one when they are level)
        bool skirt = false;
        for (const std::int64_t off : {-static_cast<std::int64_t>(kGridHz), static_cast<std::int64_t>(kGridHz)}) {
            const auto nb = seen_.find(kv.first + off);
            if (nb == seen_.end() || nb->second.hits < kMinHits) { continue; }
            if (nb->second.snrDb > kv.second.snrDb || (nb->second.snrDb == kv.second.snrDb && off < 0)) { skirt = true; }
        }
        if (!skirt) { all.push_back(kv.second); }
    }
    std::sort(all.begin(), all.end(), [](const Station& a, const Station& b) { return a.hz < b.hz; });
    return all;
}

std::vector<Station> StationList::listed() const {
    std::vector<Station> all = listedAll();
    if (all.size() > kMaxListed) {
        std::stable_sort(all.begin(), all.end(), [](const Station& a, const Station& b) { return a.snrDb > b.snrDb; });
        all.resize(kMaxListed);
        std::sort(all.begin(), all.end(), [](const Station& a, const Station& b) { return a.hz < b.hz; });
    }
    return all;
}

std::size_t StationList::count() const {
    return listedAll().size();
}

std::string stationLabel(double hz) { return frequencyText(hz).value; }

double returnAfterSoundStop(const cc::firstsound::Band& band, double tunedHz, double lastHz) {
    const auto inBand = [&](double hz) { return hz >= band.loHz - kGridHz / 2.0 && hz <= band.hiHz + kGridHz / 2.0; };
    return tunedHz > 0.0 && !inBand(tunedHz) && inBand(lastHz) ? lastHz : 0.0;
}

double neighbourStation(const std::vector<Station>& listed, const cc::firstsound::Band& band, double hz, int dir) {
    if (dir == 0) { return hz; }
    if (!listed.empty()) {
        if (dir > 0) {
            for (const Station& s : listed) { if (s.hz > hz + kStationNearHz) { return s.hz; } }
            return listed.front().hz;
        }
        for (auto it = listed.rbegin(); it != listed.rend(); ++it) { if (it->hz < hz - kStationNearHz) { return it->hz; } }
        return listed.back().hz;
    }
    const double lo = std::ceil(band.loHz / kGridHz) * kGridHz;
    const double hi = std::floor(band.hiHz / kGridHz) * kGridHz;
    const double step = dir > 0 ? kGridHz : -kGridHz;
    // from the nearest grid channel, whatever the dial was on
    const double here = std::round(hz / kGridHz) * kGridHz;
    double next = here + step;
    if (hz > here + 1.0 && dir > 0) { next = here + kGridHz; }
    if (hz < here - 1.0 && dir < 0) { next = here - kGridHz; }
    if (hz > hi || hz < lo) { return dir > 0 ? lo : hi; }   // off the band: next goes to its low end, previous to its high end
    if (next > hi) { next = lo; }
    if (next < lo) { next = hi; }
    return next;
}

int stationOn(const std::vector<Station>& listed, double tunedHz) {
    int best = -1;
    double bestD = kStationNearHz + 1.0;
    for (std::size_t i = 0; i < listed.size(); ++i) {
        const double d = std::fabs(listed[i].hz - tunedHz);
        if (d <= kStationNearHz && d < bestD) { best = static_cast<int>(i); bestD = d; }
    }
    return best;
}

// ---- the Aircraft face ----
double rangeKm(double lat1, double lon1, double lat2, double lon2) {
    const double p1 = lat1 * kDeg, p2 = lat2 * kDeg;
    const double dp = (lat2 - lat1) * kDeg, dl = (lon2 - lon1) * kDeg;
    double a = std::sin(dp * 0.5) * std::sin(dp * 0.5) + std::cos(p1) * std::cos(p2) * std::sin(dl * 0.5) * std::sin(dl * 0.5);
    a = std::clamp(a, 0.0, 1.0);
    return 2.0 * kEarthKm * std::atan2(std::sqrt(a), std::sqrt(1.0 - a));
}

double bearingDeg(double lat1, double lon1, double lat2, double lon2) {
    if (lat1 == lat2 && lon1 == lon2) { return std::numeric_limits<double>::quiet_NaN(); }
    const double p1 = lat1 * kDeg, p2 = lat2 * kDeg, dl = (lon2 - lon1) * kDeg;
    const double y = std::sin(dl) * std::cos(p2);
    const double x = std::cos(p1) * std::sin(p2) - std::sin(p1) * std::cos(p2) * std::cos(dl);
    double b = std::atan2(y, x) / kDeg;
    if (b < 0.0) { b += 360.0; }
    return b >= 360.0 ? b - 360.0 : b;
}

std::string compassWord(double courseDeg) {
    if (!std::isfinite(courseDeg)) { return {}; }
    double d = std::fmod(courseDeg, 360.0);
    if (d < 0.0) { d += 360.0; }
    const int octant = static_cast<int>(std::floor((d + 22.5) / 45.0)) % 8;
    switch (octant) {
        case 0: return cascade::i18n::tr("north");
        case 1: return cascade::i18n::tr("north-east");
        case 2: return cascade::i18n::tr("east");
        case 3: return cascade::i18n::tr("south-east");
        case 4: return cascade::i18n::tr("south");
        case 5: return cascade::i18n::tr("south-west");
        case 6: return cascade::i18n::tr("west");
        default: return cascade::i18n::tr("north-west");
    }
}

AircraftRow aircraftRowOf(const AircraftIn& in, const Home& home, cc::access::UnitSystem units) {
    using namespace cc::access;
    AircraftRow r;
    r.id = in.id;
    r.flight = !in.label.empty() ? in.label : in.id;
    r.type = in.typeName;
    r.placed = in.hasPosition;
    r.height = text(quantify(units, ObjectKind::Aircraft, Quantity::Altitude, in.altM));
    r.speed = text(quantify(units, ObjectKind::Aircraft, Quantity::Speed, in.speedMps));
    r.direction = compassWord(in.courseDeg);
    if (in.hasPosition && home.known) {
        r.distanceKm = rangeKm(home.latDeg, home.lonDeg, in.latDeg, in.lonDeg);
        r.distance = text(quantify(units, ObjectKind::Aircraft, Quantity::Distance, r.distanceKm * 1000.0));
    }
    return r;
}

std::vector<AircraftRow> aircraftListOf(const std::vector<AircraftIn>& in, const Home& home, cc::access::UnitSystem units) {
    std::vector<AircraftRow> rows;
    rows.reserve(in.size());
    for (const AircraftIn& a : in) { rows.push_back(aircraftRowOf(a, home, units)); }
    std::stable_sort(rows.begin(), rows.end(), [](const AircraftRow& a, const AircraftRow& b) {
        const bool ad = a.distanceKm >= 0.0, bd = b.distanceKm >= 0.0;
        if (ad != bd) { return ad; }
        if (ad) { return a.distanceKm < b.distanceKm; }
        return a.flight < b.flight;
    });
    return rows;
}

std::string aircraftCountText(const std::vector<AircraftRow>& rows, bool homeKnown) {
    const std::size_t n = rows.size();   // every aircraft in the list: one heard without a position is heard all the same
    if (n == 0) { return cascade::i18n::tr("No aircraft heard so far"); }
    if (n == 1) { return homeKnown ? cascade::i18n::tr("1 aircraft near you") : cascade::i18n::tr("1 aircraft heard"); }
    return cc::formatText(homeKnown ? cascade::i18n::tr("%zu aircraft near you") : cascade::i18n::tr("%zu aircraft heard"), n);   // "near you" only with a position of the person's own
}

bool pageSilences(const foxsdr::slintkit::PluginRow* row, bool running) {
    constexpr std::uint32_t kHears = CASCADE_CAP_DECODER | CASCADE_CAP_IQ_DECODER | CASCADE_CAP_IMAGE_DECODER;
    if (row == nullptr || !running || (row->caps & kHears) == 0u || (row->caps & CASCADE_CAP_AUDIO_OUT) != 0u) { return false; }
    // IQ decoders mute by default and the others do not: anything else is the person's own choice, which the engine follows by itself
    return row->mutes == ((row->caps & CASCADE_CAP_IQ_DECODER) != 0u);
}

bool soundOnPage(const std::string& chosenId, const foxsdr::slintkit::PluginRow* row) {
    if (chosenId == kMoreId) { return false; }
    if (chosenId == kRadioId) { return true; }
    // mutes: the engine's answer (IQ decoders by default, or the person's own "Mute audio while running")
    return row != nullptr && (!row->mutes || (row->caps & CASCADE_CAP_AUDIO_OUT) != 0u);
}

std::string aircraftWhoText(const std::string& operatorName, const std::string& registration) {
    if (operatorName.empty()) { return registration; }
    return registration.empty() ? operatorName : operatorName + " \xC2\xB7 " + registration;
}

std::string aircraftHintText(const std::vector<AircraftRow>& rows, bool chosen) {
    const bool anyPlaced = std::any_of(rows.begin(), rows.end(), [](const AircraftRow& r) { return r.placed; });
    if (!rows.empty() && !anyPlaced) { return cascade::i18n::tr("No position received from any aircraft heard, so the map shows none."); }
    return chosen ? std::string() : std::string(cascade::i18n::tr("Choose an aircraft in the list to see its details."));
}

std::string farthestText(const std::vector<AircraftRow>& rows, cc::access::UnitSystem units) {
    using namespace cc::access;
    double far = -1.0;
    for (const AircraftRow& r : rows) { far = std::max(far, r.distanceKm); }
    if (far < 0.0) { return {}; }
    const std::string d = text(quantify(units, ObjectKind::Aircraft, Quantity::Distance, far * 1000.0));
    return cc::formatText(cascade::i18n::tr("Farthest heard: %s"), d.c_str());
}

std::vector<Act> actsForPlay(bool runningNow) { return {Act{ActKind::Run, runningNow ? 0.0 : 1.0}}; }

std::vector<Act> actsForStation(const RadioIn& radio, const cc::firstsound::Band& band, double hz) {
    std::vector<Act> out;
    if (!(hz > 0.0) || !std::isfinite(hz)) { return out; }
    if (hz >= band.loHz && hz <= band.hiHz && radio.demod != kDemodWfm) { out.push_back({ActKind::SetMode, static_cast<double>(kDemodWfm)}); }
    const bool seen = radio.spanHz > 0.0 && std::fabs(hz - radio.centreHz) <= 0.4 * radio.spanHz;
    if (!seen) { out.push_back({ActKind::SetCentre, hz}); }
    out.push_back({ActKind::Tune, hz});
    return out;
}

std::vector<Act> actsForVolume(const RadioIn& radio, int stepDelta) {
    const double next = volumeAfter(radio.volume, stepDelta);
    if (volumeStepsOf(next) == volumeStepsOf(radio.volume)) { return {}; }
    return {Act{ActKind::Volume, next}};
}

std::string kiloText(double hz) {
    if (!(hz > 0.0) || !std::isfinite(hz)) { return {}; }
    char text[32];
    const double k = std::round(hz / 100.0) / 10.0;
    std::snprintf(text, sizeof(text), std::fabs(k - std::round(k)) < 0.05 ? "%.0f" : "%.1f", k);
    return text;
}

int bandStationOn(const std::vector<BandStation>& list, double tunedHz) {
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (std::fabs(list[i].hz - tunedHz) <= 2000.0) { return static_cast<int>(i); }   // AM channels are 9 or 10 kHz apart
    }
    return -1;
}

double bandNeighbour(const std::vector<BandStation>& list, double tunedHz, int dir) {
    if (dir == 0) { return tunedHz; }
    double next = 0.0, end = 0.0;   // the nearest beyond the tuned one, and where the other end is
    for (const BandStation& s : list) {
        const bool beyond = dir > 0 ? s.hz > tunedHz + 2000.0 : s.hz < tunedHz - 2000.0;
        if (beyond && (next == 0.0 || (dir > 0 ? s.hz < next : s.hz > next))) { next = s.hz; }
        if (end == 0.0 || (dir > 0 ? s.hz < end : s.hz > end)) { end = s.hz; }
    }
    return next > 0.0 ? next : (end > 0.0 ? end : tunedHz);
}

std::vector<Act> actsForBandStation(const RadioIn& radio, double hz) {
    std::vector<Act> out;
    if (!(hz > 0.0) || !std::isfinite(hz)) { return out; }
    if (!(radio.spanHz > 0.0 && std::fabs(hz - radio.centreHz) <= 0.4 * radio.spanHz)) { out.push_back({ActKind::SetCentre, hz}); }
    out.push_back({ActKind::Tune, hz});
    return out;
}

}  // namespace foxsdr::simpleview
