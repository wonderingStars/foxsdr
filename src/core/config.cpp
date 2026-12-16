// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/config.hpp"
#include "core/health_events.hpp"
#include "core/plugin_menus.hpp"
#include "core/secret_vault.hpp"
#include "core/wire_b_source_kinds.hpp"   // wire-b second pass (item 33)
#include "dsp/tone_squelch.hpp"
#include "core/smeter_cal.hpp"

#include "core/bias_tee_memory.hpp"
#include "core/diag_log.hpp"
#include "core/display_range.hpp"
#include "core/plugin_repo.hpp"
#include "core/file_read.hpp"
#include "core/patch_presets.hpp"
#include "core/ppm_correction.hpp"
#include "core/trace_hold.hpp"
#include "core/track_list_columns.hpp"

#include "core/plugin_api.hpp"
#include "core/plugin_run.hpp"
#include "core/plugin_settings_follow.hpp"
#include "core/receiver_tables.hpp"   // the mode names and the passband's floor (modePassbandHz)
#include "core/telemetry.hpp"
#include "core/tester_usage.hpp"
#include "core/write_fault.hpp"
#include "core/write_fence.hpp"
// validAudioBufferSetting(): the four buffers the sink has (0.99.73).
#include "sink/audio_out.hpp"
// clampScopeRangeNm(), the demod scope's clamps and railBankFromIndex(): the
// ladders of the settings the window keeps in this file.
//
// ONE COPY, SHARED WITH THE WINDOW. The legal set of ranges (and of scope
// signals, time bases, gain steps and rail banks) is a property of the VIEW -
// it is what the window can draw - while keeping a value the view has no
// meaning for out of the renderer is this sanitizer's whole job. Writing a
// ladder out a second time here is exactly how the two would come to
// disagree, and the disagreement would be silent: the file would load, the
// renderer would draw, and only the rings would be wrong. So the ladders live
// once, in core/view_settings.hpp, and the gui headers that draw them bring
// the same names back into cascade::gui. (Until the engine was split from the
// window they lived in gui/ and this was the one place core/ reached into it.)
#include "core/receiver_position.hpp"
#include "core/transmitter.hpp"
#include "core/view_settings.hpp"
#include "dsp/modulator.hpp"
// sanitiseSerialPortName() and serialBaudSupported(): the GPS port fields are
// repaired by the port layer's own rules, so a name or a rate this file let
// through is one the port layer will accept. A second copy of either rule
// here is how the two would come to disagree.
#include "core/serial_port.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <initializer_list>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <thread>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using nlohmann::json;

namespace cascade::core {

namespace {

// Per-field typed extraction: a key that is absent OR carries the wrong JSON
// type leaves `dst` untouched (i.e. at its default). Wrong type is treated
// like absence rather than a load failure so one hand-edited mistake cannot
// wipe the user's other settings.

void getString(const json& j, const char* key, std::string& dst) {
    const auto it = j.find(key);
    if (it != j.end() && it->is_string()) {
        dst = it->get<std::string>();
    }
}

void getDouble(const json& j, const char* key, double& dst) {
    const auto it = j.find(key);
    if (it != j.end() && it->is_number()) {  // integer literals accepted too
        dst = it->get<double>();
    }
}

void getFloat(const json& j, const char* key, float& dst) {
    const auto it = j.find(key);
    if (it != j.end() && it->is_number()) {
        dst = static_cast<float>(it->get<double>());
    }
}

// Booleans are strict: JSON true/false only. A number or a string that "looks
// boolean" is a wrong-typed field, and the header's rule for those is that the
// default survives.
void getBool(const json& j, const char* key, bool& dst) {
    const auto it = j.find(key);
    if (it != j.end() && it->is_boolean()) { dst = it->get<bool>(); }
}

void getInt(const json& j, const char* key, int& dst) {
    const auto it = j.find(key);
    if (it != j.end() && it->is_number_integer()) { dst = it->get<int>(); }
}

// Unix timestamps need the full 64-bit range: an int field would overflow in
// 2038 and start reporting negative "last checked" times to the UI.
void getInt64(const json& j, const char* key, std::int64_t& dst) {
    const auto it = j.find(key);
    if (it != j.end() && it->is_number_integer()) { dst = it->get<std::int64_t>(); }
}

// Unsigned counters (launches, crashes). is_number_unsigned rejects a negative
// literal outright, so a hand-edited "-1" cannot wrap to a colossal count and
// then be reported as though the software had been launched 18 quintillion
// times.
void getUint64(const json& j, const char* key, std::uint64_t& dst) {
    const auto it = j.find(key);
    if (it != j.end() && it->is_number_unsigned()) { dst = it->get<std::uint64_t>(); }
}

// An array of strings, filtered to the entries that ARE strings. A mixed array
// is a hand-edit; keeping the usable entries loses less than discarding the
// whole list would, and the alternative - refusing the file - would wipe every
// other setting over one bad element.
void getStringArray(const json& j, const char* key, std::vector<std::string>& dst) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_array()) { return; }
    std::vector<std::string> v;
    for (const auto& e : *it) {
        if (e.is_string()) { v.push_back(e.get<std::string>()); }
    }
    dst = std::move(v);
}

// The shared rule for the string lists the config carries
// (pluginTuneAllowed, pluginSettingsAllowed, pluginTransmitAllowed,
// pluginsStopped, pluginMuteOverride, closedWindows, keyBindings): drop empties,
// drop duplicates, cap the length. One function
// rather than five loops, because the lists are the same shape and a rule that applied to
// only some of them would be a rule nobody could rely on. Name every caller
// here when another list arrives — an enumeration that stops being exhaustive
// is worse than none.
//
// closedWindows holds ImGui window identities rather than plugin file names,
// and keyBindings holds "actionId=chord" lines. Both are the same shape and
// want the same treatment, and keeping one rule is worth more than further
// functions that would only differ in their names.
//
// messagesSeen (0.99.79) is deliberately NOT one of its callers: this keeps the FIRST
// entries when the list is too long, which for a list that grows at the end would forget
// the message somebody had just marked Seen. See sanitiseMessagesSeen.
std::vector<std::string> sanitisePluginNames(const std::vector<std::string>& in) {
    std::vector<std::string> out;
    for (const std::string& n : in) {
        if (n.empty()) { continue; }
        if (std::find(out.begin(), out.end(), n) != out.end()) { continue; }
        out.push_back(n);
        if (out.size() >= AppConfig::kMaxTuneGrants) { break; }
    }
    return out;
}

// The ids of the team messages marked Seen (AppConfig::messagesSeen, 0.99.79): empties and
// repeats dropped, the first copy of a repeat keeping its place, then at most
// kMaxMessagesSeen kept - THE LAST ones. The list is oldest first (a press appends), so
// when a hand-edit or a long run of messages makes it too long it is the oldest that go; a
// cap that kept the first would forget the message just marked Seen and show it again.
std::vector<std::string> sanitiseMessagesSeen(const std::vector<std::string>& in) {
    std::vector<std::string> out;
    for (const std::string& n : in) {
        if (n.empty()) { continue; }
        if (std::find(out.begin(), out.end(), n) != out.end()) { continue; }
        out.push_back(n);
    }
    if (out.size() > AppConfig::kMaxMessagesSeen) {
        out.erase(out.begin(),
                  out.begin() + static_cast<std::ptrdiff_t>(out.size() - AppConfig::kMaxMessagesSeen));
    }
    return out;
}

// The plugin sites (AppConfig::pluginSites, 0.99.74), entry by entry, so one bad
// address costs only itself: each goes through the ONE validator
// (PluginRepo::normaliseSiteUrl - the store's ADD asks the same function), then is
// dropped if it repeats an earlier one, or is the official address or the override
// of it (a site that is the official catalogue would list every plugin twice and
// have all of them hidden as the same id), and the list stops at kMaxPluginSites.
// Order is kept: it is the order the sites are read in.
std::vector<std::string> sanitisePluginSites(const std::vector<std::string>& in,
                                             const std::string& overrideUrl) {
    static_assert(AppConfig::kMaxPluginSites == PluginRepo::kMaxSites,
                  "the config's site cap and the repository's are one number");
    std::vector<std::string> out;
    for (const std::string& raw : in) {
        std::string url;
        std::string why;
        if (!PluginRepo::normaliseSiteUrl(raw, url, why)) { continue; }
        if (url == PluginRepo::defaultIndexUrl() || url == overrideUrl) { continue; }
        if (std::find(out.begin(), out.end(), url) != out.end()) { continue; }
        out.push_back(url);
        if (out.size() >= AppConfig::kMaxPluginSites) { break; }
    }
    return out;
}

// How each plugin runs (AppConfig::pluginRun): plugin id -> "auto" | "always" | "stopped".
// Entry by entry, so one bad line costs nothing else: an empty or over-long id, or a word that
// is not one of the three, is dropped; at most kMaxTuneGrants entries are kept (std::map walks
// in key order, so which ones is not a matter of the file's order).
std::map<std::string, std::string> sanitisePluginRun(const std::map<std::string, std::string>& in) {
    std::map<std::string, std::string> out;
    for (const auto& [id, word] : in) {
        if (id.empty() || id.size() > 128u) { continue; }
        PluginRun r = PluginRun::Auto;
        if (!parsePluginRun(word, r)) { continue; }
        out.emplace(id, word);
        if (out.size() >= AppConfig::kMaxTuneGrants) { break; }
    }
    return out;
}

float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

// Written as "not >= lo" so a NaN from a hand-edited file lands on the low
// clamp instead of propagating into a filter coefficient.
double clampd(double v, double lo, double hi) {
    if (!(v >= lo)) { return lo; }
    return v > hi ? hi : v;
}

// The tone squelch's five settings made safe: a kind out of range lands on the nearest end; a tone that is not one of the 50, a code that is not one of the 83
// and a polarity out of range fall back to "any" (dsp/tone_squelch.hpp); a number that is not a number cannot pass.
// The manual notch bank as a file carries it: "notchBank": [{"slot":0,"hz":1000,"widthHz":50,"on":true}, ...]; an entry that is not an object is skipped, at most ten are read.
std::vector<ManualNotchSetting> readNotchBank(const json& j) {
    std::vector<ManualNotchSetting> v;
    const auto it = j.find("notchBank");
    if (it == j.end() || !it->is_array()) { return v; }
    for (const json& e : *it) {
        if (!e.is_object() || v.size() >= 10) { continue; }
        ManualNotchSetting n;
        getInt(e, "slot", n.slot);
        getDouble(e, "hz", n.hz);
        getDouble(e, "widthHz", n.widthHz);
        getBool(e, "on", n.on);
        v.push_back(n);
    }
    return sanitiseNotchBank(std::move(v));
}
void writeNotchBank(json& j, const std::vector<ManualNotchSetting>& bank) {
    if (bank.empty()) { return; }
    json a = json::array();
    for (const ManualNotchSetting& n : sanitiseNotchBank(bank)) {
        json e;
        e["slot"] = n.slot;
        e["hz"] = n.hz;
        e["widthHz"] = n.widthHz;
        e["on"] = n.on;
        a.push_back(std::move(e));
    }
    j["notchBank"] = std::move(a);
}

// The equaliser as a file may have it: not an array, or not eight numbers, is flat (empty); each gain clamped to +-12 dB, a non-number 0. An all-zero list is the empty one.
std::vector<double> readEq(const json& j) {
    std::vector<double> v;
    const auto it = j.find("eqDb");
    if (it == j.end() || !it->is_array() || it->size() != 8) { return v; }
    bool any = false;
    for (const json& e : *it) {
        double g = e.is_number() ? e.get<double>() : 0.0;
        g = std::isfinite(g) ? std::min(12.0, std::max(-12.0, g)) : 0.0;
        any = any || g != 0.0;
        v.push_back(g);
    }
    if (!any) { v.clear(); }
    return v;
}
int sanitiseHp(int v) { return (v == 100 || v == 300) ? v : 0; }
int sanitiseLp(int v) { return (v == 2400 || v == 3000 || v == 6000) ? v : 0; }
int sanitiseSpectrumFft(int v) { return (v >= 1024 && v <= 131072 && (v & (v - 1)) == 0) ? v : 1024; }
double sanitiseSpectrumFps(double v) { return !(v > 0.0) ? 0.0 : (v < 1.0 ? 1.0 : (v > 120.0 ? 120.0 : v)); }

void clampToneSquelch(int& kind, double& hz, int& code, int& pol) {
    kind = kind < 0 ? 0 : (kind > 2 ? 2 : kind);
    if (!(hz >= 0.0) || !cascade::dsp::tone::validCtcssHz(hz)) { hz = 0.0; }
    if (!cascade::dsp::tone::validDcsDigits(code)) { code = 0; }
    pol = pol < 0 ? 0 : (pol > 2 ? 2 : pol);
}

}  // namespace

std::vector<ManualNotchSetting> sanitiseNotchBank(std::vector<ManualNotchSetting> in) {
    std::vector<ManualNotchSetting> out;
    std::set<int> taken;
    for (ManualNotchSetting& n : in) {
        if (n.slot < 0 || n.slot > 9 || taken.count(n.slot) != 0 || !std::isfinite(n.hz) || !std::isfinite(n.widthHz)) { continue; }
        taken.insert(n.slot);
        n.hz = clampd(n.hz, 20.0, 21600.0);
        n.widthHz = clampd(n.widthHz, 1.0, 2000.0);
        out.push_back(n);
    }
    return out;
}

// Radios 2 to 8 as a file may have them, made safe. A number is "not >= lo" clamped so one that is not a number cannot pass; a value that names no thing
// (a tone, a rate, a frequency below zero) becomes 0, which the engine reads as "leave what the radio opens with".
std::vector<SavedRadio> sanitiseSavedRadios(std::vector<SavedRadio> in) {
    static const char* const kKinds[] = {"siggen", "soapy", "rtlsdr", "hackrf", "airspy", "airspyhf", "sdrplay", "mirisdr", "rx888", "aor", "hydrasdr", "pluto", "rtltcp", "kiwisdr", "rawiq", "file"};
    std::vector<SavedRadio> out;
    std::set<int> taken;
    for (SavedRadio& r : in) {
        if (static_cast<int>(out.size()) >= kMaxSavedRadios) { break; }
        if (r.number < 2 || r.number > kMaxSavedRadios + 1 || taken.count(r.number) != 0) { r.number = 0; }
        if (r.number != 0) { taken.insert(r.number); }
        bool known = false;
        for (const char* k : kKinds) { known = known || r.sourceKind == k; }
        known = known || isWireBSourceKind(r.sourceKind);   // wire-b second pass (item 33): a radio of the wire-b source table
        if (!known) { r.sourceKind = "siggen"; }
        if (r.sourceKind == "siggen") { r.args.clear(); }
        if (r.args.size() > 512u) { r.args.clear(); r.sourceKind = "siggen"; }
        if (r.antenna.size() > 64u) { r.antenna.clear(); }
        if (r.mode.size() > 16u) { r.mode.clear(); }
        const auto positive = [](double v, double hi) { return (v >= 0.0 && v <= hi) ? v : 0.0; };
        r.sampleRateHz = positive(r.sampleRateHz, 1.0e9);
        r.toneHz = (r.toneHz >= -1.0e9 && r.toneHz <= 1.0e9) ? r.toneHz : 0.0;
        r.centerHz = positive(r.centerHz, 1.0e12);
        r.bandwidthHz = positive(r.bandwidthHz, 1.0e8);
        r.vfoOffsetHz = (r.vfoOffsetHz >= -1.0e9 && r.vfoOffsetHz <= 1.0e9) ? r.vfoOffsetHz : 0.0;
        r.squelchDb = !(r.squelchDb >= -200.0) ? -200.0 : clampd(r.squelchDb, -200.0, 20.0);
        r.volume = clampd(r.volume, 0.0, 1.0);
        r.deemphasisIndex = r.deemphasisIndex < 0 ? 0 : (r.deemphasisIndex > 2 ? 2 : r.deemphasisIndex);
        r.nrStrength = clampd(r.nrStrength, 0.0, 1.0);
        r.agcMode = r.agcMode < 0 ? 0 : (r.agcMode > 4 ? 4 : r.agcMode);
        r.agcFixedGainDb = !(r.agcFixedGainDb >= -20.0) ? -20.0 : clampd(r.agcFixedGainDb, -20.0, 40.0);
        r.nbThresholdDb = !(r.nbThresholdDb >= 6.0) ? 6.0 : clampd(r.nbThresholdDb, 6.0, 30.0);
        clampToneSquelch(r.toneSquelchKind, r.toneSquelchHz, r.toneSquelchCode, r.toneSquelchPolarity);
        r.meterUnits = r.meterUnits < 0 ? 0 : (r.meterUnits > 2 ? 2 : r.meterUnits);
        r.nrMethod = r.nrMethod < 0 ? 0 : (r.nrMethod > 2 ? 2 : r.nrMethod);
        r.cwPitchHz = !(r.cwPitchHz >= 300.0) ? 700.0 : (r.cwPitchHz > 1200.0 ? 1200.0 : r.cwPitchHz);
        r.audioHighPassHz = sanitiseHp(r.audioHighPassHz);
        r.audioLowPassHz = sanitiseLp(r.audioLowPassHz);
        r.filterShape = r.filterShape < 0 || r.filterShape > 3 ? 0 : r.filterShape;
        r.recordIqFormat = r.recordIqFormat < 0 || r.recordIqFormat > 1 ? 0 : r.recordIqFormat;
        r.recordAudioFormat = r.recordAudioFormat < 0 || r.recordAudioFormat > 2 ? 0 : r.recordAudioFormat;
        r.vfoActive = r.vfoActive == 1 ? 1 : 0;
        r.vfoOtherMode = r.vfoOtherMode < 1 || r.vfoOtherMode > 8 ? 0 : r.vfoOtherMode;
        r.vfoOtherHz = !(r.vfoOtherHz > 0.0) || r.vfoOtherHz > 1e12 || r.vfoOtherMode == 0 ? 0.0 : r.vfoOtherHz;
        r.vfoOtherBwHz = !(r.vfoOtherBwHz > 0.0) ? 0.0 : (r.vfoOtherBwHz > 1e9 ? 0.0 : r.vfoOtherBwHz);
        r.stereoPlaceMode = r.stereoPlaceMode < 0 || r.stereoPlaceMode > 3 ? 0 : r.stereoPlaceMode;
        r.stereoPlaceValue = !(r.stereoPlaceValue >= -90.0) ? 0.0 : (r.stereoPlaceValue > 90.0 ? 0.0 : r.stereoPlaceValue);
        if (r.stereoPlaceMode == 1 && (r.stereoPlaceValue < -1.0 || r.stereoPlaceValue > 1.0)) { r.stereoPlaceValue = 0.0; }
        if (r.stereoPlaceMode == 2 && (r.stereoPlaceValue < 0.0 || r.stereoPlaceValue > 1.0)) { r.stereoPlaceValue = 0.0; }
        r.cwPeakWidthHz = !(r.cwPeakWidthHz >= 30.0) ? 100.0 : (r.cwPeakWidthHz > 500.0 ? 500.0 : r.cwPeakWidthHz);
        r.cwPeakBoostDb = !(r.cwPeakBoostDb >= 0.0) ? 12.0 : (r.cwPeakBoostDb > 24.0 ? 24.0 : r.cwPeakBoostDb);
        r.afcPullInHz = !(r.afcPullInHz >= 50.0) ? 2500.0 : (r.afcPullInHz > 20000.0 ? 20000.0 : r.afcPullInHz);
        r.iqCorrect = r.iqCorrect < 0 || r.iqCorrect > 7 ? 0 : r.iqCorrect;
        r.spectrumFftSize = sanitiseSpectrumFft(r.spectrumFftSize);
        r.spectrumWindow = r.spectrumWindow < 0 ? 3 : (r.spectrumWindow > 4 ? 3 : r.spectrumWindow);
        r.spectrumFrameRateHz = sanitiseSpectrumFps(r.spectrumFrameRateHz);
        if (r.eqDb.size() != 8) { r.eqDb.clear(); }
        r.noiseSquelchThresholdDb = !(r.noiseSquelchThresholdDb >= -90.0) ? -90.0 : (r.noiseSquelchThresholdDb > 0.0 ? 0.0 : r.noiseSquelchThresholdDb);
        r.noiseSquelchTailMs = !(r.noiseSquelchTailMs >= 0.0) ? 0.0 : (r.noiseSquelchTailMs > 2000.0 ? 2000.0 : r.noiseSquelchTailMs);
        r.notchBank = sanitiseNotchBank(std::move(r.notchBank));
        r.notchFreqHz = clampd(r.notchFreqHz, 10.0, 20000.0);
        r.notchQ = clampd(r.notchQ, 0.1, 1000.0);
        r.audioRoute = r.audioRoute < 0 ? 0 : (r.audioRoute > 3 ? 3 : r.audioRoute);
        out.push_back(std::move(r));
    }
    // An entry with no usable number takes the lowest one still free, in file order, so the others keep theirs.
    int next = 2;
    for (SavedRadio& r : out) {
        if (r.number != 0) { continue; }
        while (taken.count(next) != 0) { ++next; }
        r.number = next;
        taken.insert(next);
    }
    return out;
}

// Plugin id -> radio number: the same per-entry rules as pluginRun (an empty or long id, or a number that names no radio but 1..8, is dropped alone).
// (A 1 is legal in the file; the engine itself never writes one - radio 1 is the absence of an entry.)
static std::map<std::string, int> sanitisePluginRadio(const std::map<std::string, int>& in) {
    std::map<std::string, int> out;
    for (const auto& [id, radio] : in) {
        if (id.empty() || id.size() > 128u) { continue; }
        if (radio < 1 || radio > kMaxSavedRadios + 1) { continue; }
        out.emplace(id, radio);
        if (out.size() >= AppConfig::kMaxTuneGrants) { break; }
    }
    return out;
}

std::string ConfigStore::defaultPath() {
#ifdef _WIN32
    const char* base = std::getenv("APPDATA");
    const fs::path dir = (base && *base) ? fs::path(base) : fs::path(".");
#else
    // XDG first, then ~/.config, matching what desktop users expect.
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    const fs::path dir = (xdg && *xdg)    ? fs::path(xdg)
                         : (home && *home) ? fs::path(home) / ".config"
                                           : fs::path(".");
#endif
    return (dir / "foxsdr" / "config.json").string();
}

namespace {
std::atomic<ConfigStore::SaveStepHook> gSaveStepHook{nullptr};
std::atomic<ConfigStore::LookFaultHook> gLookFaultHook{nullptr};
}  // namespace

void ConfigStore::setSaveStepHookForTest(SaveStepHook hook) { gSaveStepHook.store(hook); }
void ConfigStore::setLookFaultForTest(LookFaultHook hook) { gLookFaultHook.store(hook); }

namespace {

int ownPid() {
#ifdef _WIN32
    return _getpid();
#else
    return static_cast<int>(getpid());
#endif
}

// `to` appears whole or not at all: the bytes of `from` go to a part file in the same folder, which is then renamed over `to`.
bool copyWhole(const fs::path& from, const fs::path& to, std::error_code& ec) {
    fs::path part = to;
    part += "." + std::to_string(ownPid()) + ".tmp";
    fs::copy_file(from, part, fs::copy_options::overwrite_existing, ec);
    if (!ec) { fs::rename(part, to, ec); }
    if (ec) {
        std::error_code ignored;
        fs::remove(part, ignored);
        return false;
    }
    return true;
}

// THE DOCUMENT AS load() READS IT, from `file` (the live file or a dated copy of it) for the settings at `path`.
bool loadFrom(const std::string& file, const std::string& path, AppConfig& out, std::string& error) {
    // A directory must be rejected before it is read. Windows refuses to
    // open one at all; POSIX opens it happily and then THROWS on the first
    // read, which aborted the process rather than reporting a bad path.
    // readTextFile (core/file_read.hpp) answers a directory, a file that will
    // not open and a read that fails - by an error or by a throw out of the
    // buffer - the same way on both platforms, and never throws (0.99.65: the
    // same reading is now used by every loader here; bookmarks.json,
    // markers.json and the band plans had the stream read this one was
    // spared, and ended the program on Linux).
    std::string text;
    switch (readTextFile(file, text)) {
        case ReadResult::Ok:
            break;
        case ReadResult::IsDirectory:
            error = "config: \"" + file + "\" is a directory, not a file";
            return false;
        case ReadResult::CannotOpen:
            error = "config: cannot open \"" + file + "\" for reading";
            return false;
        case ReadResult::ReadError:
            error = "config: \"" + file + "\" could not be read";
            return false;
    }
    // A dated copy is judged on its own text BEFORE the protected store is asked: the store's migration may rewrite the live file, and a copy that is not
    // going to be used must not become it.
    if (file != path && !ConfigStore::parse(text, file, out, error)) { return false; }

    // THE SECRETS (core/secret_vault.hpp, owner decision 16): the values the file holds empty are put back from the per-user protected
    // store before the document is read, and a value an older build left in the file as text is moved there (and the file rewritten).
    {
        bool migrated = false;
        std::string note;
        text = vault::mergeAfterRead(path, text, migrated, note);
        if (!note.empty()) { diagWarnf("settings: a saved secret could not be opened (%s): it reads as empty and has to be entered again", note.c_str()); }
    }
    return ConfigStore::parse(text, file, out, error);
}

// DOES THE FOLDER THE SETTINGS FILE WOULD BE IN ANSWER? (review core-1 finding 1.) The look at a file says "not found" for a missing PARENT too, so
// "not found" is a first run only when the nearest folder that does exist above the file can be listed. A drive that is not connected, a mapped home
// drive or a network folder that did not answer has no such folder (the walk ends at the root), and a "folder" that is really a file lists nothing.
bool nearestFolderAnswers(const fs::path& file) {
    fs::path dir = file.parent_path();
    if (dir.empty()) { dir = "."; }
    for (int hops = 0; hops < 64; ++hops) {
        std::error_code ec;
        const fs::file_status st = fs::status(dir, ec);
        if (st.type() == fs::file_type::not_found) {
            const fs::path up = dir.parent_path();
            if (up.empty() || up == dir) { return false; }   // the root itself is not there
            dir = up;
            continue;
        }
        if (ec || st.type() != fs::file_type::directory) { return false; }
        std::error_code listing;
        const fs::directory_iterator it(dir, listing);
        return !listing;
    }
    return false;
}

}  // namespace

bool ConfigStore::restoreFromCopy(const std::string& path, const std::string& copy, std::string& error) {
    error.clear();
    const fs::path target(path);
    std::error_code ec;
    if (fs::status(target, ec).type() != fs::file_type::not_found) {
        error = "config: something is under the settings file's name already";
        return false;
    }
    if (!fs::is_regular_file(fs::path(copy), ec)) {
        error = "config: the dated copy is not there";
        return false;
    }
    if (!copyWhole(fs::path(copy), target, ec)) {
        error = "config: the dated copy could not be copied back: " + ec.message();
        return false;
    }
    return true;
}

std::string ConfigStore::freshStartMarker(const std::string& path) {
    const fs::path dir = fs::path(path).parent_path();
    return ((dir.empty() ? fs::path(".") : dir) / "start-fresh").string();
}

ConfigStore::FreshStart ConfigStore::takeFreshStartMarker(const std::string& path) {
    FreshStart r;
    if (path.empty()) { return r; }
    std::error_code ec;
    const fs::path marker(freshStartMarker(path));
    if (!fs::is_regular_file(marker, ec)) { return r; }
    r.markerFound = true;
    std::vector<fs::path> files;
    if (fs::is_regular_file(fs::path(path), ec)) { files.emplace_back(path); }
    try {
        for (const std::string& copy : backupsOf(path)) { files.emplace_back(copy); }
    } catch (...) {}
    if (!files.empty()) {
        std::time_t now = std::time(nullptr);
        std::tm t{};
#ifdef _WIN32
        gmtime_s(&t, &now);
#else
        gmtime_r(&now, &t);
#endif
        char stamp[32];
        std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &t);
        const fs::path dest = marker.parent_path() / (std::string("fresh-start-") + stamp);
        fs::create_directories(dest, ec);
        if (ec) { r.failed = true; return r; }
        r.folder = dest.filename().string();
        for (const fs::path& f : files) {
            fs::rename(f, dest / f.filename(), ec);
            if (ec) { r.failed = true; } else { ++r.moved; }
        }
    }
    // The marker goes only when everything it asked for is done: a file held open elsewhere leaves it, and the next start asks again.
    if (!r.failed) { fs::remove(marker, ec); }
    return r;
}

std::string ConfigStore::describeLeftovers(const std::string& path, const std::string& pluginDir, const std::string& logDir) {
    if (path.empty()) { return std::string(); }
    std::error_code ec;
    if (fs::status(fs::path(path), ec).type() != fs::file_type::not_found) { return std::string(); }   // there, or it cannot be looked at
    if (const LookFaultHook fault = gLookFaultHook.load(); fault != nullptr && fault(path)) { return std::string(); }
    // Names only, and never a throw: this runs at the top of start-up.
    auto filesWith = [](const std::string& dir, std::initializer_list<const char*> endings) {
        std::size_t n = 0;
        if (dir.empty()) { return n; }
        std::error_code walk;
        for (fs::directory_iterator it(fs::path(dir), walk), end; !walk && it != end; it.increment(walk)) {
            std::error_code one;
            if (!it->is_regular_file(one) || one) { continue; }
            const fs::path::string_type ext = it->path().extension().native();
            for (const char* e : endings) {
                if (ext == fs::path(e).native()) { ++n; break; }
            }
        }
        return n;
    };
    std::string found;
    auto say = [&found](const char* what, std::size_t n) {
        if (n == 0) { return; }
        found += (found.empty() ? "" : ", ") + std::string(what) + ": " + std::to_string(n);
    };
    std::size_t copies = 0;
    try { copies = backupsOf(path).size(); } catch (...) {}
    say("dated settings copies", copies);
    say("plugin files", filesWith(pluginDir, {".dll", ".so"}));
    say("log files from earlier runs", filesWith(logDir, {".log"}));
    return found;
}

bool ConfigStore::load(const std::string& path, AppConfig& out, std::string& error, LoadReport* report) {
    // Defaults first: every early return below then already leaves `out` in
    // a fully usable state, per the header contract.
    out = AppConfig{};
    error.clear();
    if (report != nullptr) { *report = LoadReport{}; }

    // IS IT THERE? Only "not found" may lead to a first run: any other failure to look (access refused, a drive or a redirected folder that did not
    // answer) says nothing about the file, so the load has FAILED (0.99.118 - it used to read as a first run, and the defaults were then saved over it).
    std::error_code ec;
    fs::file_status st = fs::status(fs::path(path), ec);
    if (const LookFaultHook fault = gLookFaultHook.load(); fault != nullptr && fault(path)) {
        st = fs::file_status(fs::file_type::none);
        ec = std::make_error_code(std::errc::permission_denied);
    }
    if (st.type() != fs::file_type::not_found) {
        if (ec) {
            if (report != nullptr) { report->cannotLook = true; }
            error = "config: cannot tell whether \"" + path + "\" is there: " + ec.message();
            return false;
        }
        return loadFrom(path, path, out, error);
    }
    if (path.empty()) { return true; }
    if (!nearestFolderAnswers(fs::path(path))) {
        if (report != nullptr) { report->cannotLook = true; }
        error = "config: the folder for \"" + path + "\" does not answer, so it cannot be told whether the file is there";
        return false;
    }

    // MISSING. A DATED COPY BESIDE IT MEANS THIS IS NOT A FIRST RUN: the newest copy that reads is the settings (0.99.118: an update must never arrive as
    // a fresh install). The copies are the program's own (backupsOf: "<file>.<YYYYMMDD-HHMMSS>.bak"); a reset moves them away with the file.
    const std::vector<std::string> copies = backupsOf(path);
    int unreadable = 0;
    for (auto it = copies.rbegin(); it != copies.rend(); ++it) {
        std::string why;
        if (loadFrom(*it, path, out, why)) {
            // A dated copy is the file as it stood in the middle of a run, so its clean-exit marker says nothing about how the last run ended:
            // no crash is invented out of it.
            out.telemetryCleanExit = true;
            // The copy is the file as it was BEFORE the last change, so a switch just turned off may read "on" in it (review core-1 finding 5). The ones
            // with a hazard come back at their safe value, and the person switches them on again by choice: the web server, a plugin's tuner and
            // transmitter grants, and the bias tee (power on an antenna port). Everything else is the copy's.
            out.webEnabled = false;
            out.pluginTuneAllowed.clear();
            out.pluginTransmitAllowed.clear();
            out.biasTee.clear();
            if (report != nullptr) {
                report->recoveredFrom = *it;
                report->unreadableCopies = unreadable;
            }
            return true;
        }
        ++unreadable;
    }
    out = AppConfig{};
    if (unreadable > 0) {
        // Settings were here and none of them can be read, so neither can the Usage choice: nothing is sent, and the "off" is not the person's.
        out.telemetryEnabled = false;
        out.telemetryChoiceUnread = true;
        // ... and so cannot the other two data switches (review core-1 finding 3): off until read, never on by default.
        out.diagnosticsEnabled = false;
        out.updateCheckEnabled = false;
    }
    if (report != nullptr) {
        report->unreadableCopies = unreadable;
        report->firstRun = unreadable == 0;
    }
    return true;  // first run (no copy at all), or no copy that reads: defaults, and nothing went wrong with a file that is there
}

// THE DOCUMENT HALF OF load() (shell retirement R5): everything load() does once it holds the text, so that a half of the
// configuration can cross the table as a document and be read by exactly the rules the file is. `label` is what the messages
// call the document - load() passes the path, so every sentence it ever produced is unchanged.
bool ConfigStore::parse(const std::string& text, const std::string& label, AppConfig& out, std::string& error) {
    out = AppConfig{};
    error.clear();

    // allow_exceptions=false: a corrupt file is an expected condition here,
    // not an exceptional one; parse errors surface as a discarded value.
    const json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) {
        error = "config: \"" + label + "\" is not valid JSON";
        return false;
    }
    if (!j.is_object()) {
        error = "config: root of \"" + label + "\" is not a JSON object";
        return false;
    }

    // Schema gate before reading anything else: a different schema number
    // may have renumbered or reinterpreted fields, so none of them can be
    // trusted. Missing schemaVersion is fine (defaults to 1); present but
    // non-integer or != 1 is a mismatch.
    {
        const auto it = j.find("schemaVersion");
        if (it != j.end() && (!it->is_number_integer() || it->get<int>() != 1)) {
            out = AppConfig{};
            error = "config: \"" + label +
                    "\" has an unsupported schemaVersion (expected 1)";
            return false;
        }
    }

    getString(j, "sourceKind", out.sourceKind);
    getString(j, "soapyArgs", out.soapyArgs);
    getBool(j, "lookForNetworkUsrps", out.lookForNetworkUsrps);
    getBool(j, "pluginPressureOfferOff", out.pluginPressureOfferOff);
    getBool(j, "radioSetupDontShow", out.radioSetupDontShow);
    getString(j, "nativeArgs", out.nativeArgs);
    // THE BIAS TEE, PER RADIO (AppConfig::biasTee). Element-wise tolerant: an
    // entry that is not a bool, or whose key is not "<kind>|<args>", is
    // skipped, and an "on" for a radio with no serial is dropped - the file
    // may say it, but no rule of this application would have written it, and
    // it would put power on whichever radio next answered in that socket.
    {
        const auto it = j.find("biasTee");
        if (it != j.end() && it->is_object()) {
            for (auto e = it->begin(); e != it->end(); ++e) {
                if (!e.value().is_boolean()) { continue; }
                const std::string& key = e.key();
                const std::size_t bar = key.find('|');
                if (bar == std::string::npos || bar == 0) { continue; }
                const bool on = e.value().get<bool>();
                if (on && !biasTeeArgsNameARadio(key.substr(bar + 1))) { continue; }
                if (out.biasTee.size() >= kBiasTeeMemoryCap) { break; }
                out.biasTee[key] = on;
            }
        }
        // THE RTL-SDR's OLD MEMORY of one dongle is carried over, under the
        // same rule. "nativeBiasT" - the one bool every other family opened
        // with - is deliberately NOT read: it cannot say which radio it was
        // meant for, so carrying it over would power every one of them, and
        // the next save drops it (see config.hpp).
        std::string rtlArgs;
        bool rtlOn = false;
        getString(j, "rtlBiasTArgs", rtlArgs);
        getBool(j, "rtlBiasT", rtlOn);
        if (!rtlArgs.empty() && (!rtlOn || biasTeeArgsNameARadio(rtlArgs))) {
            const std::string key = biasTeeRadioKey("rtlsdr", rtlArgs);
            if (out.biasTee.count(key) == 0 && out.biasTee.size() < kBiasTeeMemoryCap) {
                out.biasTee[key] = rtlOn;
            }
        }
    }
    // The converters, element-wise tolerant like userPresets: an entry that is
    // not an object is skipped, and every other rule (unknown mode = off, a bad
    // LO = off, no radio = dropped, the cap) is sanitiseConverters', below.
    {
        const auto it = j.find("converters");
        if (it != j.end() && it->is_array()) {
            std::map<std::string, ConverterSetting> conv;
            for (const auto& e : *it) {
                if (!e.is_object()) { continue; }
                std::string radio;
                std::string mode;
                ConverterSetting s;
                getString(e, "radio", radio);
                getString(e, "mode", mode);
                getDouble(e, "loHz", s.loHz);
                getBool(e, "inverted", s.inverted);
                s.mode = converterModeFromKey(mode);
                conv[radio] = s;
            }
            out.converters = std::move(conv);
        }
    }
    // The crystal correction (0.99.56): the switch, strict bool like every
    // other, and the per-radio values - an entry that is not a number is
    // skipped, every other rule (range, step, zero, the cap) is
    // sanitisePpmValues', below. A config written before it has neither and
    // loads as OFF with no values: exactly the behaviour before it existed.
    getBool(j, "ppmCorrection", out.ppmCorrection);
    {
        const auto it = j.find("ppm");
        if (it != j.end() && it->is_object()) {
            for (auto e = it->begin(); e != it->end(); ++e) {
                if (!e.value().is_number()) { continue; }
                out.ppm[e.key()] = e.value().get<double>();
            }
        }
    }
    // The Airspys, element-wise tolerant: an entry that is not an object is
    // skipped, a field of the wrong type keeps its default, and the ranges,
    // the modes and the cap are sanitiseAirspySettings', below.
    {
        const auto it = j.find("airspy");
        if (it != j.end() && it->is_object()) {
            std::map<std::string, AirspySetting> as;
            for (auto e = it->begin(); e != it->end(); ++e) {
                if (!e.value().is_object()) { continue; }
                AirspySetting s;
                getString(e.value(), "mode", s.mode);
                getInt(e.value(), "linearity", s.linearity);
                getInt(e.value(), "sensitivity", s.sensitivity);
                getInt(e.value(), "lna", s.lna);
                getInt(e.value(), "mixer", s.mixer);
                getInt(e.value(), "vga", s.vga);
                getBool(e.value(), "lnaAgc", s.lnaAgc);
                getBool(e.value(), "mixerAgc", s.mixerAgc);
                int decim = static_cast<int>(s.decimation);
                getInt(e.value(), "decimation", decim);
                s.decimation = decim > 0 ? static_cast<unsigned>(decim) : 0u;
                as[e.key()] = s;
            }
            out.airspy = std::move(as);
        }
    }
    // EACH RADIO'S AUTOMATIC GAIN SWITCH, PER RADIO (0.99.73,
    // AppConfig::autoGainByRadio). Element-wise tolerant like the bias tee's
    // memory it shares a key with: an entry that is not a bool, or whose key is
    // not "<kind>|<args>", is skipped and the rest are kept; at most
    // kBiasTeeMemoryCap are kept. No rule about serials here - an "on" is not
    // a power switch (see the field). A file without the key has none.
    {
        const auto it = j.find("autoGainByRadio");
        if (it != j.end() && it->is_object()) {
            for (auto e = it->begin(); e != it->end(); ++e) {
                if (!e.value().is_boolean()) { continue; }
                const std::string& key = e.key();
                const std::size_t bar = key.find('|');
                if (bar == std::string::npos || bar == 0) { continue; }
                if (out.autoGainByRadio.size() >= kBiasTeeMemoryCap) { break; }
                out.autoGainByRadio[key] = e.value().get<bool>();
            }
        }
    }
    // EACH RADIO'S MANUAL GAIN, PER RADIO (0.99.75, AppConfig::manualGainByRadio).
    // Element-wise tolerant, a level deeper than the memories above: a radio whose
    // value is not an object, or whose key is not "<kind>|<args>", is skipped; inside
    // one, a stage with no name or whose value is not a FINITE NUMBER (a string, a
    // bool, null - which is what a NaN is written as - an object) is skipped and the
    // rest are kept; at most AppConfig::kMaxManualGainStages stages of a radio are
    // kept (the first ones, which a JSON object hands back in name order, so the
    // vector is sorted); a radio left with no stage is not kept; and at most
    // kBiasTeeMemoryCap radios. A file without the key has none.
    {
        const auto it = j.find("manualGainByRadio");
        if (it != j.end() && it->is_object()) {
            for (auto e = it->begin(); e != it->end(); ++e) {
                if (!e.value().is_object()) { continue; }
                const std::string& key = e.key();
                const std::size_t bar = key.find('|');
                if (bar == std::string::npos || bar == 0) { continue; }
                std::vector<std::pair<std::string, double>> stages;
                for (auto s = e.value().begin(); s != e.value().end(); ++s) {
                    if (s.key().empty() || !s.value().is_number()) { continue; }
                    const double db = s.value().get<double>();
                    if (!std::isfinite(db)) { continue; }
                    if (stages.size() >= AppConfig::kMaxManualGainStages) { break; }
                    stages.emplace_back(s.key(), db);
                }
                if (stages.empty()) { continue; }
                if (out.manualGainByRadio.size() >= kBiasTeeMemoryCap) { break; }
                out.manualGainByRadio[key] = std::move(stages);
            }
        }
    }
    getString(j, "plutoUri", out.plutoUri);
    getString(j, "rtlTcpAddr", out.rtlTcpAddr);
    getString(j, "soapyAntenna", out.soapyAntenna);
    getString(j, "iqFilePath", out.iqFilePath);
    if (const auto sc = j.find("soundCard"); sc != j.end() && sc->is_object()) {
        getString(*sc, "device", out.soundCard.device);
        getString(*sc, "hostApi", out.soundCard.hostApi);
        getDouble(*sc, "rateHz", out.soundCard.rateHz);
        getString(*sc, "format", out.soundCard.format);
        getInt(*sc, "channel", out.soundCard.channel);
        getBool(*sc, "swapIq", out.soundCard.swapIq);
        getDouble(*sc, "centreHz", out.soundCard.centreHz);
    }
    getDouble(j, "centerHz", out.centerHz);
    getString(j, "mode", out.mode);
    getDouble(j, "bandwidthHz", out.bandwidthHz);
    // The passband set by hand, per mode: one entry at a time, a bad one dropped alone.
    if (const auto it = j.find("modePassbandHz"); it != j.end() && it->is_object()) {
        std::map<std::string, double> widths;
        for (const char* name : cascade::gui::kModeNames) {
            const auto w = it->find(name);
            if (w == it->end() || !w->is_number()) { continue; }
            const double hz = w->get<double>();
            if (std::isfinite(hz) && hz >= cascade::gui::kVfoBwMinHz && hz <= 1.0e8) { widths[name] = hz; }
        }
        out.modePassbandHz = std::move(widths);
    }
    getFloat(j, "squelchDb", out.squelchDb);
    getBool(j, "squelchAuto", out.squelchAuto);
    getFloat(j, "volume", out.volume);
    getInt(j, "audioBufferMs", out.audioBufferMs);
    getString(j, "audioOutputName", out.audioOutputName);
    getString(j, "audioOutputInterface", out.audioOutputInterface);
    getInt(j, "audioBufferAutoMs", out.audioBufferAutoMs);
    getFloat(j, "dbMin", out.dbMin);
    getFloat(j, "dbMax", out.dbMax);
    getFloat(j, "splitRatio", out.splitRatio);
    getDouble(j, "vfoOffsetHz", out.vfoOffsetHz);
    getDouble(j, "sampleRateHz", out.sampleRateHz);
    getBool(j, "stereoEnabled", out.stereoEnabled);
    getInt(j, "deemphasisIndex", out.deemphasisIndex);
    getBool(j, "nrEnabled", out.nrEnabled);
    getFloat(j, "nrStrength", out.nrStrength);
    getInt(j, "agcMode", out.agcMode);
    getFloat(j, "agcFixedGainDb", out.agcFixedGainDb);
    getBool(j, "nbEnabled", out.nbEnabled);
    getFloat(j, "nbThresholdDb", out.nbThresholdDb);
    getInt(j, "toneSquelchKind", out.toneSquelchKind);
    getDouble(j, "toneSquelchHz", out.toneSquelchHz);
    getInt(j, "toneSquelchCode", out.toneSquelchCode);
    getInt(j, "toneSquelchPolarity", out.toneSquelchPolarity);
    getBool(j, "toneRemove", out.toneRemove);
    getInt(j, "meterUnits", out.meterUnits);
    getInt(j, "nrMethod", out.nrMethod);
    getDouble(j, "cwPitchHz", out.cwPitchHz);
    out.eqDb = readEq(j);
    getInt(j, "audioHighPassHz", out.audioHighPassHz);
    getInt(j, "audioLowPassHz", out.audioLowPassHz);
    getInt(j, "filterShape", out.filterShape);
    getBool(j, "ctun", out.ctun);
    getInt(j, "recordAudioFormat", out.recordAudioFormat);
    getInt(j, "recordIqFormat", out.recordIqFormat);
    getDouble(j, "vfoOtherBwHz", out.vfoOtherBwHz);
    getInt(j, "vfoOtherMode", out.vfoOtherMode);
    getDouble(j, "vfoOtherHz", out.vfoOtherHz);
    getInt(j, "vfoActive", out.vfoActive);
    getDouble(j, "stereoPlaceValue", out.stereoPlaceValue);
    getInt(j, "stereoPlaceMode", out.stereoPlaceMode);
    getDouble(j, "cwPeakBoostDb", out.cwPeakBoostDb);
    getDouble(j, "cwPeakWidthHz", out.cwPeakWidthHz);
    getBool(j, "cwPeakOn", out.cwPeakOn);
    getDouble(j, "afcPullInHz", out.afcPullInHz);
    getBool(j, "afcOn", out.afcOn);
    getInt(j, "iqCorrect", out.iqCorrect);
    getDouble(j, "spectrumFrameRateHz", out.spectrumFrameRateHz);
    getInt(j, "spectrumWindow", out.spectrumWindow);
    getInt(j, "spectrumFftSize", out.spectrumFftSize);
    getBool(j, "noiseSquelchOn", out.noiseSquelchOn);
    getDouble(j, "noiseSquelchThresholdDb", out.noiseSquelchThresholdDb);
    getDouble(j, "noiseSquelchTailMs", out.noiseSquelchTailMs);
    out.notchBank = readNotchBank(j);
    getBool(j, "notchEnabled", out.notchEnabled);
    getDouble(j, "notchFreqHz", out.notchFreqHz);
    getDouble(j, "notchQ", out.notchQ);
    getBool(j, "autoNotch", out.autoNotch);
    getBool(j, "bandPlanOverlay", out.bandPlanOverlay);
    getBool(j, "bandPlanFollowMode", out.bandPlanFollowMode);
    getString(j, "patch", out.patch);
    // The patch presets. ELEMENT-WISE TOLERANT, like userPresets, and louder
    // about it: an entry that is not an object with a string name and a
    // string text is a hand-edit or a damaged file, and is dropped with one
    // line in the log rather than taking the rest of the config - or the rest
    // of the list - with it. Every other rule is sanitisePatchPresets', below.
    std::vector<std::size_t> patchPresetPositions;
    {
        const auto it = j.find("patchPresets");
        if (it != j.end() && !it->is_array()) {
            diagLogf("config: patchPresets is not a list - ignored");
        } else if (it != j.end()) {
            std::vector<PatchPreset> presets;
            std::size_t index = 0;
            for (const auto& e : *it) {
                const std::size_t at = index++;
                if (!e.is_object()) {
                    diagLogf("config: patch preset %zu dropped - not an object", at);
                    continue;
                }
                const auto n = e.find("name");
                const auto t = e.find("text");
                if (n == e.end() || !n->is_string() || t == e.end() || !t->is_string()) {
                    diagLogf("config: patch preset %zu dropped - no string name and text", at);
                    continue;
                }
                presets.push_back(PatchPreset{n->get<std::string>(), t->get<std::string>()});
                patchPresetPositions.push_back(at);
            }
            out.patchPresets = std::move(presets);
        }
    }
    // MY TEMPLATES (the patch page's Quick Start), the same shape of list under the same rules. An entry that is not a name and a text goes through as an
    // empty one, which sanitisePatchPresets below drops with its own line in the log, so nothing is dropped unsaid.
    std::vector<std::size_t> patchTemplatePositions;
    if (const auto it = j.find("patchTemplates"); it != j.end() && it->is_array()) {
        std::vector<PatchPreset> templates;
        for (const auto& e : *it) {
            PatchPreset p;
            if (e.is_object() && e.contains("name") && e["name"].is_string() && e.contains("text") && e["text"].is_string()) {
                p = PatchPreset{e["name"].get<std::string>(), e["text"].get<std::string>()};
            }
            patchTemplatePositions.push_back(templates.size());
            templates.push_back(std::move(p));
        }
        out.patchTemplates = std::move(templates);
    }
    getString(j, "patchPresetPrevious", out.patchPresetPrevious);
    // The main view: one of the two faces the window has, or the patch view
    // (the default) for anything else - never a name nothing draws.
    getString(j, "mainView", out.mainView);
    // Absent in a config from before 0.99.49: the rail opens (the default).
    getBool(j, "railCollapsed", out.railCollapsed);
    // Absent in a config from before 0.99.74: the status column opens.
    getBool(j, "statusCollapsed", out.statusCollapsed);
    // Absent in a config from before 0.99.74: the Display section is folded
    // (the default), which is what the tester who asked for it wanted.
    getBool(j, "displayOpen", out.displayOpen);
    if (out.mainView != "patch" && out.mainView != "receiver") { out.mainView = "patch"; }
    getString(j, "bandPlanSelection", out.bandPlanSelection);
    // Carried as written, like bandPlanSelection: which codes are real is a
    // question for the catalogue and country tables of THIS build, answered
    // where they are applied (see config.hpp).
    getString(j, "language", out.language);
    getString(j, "country", out.country);
    // Both are a closed set of three spellings, unlike bandPlanSelection
    // (which is validated against whatever is actually installed, elsewhere,
    // by BandPlan::loadSelection). A hand-edited or future-build value this
    // build does not recognise resets to the default rather than reaching
    // gui::bandPlanSizeTierFromKey / bandPlanPaletteKindFromKey, which would
    // silently apply the identical fallback one layer further in — resetting
    // here keeps the config file itself an honest record of what loaded.
    getString(j, "bandPlanSize", out.bandPlanSize);
    if (out.bandPlanSize != "small" && out.bandPlanSize != "medium" &&
        out.bandPlanSize != "large") {
        out.bandPlanSize = "small";
    }
    getString(j, "bandPlanPalette", out.bandPlanPalette);
    if (out.bandPlanPalette != "classic" && out.bandPlanPalette != "vivid" &&
        out.bandPlanPalette != "mono") {
        out.bandPlanPalette = "classic";
    }
    // THE FREQUENCY DISPLAY STYLE, CLAMPED ON LOAD to a name the painter
    // knows - the same rule mapTrailStyle below follows, and for the same
    // reason: the file is user-editable, and an unknown value would otherwise
    // travel all the way to the draw loop for it to make the fallback
    // decision a second time. getString already leaves the default in place
    // for a non-string, so this only has to reject a string that is not one
    // of the three names.
    //
    // THE THREE NAMES ARE MIRRORED FROM core/tune_control.hpp's
    // tunerStyleFromName, deliberately rather than by including it: core must
    // not depend on gui. tests/test_config.cpp loads each name in turn and
    // asserts the painter reads back the SAME style, so a name added on one
    // side and not the other fails there rather than becoming a setting that
    // saves and then does nothing.
    getString(j, "tunerDisplayStyle", out.tunerDisplayStyle);
    if (out.tunerDisplayStyle != "nixie" && out.tunerDisplayStyle != "neon" &&
        out.tunerDisplayStyle != "plain") {
        out.tunerDisplayStyle = "nixie";
    }
    // EACH BENCH METER'S OWN STYLE, on the same rule as tunerDisplayStyle just
    // above, and for the same reason: the names are MIRRORED from
    // gui/meter_styles_math.hpp's meterStyleFromName (core must not depend on
    // gui) and tests/test_config.cpp holds the two lists together.
    getString(j, "meterStyleVolume", out.meterStyleVolume);
    if (out.meterStyleVolume != "classic" && out.meterStyleVolume != "needle" &&
        out.meterStyleVolume != "led" && out.meterStyleVolume != "peak") {
        out.meterStyleVolume = "classic";
    }
    getString(j, "meterStyleRate", out.meterStyleRate);
    if (out.meterStyleRate != "classic" && out.meterStyleRate != "needle" &&
        out.meterStyleRate != "led" && out.meterStyleRate != "peak") {
        out.meterStyleRate = "classic";
    }
    // E39: the folded advisory's signature: at most 64 characters of hex digits, else "not folded" (the file is user-editable; a stray value would only unfold the card).
    getString(j, "sourceAdvisoryFolded", out.sourceAdvisoryFolded);
    if (out.sourceAdvisoryFolded.size() > 64 ||
        out.sourceAdvisoryFolded.find_first_not_of("0123456789abcdef") != std::string::npos) {
        out.sourceAdvisoryFolded.clear();
    }
    // THE INTERFACE THEME, on the same rule: one of the six foxsdr-ui/1 preset
    // names, anything else today's bench. The names are MIRRORED from
    // gui/theme.cpp's preset table (core must not depend on gui);
    // tests/test_config.cpp holds the two lists together.
    getString(j, "uiTheme", out.uiTheme);
    if (out.uiTheme != "today" && out.uiTheme != "classic-xl" && out.uiTheme != "night" &&
        out.uiTheme != "glass" && out.uiTheme != "daylight" && out.uiTheme != "field") {
        out.uiTheme = "today";
    }
    // The counter's own settings. The scale is the two the painter draws; the
    // readings size is foxsdr-ui/1's sizes.readings range. Clamped here so a
    // hand-edited value never reaches the geometry.
    getInt(j, "counterScale", out.counterScale);
    out.counterScale = std::clamp(out.counterScale, 1, 2);
    getBool(j, "counterSwitches", out.counterSwitches);
    getFloat(j, "readingsScale", out.readingsScale);
    if (!(out.readingsScale >= 1.0f)) { out.readingsScale = 1.0f; }
    if (out.readingsScale > 3.0f) { out.readingsScale = 3.0f; }
    // THE INTERFACE SIZE. Not core/config.cpp's job to know gui/ui_scale.hpp's
    // step table (core does not depend on gui) - the valid spellings are
    // listed here explicitly, the same way uiTheme's five names are just
    // above, and gui/ui_scale.hpp::normalizeChoice repeats the same list on
    // its own side of the boundary. Anything else, including an empty string
    // or a step a future build offers that this one does not, loads as
    // "auto" - the tunerDisplayStyle rule.
    getString(j, "interfaceScale", out.interfaceScale);
    if (out.interfaceScale != "auto" && out.interfaceScale != "100" &&
        out.interfaceScale != "125" && out.interfaceScale != "150" &&
        out.interfaceScale != "175" && out.interfaceScale != "200" &&
        out.interfaceScale != "250") {
        out.interfaceScale = "auto";
    }
    // Both default true, so an older config that has never heard of them
    // arrives with trails drawn and coloured - see AppConfig for why the two
    // are separate switches. Neither has a range to clamp: a bool read by
    // getBool is either the value in the file or the default.
    getBool(j, "mapTrails", out.mapTrails);
    getBool(j, "mapTrailAltitudeColours", out.mapTrailAltitudeColours);
    // Both default true too - see AppConfig for why (bookmarkMarkers had no
    // config field at all before 0.99.54 and always came back on;
    // bookmarkStackNames's feature was the one asked for).
    getBool(j, "bookmarkMarkers", out.bookmarkMarkers);
    getBool(j, "bookmarkStackNames", out.bookmarkStackNames);
    // The spectrum's trace mode: normalised and clamped, not trusted.
    getString(j, "spectrumTraceMode", out.spectrumTraceMode);
    out.spectrumTraceMode =
        traceModeName(traceModeFromName(out.spectrumTraceMode));
    getInt(j, "spectrumAverageMs", out.spectrumAverageMs);
    getString(j, "view3d", out.view3d);
    if (out.view3d.size() > 2048) { out.view3d.clear(); }   // the text of five or ten views is a few hundred bytes, the workspace and the user's layouts (slint layouts_prefs) a thousand more: more is not ours
    getString(j, "pluginMenus", out.pluginMenus);
    out.pluginMenus = pluginMenusSaved(out.pluginMenus);   // only the two words; anything else is never chosen (core/plugin_menus.hpp)
    getString(j, "uiLook", out.uiLook);
    if (out.uiLook != "simple" && out.uiLook != "standard" && out.uiLook != "classic") { out.uiLook.clear(); }   // only the three words; anything else is never chosen
    getString(j, "simpleMemory", out.simpleMemory);
    if (out.simpleMemory.size() > 1024) { out.simpleMemory.clear(); }   // the Simple view's text is under 512 bytes (slint simple_view_logic): more is not ours
    getString(j, "screenLook", out.screenLook);
    if (out.screenLook.size() > 512) { out.screenLook.clear(); }   // the Slint window's eight choices are under 300 bytes (slint screenlook_logic): more is not ours
    out.spectrumAverageMs = static_cast<int>(
        clampTraceAverageMs(static_cast<double>(out.spectrumAverageMs)));
    getInt(j, "mapTrailStyle", out.mapTrailStyle);
    // CLAMPED ON LOAD, not trusted. The file is user-editable and an unknown
    // style would otherwise reach the draw loop and select nothing at all.
    if (out.mapTrailStyle < 0 || out.mapTrailStyle > 2) { out.mapTrailStyle = 0; }   // 0 line, 1 ribbon, 2 altitude ribbon (E39)
    // Clamped, not trusted - the same 16..96 gui::clampAircraftIconPx allows.
    getInt(j, "aircraftIconPx", out.aircraftIconPx);
    out.aircraftIconPx = std::clamp(out.aircraftIconPx, 16, 96);
    getInt(j, "mapTrailWidthPx", out.mapTrailWidthPx);
    out.mapTrailWidthPx = std::clamp(out.mapTrailWidthPx, 1, 96);
    // Defaults false, so a file that predates the key lists every aircraft as
    // it always has; a bool read by getBool is the value in the file or the
    // default, and there is no range to clamp.
    getBool(j, "mapListOnScreenOnly", out.mapListOnScreenOnly);
    // The list's columns (0.99.118): a string that is not one keeps the
    // default (""), and whatever was read goes through the layout's own reader
    // and writer (core/track_list_columns.hpp) so the copy in memory is already
    // clean: Callsign and ID shown, junk dropped, a newer build's names kept,
    // the default stored as "".
    getString(j, "mapListColumns", out.mapListColumns);
    out.mapListColumns = tracklist::formatLayout(tracklist::parseLayout(out.mapListColumns));
    // The radar scope. The range is SNAPPED TO THE LADDER the view defines,
    // never trusted: the file is user-editable, and every ring radius, every
    // ring label and the corner readout are derived from this one number, so a
    // value off the ladder would reach the renderer as a scale nobody chose.
    // Nearest rather than a reset to the default, so a hand-edit that was
    // almost right keeps what it was reaching for.
    getBool(j, "scopeMode", out.scopeMode);
    getInt(j, "scopeRangeNm", out.scopeRangeNm);
    out.scopeRangeNm = cascade::core::clampScopeRangeNm(out.scopeRangeNm);
    // The demod scope, on exactly the same discipline: read, then snapped onto
    // the ladders that define it. Every one of these three indexes a constant
    // array in core/view_settings.hpp, so an unclamped hand-edit would not be a
    // wrong setting - it would be a read off the end of one.
    getBool(j, "demodScopeOpen", out.demodScopeOpen);
    getInt(j, "demodScopeSignal", out.demodScopeSignal);
    out.demodScopeSignal =
        static_cast<int>(cascade::core::scopeSignalFromIndex(out.demodScopeSignal));
    getInt(j, "demodScopeTimebase", out.demodScopeTimebase);
    out.demodScopeTimebase = cascade::core::clampScopeTimebase(out.demodScopeTimebase);
    getInt(j, "demodScopeGain", out.demodScopeGain);
    out.demodScopeGain = cascade::core::clampScopeGain(out.demodScopeGain);
    getBool(j, "demodScopeAutoGain", out.demodScopeAutoGain);
    getInt(j, "demodScopeDisplay", out.demodScopeDisplay);
    out.demodScopeDisplay = cascade::core::clampScopeDisplay(out.demodScopeDisplay);
    // The transmitter. Every index is snapped onto a table that exists; the
    // POWER deliberately is not, because this file does not know which board
    // will be opened - source::clampTxGainDb does it against the board's own
    // published range, and answers silence for anything it cannot honour.
    getBool(j, "transmitOpen", out.transmitOpen);
    getInt(j, "transmitMode", out.transmitMode);
    out.transmitMode = static_cast<int>(cascade::dsp::txModeFromIndex(out.transmitMode));
    getInt(j, "transmitInput", out.transmitInput);
    // AN UNKNOWN INPUT LANDS ON THE TONE, not on the microphone: a
    // hand-edited number this build does not know must not point a
    // transmitter at a room.
    out.transmitInput = static_cast<int>(cascade::core::txInputFromIndex(out.transmitInput));
    getDouble(j, "transmitPowerDb", out.transmitPowerDb);
    getBool(j, "transmitSplit", out.transmitSplit);
    getDouble(j, "transmitSplitHz", out.transmitSplitHz);
    if (!(out.transmitSplitHz > 0.0)) { out.transmitSplitHz = 145.5e6; }
    getDouble(j, "transmitToneHz", out.transmitToneHz);
    if (!(out.transmitToneHz > 0.0) || out.transmitToneHz > 20000.0) {
        out.transmitToneHz = 1000.0;
    }
    getBool(j, "transmitMonitor", out.transmitMonitor);
    getString(j, "transmitArgs", out.transmitArgs);
    // Same discipline for the rail's bank: read, then clamped to one that
    // exists, so a file from a build with more or fewer banks opens somewhere.
    getInt(j, "railBank", out.railBank);
    out.railBank = static_cast<int>(cascade::core::railBankFromIndex(out.railBank));
    // The rebound keys. Read here as plain strings and understood nowhere in
    // this file: gui/key_bindings.hpp turns them into a table, and a line it
    // cannot read is dropped on its own there rather than costing the user the
    // good lines beside it.
    getStringArray(j, "keyBindings", out.keyBindings);
    // LEGACY KEYS, READ AND NEVER WRITTEN. A file saved before the map became
    // one page per plugin carries its single window's rectangle here; it is
    // read so that rectangle can seed the pages' default placement, and save()
    // below deliberately does not emit these four keys — mapPages is the
    // rectangle store now.
    getInt(j, "mapWindowWidth", out.mapWindowWidth);
    getInt(j, "mapWindowHeight", out.mapWindowHeight);
    getInt(j, "mapWindowX", out.mapWindowX);
    getInt(j, "mapWindowY", out.mapWindowY);
    // Per-plugin map pages. Element-wise tolerant like getStringArray: an
    // entry that is not an object is a hand-edit and is skipped, the usable
    // entries survive. Rectangle sanitization happens with the legacy
    // rectangle's below, so the two can never apply different rules.
    {
        const auto it = j.find("mapPages");
        if (it != j.end() && it->is_array()) {
            std::vector<AppConfig::MapPage> pages;
            for (const auto& e : *it) {
                if (!e.is_object()) { continue; }
                AppConfig::MapPage pg;
                getString(e, "plugin", pg.plugin);
                getInt(e, "x", pg.x);
                getInt(e, "y", pg.y);
                getInt(e, "width", pg.width);
                getInt(e, "height", pg.height);
                getBool(e, "open", pg.open);
                // An empty name can never match a plugin, and a duplicate
                // would make one page's geometry restore depend on which
                // entry happened to be read last — first one wins.
                if (pg.plugin.empty()) { continue; }
                const bool dup =
                    std::any_of(pages.begin(), pages.end(),
                                [&pg](const AppConfig::MapPage& q) {
                                    return q.plugin == pg.plugin;
                                });
                if (dup) { continue; }
                pages.push_back(std::move(pg));
                if (pages.size() >= AppConfig::kMaxMapPages) { break; }
            }
            out.mapPages = std::move(pages);
        }
    }
    getBool(j, "rxPositionSet", out.rxPositionSet);
    getDouble(j, "rxLatDeg", out.rxLatDeg);
    getDouble(j, "rxLonDeg", out.rxLonDeg);
    getString(j, "gpsPort", out.gpsPort);
    getInt(j, "gpsBaud", out.gpsBaud);
    getString(j, "pluginCatalogueUrl", out.pluginCatalogueUrl);
    getStringArray(j, "pluginSites", out.pluginSites);
    getBool(j, "pluginBrowserOpen", out.pluginBrowserOpen);
    // The fitted modules window, open flag and rectangle. Its rectangle is
    // sanitized with the map's below, by the same lambda, so the two stores
    // can never apply different rules to the same kind of value.
    getBool(j, "fittedModulesOpen", out.fittedModulesOpen);
    getInt(j, "fittedModulesX", out.fittedModulesX);
    getInt(j, "fittedModulesY", out.fittedModulesY);
    getInt(j, "fittedModulesWidth", out.fittedModulesWidth);
    getInt(j, "fittedModulesHeight", out.fittedModulesHeight);
    getInt(j, "pluginStoreX", out.pluginStoreX);
    getInt(j, "pluginStoreY", out.pluginStoreY);
    getInt(j, "pluginStoreWidth", out.pluginStoreWidth);
    getInt(j, "pluginStoreHeight", out.pluginStoreHeight);
    getInt64(j, "pluginLastUpdateCheck", out.pluginLastUpdateCheck);
    getStringArray(j, "pluginTuneAllowed", out.pluginTuneAllowed);
    getStringArray(j, "closedWindows", out.closedWindows);
    getStringArray(j, "pluginsStopped", out.pluginsStopped);
    // How each plugin runs (0.99.73): an object of strings. A member that is not a
    // string is a hand-edit and is skipped; the words are checked in the sanitiser.
    {
        const auto it = j.find("pluginRun");
        if (it != j.end() && it->is_object()) {
            std::map<std::string, std::string> m;
            for (auto p = it->begin(); p != it->end(); ++p) {
                if (p.value().is_string()) { m[p.key()] = p.value().get<std::string>(); }
            }
            out.pluginRun = std::move(m);
        }
    }
    getStringArray(j, "pluginMuteOverride", out.pluginMuteOverride);
    // Host API level 1 (0.99.31). The grant is a list like the others; the
    // settings store is an object of objects, read element-wise: a member
    // that is not an object, or a value that is not a string, is a hand-edit
    // and is skipped rather than failing the whole file.
    getStringArray(j, "pluginSettingsAllowed", out.pluginSettingsAllowed);
    // Host API level 2 (0.99.74): the TRANSMIT grant, the third list of module file
    // names. The grant is saved and the operator's arming window is NOT: there is no
    // key for the window below and no code that could read one (see config.hpp).
    getStringArray(j, "pluginTransmitAllowed", out.pluginTransmitAllowed);
    {
        const auto it = j.find("pluginSettings");
        if (it != j.end() && it->is_object()) {
            std::map<std::string, std::map<std::string, std::string>> m;
            for (auto p = it->begin(); p != it->end(); ++p) {
                if (!p.value().is_object()) { continue; }
                std::map<std::string, std::string> kv;
                for (auto e = p.value().begin(); e != p.value().end(); ++e) {
                    if (e.value().is_string()) { kv[e.key()] = e.value().get<std::string>(); }
                }
                m[p.key()] = std::move(kv);
            }
            out.pluginSettings = std::move(m);
        }
    }
    {
        // Which names each catalogue id's settings have been filed under (0.99.118). Tolerant entry by entry; the bounds are applied below.
        const auto it = j.find("pluginSettingsNames");
        if (it != j.end() && it->is_object()) {
            cascade::core::PluginNameHistory m;
            for (auto p = it->begin(); p != it->end(); ++p) {
                if (!p.value().is_array()) { continue; }
                std::vector<std::string> names;
                for (const auto& n : p.value()) {
                    if (n.is_string()) { names.push_back(n.get<std::string>()); }
                }
                m[p.key()] = std::move(names);
            }
            out.pluginSettingsNames = std::move(m);
        }
    }
    // The user's own presets. Element-wise tolerant like mapPages: an entry
    // that is not an object is a hand-edit and is skipped; every other rule
    // (key, frequency, label, caps, duplicates) is sanitiseUserPresets', below.
    {
        const auto it = j.find("userPresets");
        if (it != j.end() && it->is_array()) {
            std::vector<UserPreset> presets;
            for (const auto& e : *it) {
                if (!e.is_object()) { continue; }
                UserPreset p;
                getString(e, "plugin", p.plugin);
                getString(e, "label", p.label);
                getDouble(e, "frequencyHz", p.frequencyHz);
                int mode = 0;
                getInt(e, "demodMode", mode);
                p.demodMode = mode < 0 ? 0u : static_cast<std::uint32_t>(mode);
                getDouble(e, "bandwidthHz", p.bandwidthHz);
                presets.push_back(std::move(p));
            }
            out.userPresets = std::move(presets);
        }
    }
    // Which radio each plugin runs on: pluginRun's shape, a number for a word. Only whole numbers count; the rest of the rules are sanitisePluginRadio's.
    {
        const auto it = j.find("pluginRadio");
        if (it != j.end() && it->is_object()) {
            std::map<std::string, int> m;
            for (auto e = it->begin(); e != it->end(); ++e) {
                if (e.value().is_number_integer()) { m[e.key()] = e.value().get<int>(); }
            }
            out.pluginRadio = std::move(m);
        }
    }
    // S-meter calibration: one text per device, each checked by the table's own parser (a bad text drops THAT device's calibration whole), bounded in count and size.
    {
        const auto it = j.find("smeterCal");
        if (it != j.end() && it->is_object()) {
            std::map<std::string, std::string> m;
            for (auto e = it->begin(); e != it->end() && m.size() < 32; ++e) {
                if (!e.value().is_string() || e.key().empty() || e.key().size() > 256) { continue; }
                const std::string text = e.value().get<std::string>();
                smeter::CalTable probe;
                if (text.size() > 8192 || !probe.fromText(text) || probe.size() == 0) { continue; }
                m[e.key()] = probe.toText();
            }
            out.smeterCal = std::move(m);
        }
    }
    // Radios 2 to 8, element-wise tolerant like userPresets: an entry that is not an object is skipped, a field of the wrong type keeps its default,
    // and every value is clamped by sanitiseSavedRadios below. Reading stops at 4 x the limit so a hostile file cannot make this loop long.
    {
        const auto it = j.find("radios");
        if (it != j.end() && it->is_array()) {
            std::vector<SavedRadio> radios;
            for (const auto& e : *it) {
                if (!e.is_object()) { continue; }
                if (radios.size() >= static_cast<std::size_t>(kMaxSavedRadios) * 4u) { break; }
                SavedRadio r;
                getInt(e, "number", r.number);
                getString(e, "sourceKind", r.sourceKind);
                getString(e, "args", r.args);
                getDouble(e, "sampleRateHz", r.sampleRateHz);
                getString(e, "antenna", r.antenna);
                getDouble(e, "toneHz", r.toneHz);
                getDouble(e, "centerHz", r.centerHz);
                getString(e, "mode", r.mode);
                getDouble(e, "bandwidthHz", r.bandwidthHz);
                getDouble(e, "vfoOffsetHz", r.vfoOffsetHz);
                getDouble(e, "squelchDb", r.squelchDb);
                getBool(e, "squelchAuto", r.squelchAuto);
                getDouble(e, "volume", r.volume);
                getBool(e, "muted", r.muted);
                getInt(e, "deemphasisIndex", r.deemphasisIndex);
                getBool(e, "stereoEnabled", r.stereoEnabled);
                getBool(e, "nrEnabled", r.nrEnabled);
                getDouble(e, "nrStrength", r.nrStrength);
                getInt(e, "agcMode", r.agcMode);
                getDouble(e, "agcFixedGainDb", r.agcFixedGainDb);
                getBool(e, "nbEnabled", r.nbEnabled);
                getDouble(e, "nbThresholdDb", r.nbThresholdDb);
                getInt(e, "toneSquelchKind", r.toneSquelchKind);
                getDouble(e, "toneSquelchHz", r.toneSquelchHz);
                getInt(e, "toneSquelchCode", r.toneSquelchCode);
                getInt(e, "toneSquelchPolarity", r.toneSquelchPolarity);
                getBool(e, "toneRemove", r.toneRemove);
                getInt(e, "meterUnits", r.meterUnits);
                getInt(e, "nrMethod", r.nrMethod);
                getDouble(e, "cwPitchHz", r.cwPitchHz);
                r.eqDb = readEq(e);
                getInt(e, "audioHighPassHz", r.audioHighPassHz);
                getInt(e, "audioLowPassHz", r.audioLowPassHz);
                getInt(e, "filterShape", r.filterShape);
                getBool(e, "ctun", r.ctun);
                getInt(e, "recordAudioFormat", r.recordAudioFormat);
                getInt(e, "recordIqFormat", r.recordIqFormat);
                getDouble(e, "vfoOtherBwHz", r.vfoOtherBwHz);
                getInt(e, "vfoOtherMode", r.vfoOtherMode);
                getDouble(e, "vfoOtherHz", r.vfoOtherHz);
                getInt(e, "vfoActive", r.vfoActive);
                getDouble(e, "stereoPlaceValue", r.stereoPlaceValue);
                getInt(e, "stereoPlaceMode", r.stereoPlaceMode);
                getDouble(e, "cwPeakBoostDb", r.cwPeakBoostDb);
                getDouble(e, "cwPeakWidthHz", r.cwPeakWidthHz);
                getBool(e, "cwPeakOn", r.cwPeakOn);
                getDouble(e, "afcPullInHz", r.afcPullInHz);
                getBool(e, "afcOn", r.afcOn);
                getInt(e, "iqCorrect", r.iqCorrect);
                getDouble(e, "spectrumFrameRateHz", r.spectrumFrameRateHz);
                getInt(e, "spectrumWindow", r.spectrumWindow);
                getInt(e, "spectrumFftSize", r.spectrumFftSize);
                getBool(e, "noiseSquelchOn", r.noiseSquelchOn);
                getDouble(e, "noiseSquelchThresholdDb", r.noiseSquelchThresholdDb);
                getDouble(e, "noiseSquelchTailMs", r.noiseSquelchTailMs);
                r.notchBank = readNotchBank(e);
                getBool(e, "notchEnabled", r.notchEnabled);
                getDouble(e, "notchFreqHz", r.notchFreqHz);
                getDouble(e, "notchQ", r.notchQ);
                getBool(e, "autoNotch", r.autoNotch);
                getInt(e, "audioRoute", r.audioRoute);
                getBool(e, "running", r.running);
                radios.push_back(std::move(r));
            }
            out.radios = std::move(radios);
        }
    }
    getBool(j, "webEnabled", out.webEnabled);
    getString(j, "webBindAddress", out.webBindAddress);
    getInt(j, "webPort", out.webPort);
    getBool(j, "catEnabled", out.catEnabled);
    getBool(j, "catBindAll", out.catBindAll);
    getInt(j, "catPort", out.catPort);
    getString(j, "catAllow", out.catAllow);
    getBool(j, "tciEnabled", out.tciEnabled);
    getBool(j, "tciBindAll", out.tciBindAll);
    getInt(j, "tciPort", out.tciPort);
    getString(j, "tciAllow", out.tciAllow);
    getBool(j, "udpAudioEnabled", out.udpAudioEnabled);
    getString(j, "udpAudioHost", out.udpAudioHost);
    getInt(j, "udpAudioPort", out.udpAudioPort);
    getInt(j, "udpAudioRadio", out.udpAudioRadio);
    getInt(j, "udpAudioPacketFrames", out.udpAudioPacketFrames);
    // The timed recordings: element-wise tolerant like the radios (an entry that is not an object is skipped, a field of the wrong type keeps its
    // default) and every entry is judged by sched::sanitise below. Reading stops at 4 x the limit so a hostile file cannot make this loop long.
    {
        const auto it = j.find("schedule");
        if (it != j.end() && it->is_array()) {
            std::vector<sched::Entry> entries;
            for (const auto& e : *it) {
                if (!e.is_object()) { continue; }
                if (entries.size() >= static_cast<std::size_t>(sched::kMaxEntries) * 4u) { break; }
                sched::Entry x;
                int id = 0, repeat = 0, outcome = 0;
                std::int64_t big = 0;
                getInt(e, "id", id);
                x.id = id > 0 ? static_cast<std::uint32_t>(id) : 0u;
                getString(e, "name", x.name);
                getInt(e, "radio", x.radio);
                if (const auto s = e.find("startUnix"); s != e.end() && s->is_number_integer()) { x.startUnix = s->get<std::int64_t>(); }
                getInt(e, "lengthS", x.lengthS);
                getInt(e, "repeat", repeat);
                x.repeat = static_cast<sched::Repeat>(repeat);
                getBool(e, "tune", x.tune);
                getDouble(e, "freqHz", x.freqHz);
                getInt(e, "mode", x.mode);
                getDouble(e, "bandwidthHz", x.bandwidthHz);
                getBool(e, "recordAudio", x.recordAudio);
                getBool(e, "recordIq", x.recordIq);
                getBool(e, "returnToWhereIWas", x.returnToWhereIWas);
                getBool(e, "enabled", x.enabled);
                if (const auto s = e.find("createdUnix"); s != e.end() && s->is_number_integer()) { x.createdUnix = s->get<std::int64_t>(); }
                if (const auto s = e.find("lastStartUnix"); s != e.end() && s->is_number_integer()) { x.lastStartUnix = s->get<std::int64_t>(); }
                getInt(e, "lastOutcome", outcome);
                x.lastOutcome = static_cast<sched::Outcome>(outcome);
                getInt(e, "missed", x.missed);
                (void)big;
                entries.push_back(std::move(x));
            }
            out.schedule = std::move(entries);
        }
    }
    getString(j, "webUsername", out.webUsername);
    getString(j, "webPasswordRecord", out.webPasswordRecord);
    getBool(j, "webTlsEnabled", out.webTlsEnabled);
    getString(j, "webTlsCertThumbprint", out.webTlsCertThumbprint);
    getBool(j, "webListenersEnabled", out.webListenersEnabled);
    getString(j, "webListenerPasswordRecord", out.webListenerPasswordRecord);
    getInt(j, "webMaxListeners", out.webMaxListeners);
    getInt(j, "webListenerIdleSeconds", out.webListenerIdleSeconds);
    getInt(j, "webListenerSessionSeconds", out.webListenerSessionSeconds);
    getBool(j, "webListenersMayTune", out.webListenersMayTune);
    getBool(j, "webChatEnabled", out.webChatEnabled);
    getBool(j, "updateCheckEnabled", out.updateCheckEnabled);
    getString(j, "updateChannel", out.updateChannel);
    if (out.updateChannel != "beta") { out.updateChannel = "stable"; }
    getStringArray(j, "messagesSeen", out.messagesSeen);
    getBool(j, "telemetryEnabled", out.telemetryEnabled);
    getBool(j, "telemetryChoiceUnread", out.telemetryChoiceUnread);
    if (out.telemetryEnabled) { out.telemetryChoiceUnread = false; }   // a stored "on" is a choice
    getString(j, "telemetryInstallId", out.telemetryInstallId);
    getUint64(j, "telemetryLaunches", out.telemetryLaunches);
    getUint64(j, "telemetryCrashes", out.telemetryCrashes);
    getUint64(j, "telemetryExitsDied", out.telemetryExitsDied);
    getUint64(j, "telemetryExitsKilled", out.telemetryExitsKilled);
    getUint64(j, "telemetryExitsEnded", out.telemetryExitsEnded);
    getUint64(j, "telemetryExitsUnknown", out.telemetryExitsUnknown);
    getUint64(j, "telemetrySessionStarted", out.telemetrySessionStarted);
    getString(j, "telemetryFirstRun", out.telemetryFirstRun);
    getString(j, "telemetryFirstVersion", out.telemetryFirstVersion);
    getBool(j, "telemetryCleanExit", out.telemetryCleanExit);
    getString(j, "telemetryPending", out.telemetryPending);
    getString(j, "testerToken", out.testerToken);
    getBool(j, "testerTokenInvalid", out.testerTokenInvalid);
    getString(j, "testerAppToken", out.testerAppToken);
    getString(j, "testerAppTokenName", out.testerAppTokenName);
    getString(j, "testerUsageCurrent", out.testerUsageCurrent);
    getStringArray(j, "testerUsagePending", out.testerUsagePending);
    getBool(j, "diagnosticsEnabled", out.diagnosticsEnabled);
    getBool(j, "diagnosticsMinidump", out.diagnosticsMinidump);
    getStringArray(j, "crashUploadRecent", out.crashUploadRecent);
    getUint64(j, "crashUploadWindowStart", out.crashUploadWindowStart);
    {
        // Stored as a uint64 like its neighbours and narrowed here, because the
        // count is a small number and a config that put 2^40 in it must not
        // wrap into a value the limiter reads as "nothing sent yet".
        std::uint64_t count = out.crashUploadWindowCount;
        getUint64(j, "crashUploadWindowCount", count);
        out.crashUploadWindowCount =
            (count > 1000ull) ? 1000u : static_cast<std::uint32_t>(count);
    }
    getUint64(j, "crashUploadBlockedUntil", out.crashUploadBlockedUntil);

    // THE INSTALL ID IS VALIDATED, NOT TRUSTED. It is the one telemetry field
    // that leaves the machine as free text, so a config that put something
    // meaningful there — a name, an email, a hostname — must not be able to
    // turn an anonymous counter into an identifying one. Anything that is not
    // exactly 32 lowercase hex characters is discarded, and reporting is
    // switched off with it: continuing with a fresh id would silently re-opt
    // the user in to something they may have been trying to disable by hand.
    if (!out.telemetryInstallId.empty() && !validInstallId(out.telemetryInstallId)) {
        out.telemetryInstallId.clear();
        out.telemetryEnabled = false;
        out.telemetryPending.clear();
    }
    // An id is MINTED on first run rather than disabling reporting: with
    // reporting on by default, a fresh install legitimately has no id yet,
    // and treating that as "switch it off" would mean it never reported at
    // all. A HAND-EDITED bad id still disables it (above) - that path is a
    // user trying to intervene, and is respected.
    if (out.telemetryPending.size() > AppConfig::kMaxPendingReportBytes) {
        out.telemetryPending.clear();
    }
    // The first-run fields travel in every report, so they get the install
    // id's rule: anything that is not exactly the expected shape - a
    // hand-edited name, a sentence - is dropped rather than transmitted. And
    // without an id they mean nothing, so they go with it.
    if (!validFirstRunDate(out.telemetryFirstRun) || out.telemetryInstallId.empty()) {
        out.telemetryFirstRun.clear();
    }
    if (!validFirstVersion(out.telemetryFirstVersion) || out.telemetryInstallId.empty()) {
        out.telemetryFirstVersion.clear();
    }

    // THE TESTER TOKEN, VALIDATED, NOT TRUSTED - exactly telemetryInstallId's
    // rule and for the same reason: it is the one tester-usage field that
    // leaves the machine as free text, so a hand-edited value that is not
    // exactly the site's own shape (32 lowercase hex characters) must not be
    // sent anywhere. Unlike telemetryInstallId a bad value does not disable
    // anything by itself - there is no separate "enabled" flag here, the
    // token's presence IS the opt-in - so clearing it is the whole repair,
    // and whatever the tester had queued to send is queued for nobody now.
    if (!out.testerToken.empty() && !validTesterToken(out.testerToken)) {
        out.testerToken.clear();
        out.testerTokenInvalid = false;
        out.testerUsageCurrent.clear();
        out.testerUsagePending.clear();
    }
    // THE APP TOKEN, VALIDATED THE SAME WAY AND INDEPENDENTLY OF testerToken
    // above - a hand-edited value that is not exactly 40 lowercase hex
    // characters (core::validAppToken) is refused rather than sent, and
    // there being no separate "linked" flag here is deliberate: the app
    // token's own presence, confirmed by name before it was ever stored
    // (gui/app_window.cpp's drawTesterLinkPrompt), IS the link.
    if (!out.testerAppToken.empty() && !cascade::core::validAppToken(out.testerAppToken)) {
        out.testerAppToken.clear();
        out.testerAppTokenName.clear();
    }
    if (out.testerAppToken.empty()) {
        // A name with no token to go with it is meaningless and must not
        // survive to be shown as though it still named a link.
        out.testerAppTokenName.clear();
    }
    if (out.testerUsageCurrent.size() > AppConfig::kMaxPendingReportBytes) {
        out.testerUsageCurrent.clear();
    }
    // THE ACTIVE IDENTITY - the app token when there is one, exactly
    // AppWindow::activeTesterToken()'s own rule, applied here too so the
    // pending-queue filter below and the "nothing to retry" rule agree with
    // what testerUsageStartup will use at the next launch.
    const std::string active = !out.testerAppToken.empty() ? out.testerAppToken : out.testerToken;
    // WITH NO ACTIVE IDENTITY, THERE IS NOTHING TO RETRY. A file that carries
    // a queue but no token at all is either a hand-edit or a code that was
    // removed after the last save landed mid-write; either way, nothing here
    // is this session's to send under an identity the tester no longer has.
    if (active.empty()) {
        out.testerUsagePending.clear();
    }
    // Element-wise tolerant, like the plugin-name lists: an oversized entry
    // (a corrupt or hand-edited file) is dropped on its own, and the queue is
    // capped at TesterUsageQueue::kMax - a hand-edited file claiming more
    // must not become an unbounded send loop at the next launch.
    //
    // A REPORT QUEUED UNDER A DIFFERENT TOKEN IS DROPPED, NOT CARRIED OVER:
    // replacing a revoked or mistyped code must never let an old session's
    // report be sent under the new one - it would land on the wrong
    // tester's entry on the site. tests/test_tester_usage.cpp drives this
    // through core::TesterUsageQueue::dropOthers directly; this is the same
    // rule applied at load, for a queue that was written under an identity
    // this file no longer names. (A migration exchange REWRITES the queue's
    // token before this ever runs again - core::TesterUsageQueue::
    // rewriteToken - so this filter never has to reconcile a portal-token
    // queue against an app-token identity itself.)
    {
        std::vector<std::string> kept;
        for (std::string& s : out.testerUsagePending) {
            if (s.empty() || s.size() > AppConfig::kMaxPendingReportBytes) { continue; }
            if (cascade::core::tokenOfReport(s) != active) { continue; }
            kept.push_back(std::move(s));
            if (kept.size() >= cascade::core::TesterUsageQueue::kMax) { break; }
        }
        out.testerUsagePending = std::move(kept);
    }

    // Range sanitization — each rule and its WHY is documented in the header.
    const AppConfig defaults;
    out.volume = clampf(out.volume, 0.0f, 1.0f);
    if (!cascade::sink::validAudioBufferSetting(out.audioBufferMs)) {
        out.audioBufferMs = 0;  // automatic: see the header
    }
    // The depth AUTOMATIC reached last time: the same legal set, and 0 ("it never had to") for
    // anything else, so a hand-edited 5000 cannot start the next session five seconds behind.
    if (!cascade::sink::validAudioBufferSetting(out.audioBufferAutoMs)) {
        out.audioBufferAutoMs = 0;
    }
    out.splitRatio = clampf(out.splitRatio, 0.1f, 0.9f);
    if (out.deemphasisIndex < 0) { out.deemphasisIndex = 0; }
    if (out.deemphasisIndex > 2) { out.deemphasisIndex = 2; }
    out.nrStrength = clampf(out.nrStrength, 0.0f, 1.0f);
    // AGC choice and noise blanker: out of range lands on the nearest end (a NaN cannot be in JSON, but "not >=" keeps one off the filters).
    if (out.agcMode < 0) { out.agcMode = 0; }
    if (out.agcMode > 4) { out.agcMode = 4; }
    out.agcFixedGainDb = !(out.agcFixedGainDb >= -20.0f) ? -20.0f : clampf(out.agcFixedGainDb, -20.0f, 40.0f);
    out.nbThresholdDb = !(out.nbThresholdDb >= 6.0f) ? 6.0f : clampf(out.nbThresholdDb, 6.0f, 30.0f);
    clampToneSquelch(out.toneSquelchKind, out.toneSquelchHz, out.toneSquelchCode, out.toneSquelchPolarity);
    out.meterUnits = out.meterUnits < 0 ? 0 : (out.meterUnits > 2 ? 2 : out.meterUnits);
    out.nrMethod = out.nrMethod < 0 ? 0 : (out.nrMethod > 2 ? 2 : out.nrMethod);
    out.cwPitchHz = !(out.cwPitchHz >= 300.0) ? 700.0 : (out.cwPitchHz > 1200.0 ? 1200.0 : out.cwPitchHz);
    out.audioHighPassHz = sanitiseHp(out.audioHighPassHz);
    out.audioLowPassHz = sanitiseLp(out.audioLowPassHz);
    out.filterShape = out.filterShape < 0 || out.filterShape > 3 ? 0 : out.filterShape;
    out.recordIqFormat = out.recordIqFormat < 0 || out.recordIqFormat > 1 ? 0 : out.recordIqFormat;
    out.recordAudioFormat = out.recordAudioFormat < 0 || out.recordAudioFormat > 2 ? 0 : out.recordAudioFormat;
    out.vfoActive = out.vfoActive == 1 ? 1 : 0;
    out.vfoOtherMode = out.vfoOtherMode < 1 || out.vfoOtherMode > 8 ? 0 : out.vfoOtherMode;
    out.vfoOtherHz = !(out.vfoOtherHz > 0.0) || out.vfoOtherHz > 1e12 || out.vfoOtherMode == 0 ? 0.0 : out.vfoOtherHz;
    out.vfoOtherBwHz = !(out.vfoOtherBwHz > 0.0) ? 0.0 : (out.vfoOtherBwHz > 1e9 ? 0.0 : out.vfoOtherBwHz);
    out.stereoPlaceMode = out.stereoPlaceMode < 0 || out.stereoPlaceMode > 3 ? 0 : out.stereoPlaceMode;
    out.stereoPlaceValue = !(out.stereoPlaceValue >= -90.0) ? 0.0 : (out.stereoPlaceValue > 90.0 ? 0.0 : out.stereoPlaceValue);
    if (out.stereoPlaceMode == 1 && (out.stereoPlaceValue < -1.0 || out.stereoPlaceValue > 1.0)) { out.stereoPlaceValue = 0.0; }
    if (out.stereoPlaceMode == 2 && (out.stereoPlaceValue < 0.0 || out.stereoPlaceValue > 1.0)) { out.stereoPlaceValue = 0.0; }
    out.cwPeakWidthHz = !(out.cwPeakWidthHz >= 30.0) ? 100.0 : (out.cwPeakWidthHz > 500.0 ? 500.0 : out.cwPeakWidthHz);
    out.cwPeakBoostDb = !(out.cwPeakBoostDb >= 0.0) ? 12.0 : (out.cwPeakBoostDb > 24.0 ? 24.0 : out.cwPeakBoostDb);
    out.afcPullInHz = !(out.afcPullInHz >= 50.0) ? 2500.0 : (out.afcPullInHz > 20000.0 ? 20000.0 : out.afcPullInHz);
    out.iqCorrect = out.iqCorrect < 0 || out.iqCorrect > 7 ? 0 : out.iqCorrect;
    out.spectrumFftSize = sanitiseSpectrumFft(out.spectrumFftSize);
    out.spectrumWindow = out.spectrumWindow < 0 ? 3 : (out.spectrumWindow > 4 ? 3 : out.spectrumWindow);
    out.spectrumFrameRateHz = sanitiseSpectrumFps(out.spectrumFrameRateHz);
    out.noiseSquelchThresholdDb = !(out.noiseSquelchThresholdDb >= -90.0) ? -90.0 : (out.noiseSquelchThresholdDb > 0.0 ? 0.0 : out.noiseSquelchThresholdDb);
    out.noiseSquelchTailMs = !(out.noiseSquelchTailMs >= 0.0) ? 0.0 : (out.noiseSquelchTailMs > 2000.0 ? 2000.0 : out.noiseSquelchTailMs);
    out.notchBank = sanitiseNotchBank(std::move(out.notchBank));
    out.notchFreqHz = clampd(out.notchFreqHz, 10.0, 20000.0);
    out.notchQ = clampd(out.notchQ, 0.1, 1000.0);
    // At least kMinRangeSpanDb apart, which is the rule every writer of this pair follows (the
    // Display sliders, the web control, the right-click menu: core/display_range.hpp). It used to
    // be MORE than 10 dB, so a pair a person left exactly 10 apart was accepted all session and
    // thrown away at the next start.
    if (!(std::isfinite(out.dbMin) && std::isfinite(out.dbMax) &&
          spanIsEnough(out.dbMin, out.dbMax))) {
        // Reset BOTH: clamping one end would invent a range nobody chose.
        out.dbMin = defaults.dbMin;
        out.dbMax = defaults.dbMax;
    }
    // WHICH WINDOW THAT PAIR IS (0.99.76): the word the file carries, or - for a file from before
    // there was one, when the pair WAS the window - Manual if the pair is anything but the program's
    // own. Read after the repair above, so a pair that was refused is not Manual on defaults it
    // never chose. One of two spellings in memory whatever the file held.
    {
        std::string word;
        getString(j, "waterfallRangeMode", word);
        out.waterfallRangeMode =
            rangeModeName(resolveRangeMode(word, DbPair{out.dbMin, out.dbMax}));
    }
    if (out.sourceKind != "siggen" && out.sourceKind != "file" &&
        out.sourceKind != "soapy" && out.sourceKind != "rtlsdr" &&
        out.sourceKind != "hackrf" && out.sourceKind != "airspy" &&
        out.sourceKind != "airspyhf" && out.sourceKind != "sdrplay" &&
        out.sourceKind != "mirisdr" && out.sourceKind != "rx888" &&
        out.sourceKind != "pluto" && out.sourceKind != "soundcard" &&
        out.sourceKind != "aor" && out.sourceKind != "hydrasdr" &&
        out.sourceKind != "rtltcp" && out.sourceKind != "kiwisdr" && out.sourceKind != "rawiq" && !isWireBSourceKind(out.sourceKind)) {
        out.sourceKind = defaults.sourceKind;
    }
    // The sound card's settings, each back to its default on its own when
    // hand-edited into nonsense (see the header).
    if (out.soundCard.format != "real" && out.soundCard.format != "iq") {
        out.soundCard.format = defaults.soundCard.format;
    }
    out.soundCard.channel = (out.soundCard.channel == 1) ? 1 : 0;
    if (!std::isfinite(out.soundCard.rateHz) || out.soundCard.rateHz < 8000.0 ||
        out.soundCard.rateHz > 768000.0) {
        out.soundCard.rateHz = defaults.soundCard.rateHz;
    }
    if (!std::isfinite(out.soundCard.centreHz)) { out.soundCard.centreHz = 0.0; }
    // AN EMPTY PLUTO ADDRESS IS NOT A CHOICE, it is a field that was cleared
    // or a key hand-edited to "". The box would come up blank with nothing
    // saying what belongs in it, so it falls back to the address the board
    // serves out of the box - the same answer a config that has never seen
    // the key gets.
    if (out.plutoUri.empty()) { out.plutoUri = defaults.plutoUri; }
    // The rtl_tcp server's address, the same rule: a cleared box is a field
    // that was emptied, not a choice, and falls back to the server's own
    // default (this machine, port 1234).
    if (out.rtlTcpAddr.empty()) { out.rtlTcpAddr = defaults.rtlTcpAddr; }
    // Map window geometry is validated as ONE rectangle: any bad component
    // discards all four, so the window falls back to the size derived from the
    // monitor rather than to a rectangle half of which somebody hand-edited.
    // See the header for why zero width is the "nothing saved" sentinel and
    // why the position rides with the size.
    {
        // ONE rule for both stores, written once. A per-page rectangle failing
        // it zeroes only that entry's rectangle — the entry itself, with its
        // plugin name and open flag, survives and falls back to default
        // placement, because "where the window sat" and "whether it was open"
        // are separate decisions and only one of them went bad.
        const auto rectOk = [](int x, int y, int w, int h) {
            const bool sized = w != 0 || h != 0;
            const bool sizeOk = w >= AppConfig::kMapWindowMinPx &&
                                w <= AppConfig::kMapWindowMaxPx &&
                                h >= AppConfig::kMapWindowMinPx &&
                                h <= AppConfig::kMapWindowMaxPx;
            const bool posOk = x >= -AppConfig::kMapWindowMaxPx &&
                               x <= AppConfig::kMapWindowMaxPx &&
                               y >= -AppConfig::kMapWindowMaxPx &&
                               y <= AppConfig::kMapWindowMaxPx;
            return sized && sizeOk && posOk;
        };
        if (!rectOk(out.mapWindowX, out.mapWindowY, out.mapWindowWidth,
                    out.mapWindowHeight)) {
            out.mapWindowWidth = 0;
            out.mapWindowHeight = 0;
            out.mapWindowX = 0;
            out.mapWindowY = 0;
        }
        for (AppConfig::MapPage& pg : out.mapPages) {
            if (!rectOk(pg.x, pg.y, pg.width, pg.height)) {
                pg.x = 0;
                pg.y = 0;
                pg.width = 0;
                pg.height = 0;
            }
        }
        // The fitted modules window, under the same rule and for the same
        // reason: a half-rejected rectangle is a rectangle nobody chose. The
        // open flag is deliberately left alone — it is a separate decision,
        // and a bad rectangle must not close a window the user left open.
        if (!rectOk(out.fittedModulesX, out.fittedModulesY, out.fittedModulesWidth,
                    out.fittedModulesHeight)) {
            out.fittedModulesX = 0;
            out.fittedModulesY = 0;
            out.fittedModulesWidth = 0;
            out.fittedModulesHeight = 0;
        }
        // The plugin store window's rectangle (0.99.72): the same rule.
        if (!rectOk(out.pluginStoreX, out.pluginStoreY, out.pluginStoreWidth,
                    out.pluginStoreHeight)) {
            out.pluginStoreX = 0;
            out.pluginStoreY = 0;
            out.pluginStoreWidth = 0;
            out.pluginStoreHeight = 0;
        }
    }
    // The receiver's position is validated as ONE position, for the same reason
    // the rectangle above is validated as one rectangle: a latitude clamped to
    // a pole beside a longitude the user did type is a place nobody chose, and
    // it would then be the origin of every range, bearing and coverage wedge on
    // the map. See the header for why the flag exists rather than a sentinel.
    //
    // WRITTEN AS A POSITIVE RANGE TEST, not as the negation of one. `!(lat >
    // 90 || lat < -90)` accepts NaN; `lat >= -90 && lat <= 90` rejects it,
    // which is the same rule the preset frequency check follows and the reason
    // no separate isfinite() test is needed here.
    {
        // AND NOT THE ORIGIN. 0 N 0 E with the flag set used to load as a set
        // position, on the argument that the origin is a place and the flag,
        // not a sentinel, says whether it is meant. A real user's scope was
        // then found measuring from the Gulf of Guinea, the view dragged three
        // thousand miles to the coast it belonged on: the pair had been
        // applied from a control whose fields still read 0.00000. The one
        // receiver that could honestly sit at 0,0 is a buoy. The application
        // now refuses the pair at every door (receiverPositionAcceptable in
        // core/receiver_position.hpp), and a file that carries it opens as UNSET -
        // which is what puts the one-click offers back on the rail for the
        // user who has it.
        const bool inRange =
            cascade::core::receiverPositionAcceptable(out.rxLatDeg, out.rxLonDeg);
        if (!out.rxPositionSet || !inRange) {
            out.rxPositionSet = false;
            out.rxLatDeg = 0.0;
            out.rxLonDeg = 0.0;
        }
    }
    // The GPS port and baud, by the port layer's rules and no others (see the
    // include note at the top). A name that sanitises to nothing loads as "no
    // port chosen", which is the honest reading of a hand-edit the port layer
    // could never open; a baud off the list is a rate the port cannot be set
    // to, so the default is restored rather than a request the driver would
    // refuse being persisted for every launch to come.
    out.gpsPort = sanitiseSerialPortName(out.gpsPort);
    if (!serialBaudSupported(out.gpsBaud)) {
        out.gpsBaud = defaults.gpsBaud;
    }
    // An empty catalogue URL is a hand-edit (or a deleted value), not a
    // request for "no catalogue": restore the published default rather than
    // leaving the browser with nothing it could ever fetch. Any non-empty
    // value is kept verbatim — see the header for why validation lives in
    // PluginRepo and not in a second place here.
    if (out.pluginCatalogueUrl.empty()) {
        out.pluginCatalogueUrl = defaults.pluginCatalogueUrl;
    }
    // The plugin sites, after the override above is settled (a site equal to it is
    // dropped). See sanitisePluginSites.
    out.pluginSites = sanitisePluginSites(out.pluginSites, out.pluginCatalogueUrl);
    // A timestamp before the epoch is a hand-edit or a backwards clock; either
    // way "never checked" is the only reading that cannot mislead the UI.
    if (out.pluginLastUpdateCheck < 0) {
        out.pluginLastUpdateCheck = 0;
    }
    // Web server: the port is sanitized because it drives a numeric control;
    // the ADDRESS and the password record are not, because each has exactly one
    // enforcement point (evaluateBind and PasswordRecord::parse) and a second
    // copy here could only disagree with it. See the header.
    //
    // The empty-address rule is the one exception and it is a safety rule, not
    // a validation one: net/web_policy reads "" as "every interface", so a
    // field emptied by a hand-edit would mean the opposite of the safe default.
    if (out.catPort < 1024 || out.catPort > 65535) {
        out.catPort = defaults.catPort;
    }
    if (out.tciPort < 1024 || out.tciPort > 65535) {
        out.tciPort = defaults.tciPort;
    }
    // The list of computers that may reach the TCI interface beyond this computer: too long for the list's own limit (400) = damaged, so it is dropped and the
    // server, which does not start beyond this computer without a list, says so.
    if (out.tciAllow.size() > 400) { out.tciAllow.clear(); }
    if (out.catAllow.size() > 400) { out.catAllow.clear(); }
    // The audio destination: an emptied or hostile host resets to the loopback default (never to a wider one); a port or a radio out of range, or a
    // packet size that is neither of the two, resets to the default.
    if (out.udpAudioHost.empty() || out.udpAudioHost.size() > 253) { out.udpAudioHost = defaults.udpAudioHost; }
    for (const char c : out.udpAudioHost) {
        if (static_cast<unsigned char>(c) <= 0x20 || static_cast<unsigned char>(c) >= 0x7F) {
            out.udpAudioHost = defaults.udpAudioHost;
            break;
        }
    }
    if (out.udpAudioPort < 1 || out.udpAudioPort > 65535) { out.udpAudioPort = defaults.udpAudioPort; }
    if (out.udpAudioRadio < 1 || out.udpAudioRadio > 8) { out.udpAudioRadio = defaults.udpAudioRadio; }
    if (out.udpAudioPacketFrames != 480 && out.udpAudioPacketFrames != 960) { out.udpAudioPacketFrames = defaults.udpAudioPacketFrames; }
    out.schedule = sched::sanitise(std::move(out.schedule));
    if (out.webPort < 1024 || out.webPort > 65535) {
        out.webPort = defaults.webPort;
    }
    if (out.webBindAddress.empty()) {
        out.webBindAddress = defaults.webBindAddress;
    }
    // THE LISTENER AND HTTPS FIELDS, REPAIRED (engine lane E1): a value out of its range returns to the default, never to an extreme; a thumbprint that is not 40 hex
    // digits is dropped (the program's own certificate is used, which is the safe reading); a listener record is kept verbatim (PasswordRecord::parse is its one enforcement point).
    if (out.webMaxListeners < 1 || out.webMaxListeners > 32) { out.webMaxListeners = defaults.webMaxListeners; }
    if (out.webListenerIdleSeconds < 0 || out.webListenerIdleSeconds > 86400) { out.webListenerIdleSeconds = defaults.webListenerIdleSeconds; }
    if (out.webListenerSessionSeconds < 0 || out.webListenerSessionSeconds > 43200) { out.webListenerSessionSeconds = defaults.webListenerSessionSeconds; }
    {
        std::string t;
        for (const char c : out.webTlsCertThumbprint) { if (c != ' ' && c != ':') { t.push_back(c); } }
        bool hex = t.size() == 40;
        for (const char c : t) { hex = hex && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')); }
        out.webTlsCertThumbprint = hex ? t : std::string();
    }
    if (out.webUsername.empty()) {
        out.webUsername = defaults.webUsername;
    }

    // Tune grants: drop empties and duplicates, then cap. A duplicate would
    // make revoking the permission look like it did not work — the second copy
    // would still be there — and an empty name could never match a plugin, so
    // both are noise a hand-edit or an older build could leave behind.
    //
    // THE STOP LIST GETS THE SAME TREATMENT FROM THE SAME CODE, because it is
    // the same kind of list — module file names the user ticked — and the same
    // failure mode: a duplicate would make Start look like it did nothing,
    // since the second copy would still be stopping the plugin.
    out.pluginTuneAllowed = sanitisePluginNames(out.pluginTuneAllowed);
    // Same shape as the plugin-name lists and the same treatment: empties
    // and duplicates dropped, length capped. A window identity is longer than
    // a plugin name but is bounded by the same reasoning.
    out.closedWindows = sanitisePluginNames(out.closedWindows);
    // The team messages marked Seen (0.99.79): the same empties-and-repeats rule, but its
    // own function, because its cap keeps the newest.
    out.messagesSeen = sanitiseMessagesSeen(out.messagesSeen);
    out.pluginsStopped = sanitisePluginNames(out.pluginsStopped);
    out.pluginRun = sanitisePluginRun(out.pluginRun);
    // And the mute overrides, for the third time from the same function. A
    // duplicate here would be a preference that flipped twice - which is the
    // same as not being there at all, but only if something removes it.
    out.pluginMuteOverride = sanitisePluginNames(out.pluginMuteOverride);
    // The settings grant: the same list of module file names, the same rule.
    out.pluginSettingsAllowed = sanitisePluginNames(out.pluginSettingsAllowed);
    // And the transmit grant, from the same function again: an empty name matches no
    // plugin and a duplicate would make revoking look like it failed - on the one
    // grant where a grant that cannot be taken back matters most.
    out.pluginTransmitAllowed = sanitisePluginNames(out.pluginTransmitAllowed);
    // The plugins' own settings, by the SAME bounds the live API enforces on
    // settings_set, so nothing a hand-edit put in the file can reach a plugin
    // that the plugin could not have written itself.
    out.pluginSettings = sanitisePluginSettings(out.pluginSettings);
    out.pluginSettingsNames = sanitisePluginNameHistory(out.pluginSettingsNames);
    out.userPresets = sanitiseUserPresets(out.userPresets);
    out.pluginRadio = sanitisePluginRadio(out.pluginRadio);
    out.radios = sanitiseSavedRadios(std::move(out.radios));
    out.patchPresets = sanitisePatchPresets(std::move(out.patchPresets), patchPresetPositions);
    out.patchPresetPrevious = sanitisePatchPresetPrevious(std::move(out.patchPresetPrevious));
    out.patchTemplates = sanitisePatchPresets(std::move(out.patchTemplates), patchTemplatePositions);
    out.converters = sanitiseConverters(out.converters);
    out.ppm = sanitisePpmValues(out.ppm);
    out.airspy = sanitiseAirspySettings(out.airspy);
    // And the rebound keys, from the same function for the fourth time. An
    // empty line could name no action, and a line repeated verbatim is one
    // rebind stated twice - both are noise a hand-edit leaves behind, and the
    // cap keeps a hostile file from growing the config without bound.
    out.keyBindings = sanitisePluginNames(out.keyBindings);
    return true;
}

std::string ConfigStore::serialize(const AppConfig& cfg) {
    json j;
    j["schemaVersion"] = cfg.schemaVersion;
    j["sourceKind"] = cfg.sourceKind;
    j["soapyArgs"] = cfg.soapyArgs;
    j["lookForNetworkUsrps"] = cfg.lookForNetworkUsrps;
    j["pluginPressureOfferOff"] = cfg.pluginPressureOfferOff;
    j["radioSetupDontShow"] = cfg.radioSetupDontShow;
    j["nativeArgs"] = cfg.nativeArgs;
    {
        json bias = json::object();
        for (const auto& [radio, on] : cfg.biasTee) { bias[radio] = on; }
        j["biasTee"] = std::move(bias);
    }
    {
        json conv = json::array();
        for (const auto& [radio, s] : cfg.converters) {
            json e;
            e["radio"] = radio;
            e["mode"] = converterModeKey(s.mode);
            e["loHz"] = s.loHz;
            e["inverted"] = s.inverted;
            conv.push_back(std::move(e));
        }
        j["converters"] = std::move(conv);
    }
    j["ppmCorrection"] = cfg.ppmCorrection;
    {
        json ppm = json::object();
        for (const auto& [radio, v] : cfg.ppm) { ppm[radio] = v; }
        j["ppm"] = std::move(ppm);
    }
    {
        json as = json::object();
        for (const auto& [radio, s] : cfg.airspy) {
            as[radio] = {{"mode", s.mode},         {"linearity", s.linearity},
                         {"sensitivity", s.sensitivity}, {"lna", s.lna},
                         {"mixer", s.mixer},       {"vga", s.vga},
                         {"lnaAgc", s.lnaAgc},     {"mixerAgc", s.mixerAgc},
                         {"decimation", s.decimation}};
        }
        j["airspy"] = std::move(as);
    }
    {
        json agc = json::object();
        for (const auto& [radio, on] : cfg.autoGainByRadio) { agc[radio] = on; }
        j["autoGainByRadio"] = std::move(agc);
    }
    {
        // A stage that is not a finite number is not written (JSON has no NaN: it would
        // come back as null and be skipped), and a radio with no stage left is not either.
        json mg = json::object();
        for (const auto& [radio, stages] : cfg.manualGainByRadio) {
            json o = json::object();
            for (const auto& [stage, db] : stages) {
                if (!stage.empty() && std::isfinite(db)) { o[stage] = db; }
            }
            if (!o.empty()) { mg[radio] = std::move(o); }
        }
        j["manualGainByRadio"] = std::move(mg);
    }
    j["plutoUri"] = cfg.plutoUri;
    j["rtlTcpAddr"] = cfg.rtlTcpAddr;
    j["soapyAntenna"] = cfg.soapyAntenna;
    j["iqFilePath"] = cfg.iqFilePath;
    j["soundCard"] = {{"device", cfg.soundCard.device},     {"hostApi", cfg.soundCard.hostApi},
                      {"rateHz", cfg.soundCard.rateHz},     {"format", cfg.soundCard.format},
                      {"channel", cfg.soundCard.channel},   {"swapIq", cfg.soundCard.swapIq},
                      {"centreHz", cfg.soundCard.centreHz}};
    j["centerHz"] = cfg.centerHz;
    j["mode"] = cfg.mode;
    j["bandwidthHz"] = cfg.bandwidthHz;
    if (!cfg.modePassbandHz.empty()) {
        nlohmann::json widths = nlohmann::json::object();
        for (const auto& [mode, hz] : cfg.modePassbandHz) { widths[mode] = hz; }
        j["modePassbandHz"] = std::move(widths);
    }
    j["squelchDb"] = cfg.squelchDb;
    j["squelchAuto"] = cfg.squelchAuto;
    j["volume"] = cfg.volume;
    j["audioBufferMs"] = cfg.audioBufferMs;
    j["audioOutputName"] = cfg.audioOutputName;
    j["audioOutputInterface"] = cfg.audioOutputInterface;
    j["audioBufferAutoMs"] = cfg.audioBufferAutoMs;
    j["dbMin"] = cfg.dbMin;
    j["dbMax"] = cfg.dbMax;
    j["waterfallRangeMode"] = cfg.waterfallRangeMode;
    j["splitRatio"] = cfg.splitRatio;
    j["vfoOffsetHz"] = cfg.vfoOffsetHz;
    j["sampleRateHz"] = cfg.sampleRateHz;
    j["stereoEnabled"] = cfg.stereoEnabled;
    j["deemphasisIndex"] = cfg.deemphasisIndex;
    j["nrEnabled"] = cfg.nrEnabled;
    j["nrStrength"] = cfg.nrStrength;
    j["agcMode"] = cfg.agcMode;
    j["agcFixedGainDb"] = cfg.agcFixedGainDb;
    j["nbEnabled"] = cfg.nbEnabled;
    j["nbThresholdDb"] = cfg.nbThresholdDb;
    j["toneSquelchKind"] = cfg.toneSquelchKind;
    j["toneSquelchHz"] = cfg.toneSquelchHz;
    j["toneSquelchCode"] = cfg.toneSquelchCode;
    j["toneSquelchPolarity"] = cfg.toneSquelchPolarity;
    j["toneRemove"] = cfg.toneRemove;
    j["meterUnits"] = cfg.meterUnits;
    j["nrMethod"] = cfg.nrMethod;
    j["cwPitchHz"] = cfg.cwPitchHz;
    if (cfg.eqDb.size() == 8) { j["eqDb"] = cfg.eqDb; }
    j["audioHighPassHz"] = cfg.audioHighPassHz;
    j["audioLowPassHz"] = cfg.audioLowPassHz;
    j["filterShape"] = cfg.filterShape;
    j["ctun"] = cfg.ctun;
    j["recordAudioFormat"] = cfg.recordAudioFormat;
    j["recordIqFormat"] = cfg.recordIqFormat;
    j["vfoOtherBwHz"] = cfg.vfoOtherBwHz;
    j["vfoOtherMode"] = cfg.vfoOtherMode;
    j["vfoOtherHz"] = cfg.vfoOtherHz;
    j["vfoActive"] = cfg.vfoActive;
    j["stereoPlaceValue"] = cfg.stereoPlaceValue;
    j["stereoPlaceMode"] = cfg.stereoPlaceMode;
    j["cwPeakBoostDb"] = cfg.cwPeakBoostDb;
    j["cwPeakWidthHz"] = cfg.cwPeakWidthHz;
    j["cwPeakOn"] = cfg.cwPeakOn;
    j["afcPullInHz"] = cfg.afcPullInHz;
    j["afcOn"] = cfg.afcOn;
    j["iqCorrect"] = cfg.iqCorrect;
    j["spectrumFrameRateHz"] = cfg.spectrumFrameRateHz;
    j["spectrumWindow"] = cfg.spectrumWindow;
    j["spectrumFftSize"] = cfg.spectrumFftSize;
    j["noiseSquelchOn"] = cfg.noiseSquelchOn;
    j["noiseSquelchThresholdDb"] = cfg.noiseSquelchThresholdDb;
    j["noiseSquelchTailMs"] = cfg.noiseSquelchTailMs;
    writeNotchBank(j, cfg.notchBank);
    j["notchEnabled"] = cfg.notchEnabled;
    j["notchFreqHz"] = cfg.notchFreqHz;
    j["notchQ"] = cfg.notchQ;
    j["autoNotch"] = cfg.autoNotch;
    j["bandPlanOverlay"] = cfg.bandPlanOverlay;
    j["bandPlanFollowMode"] = cfg.bandPlanFollowMode;
    j["patch"] = cfg.patch;
    {
        json presets = json::array();
        for (const PatchPreset& p : cfg.patchPresets) {
            json e;
            e["name"] = p.name;
            e["text"] = p.text;
            presets.push_back(std::move(e));
        }
        j["patchPresets"] = std::move(presets);
    }
    j["patchPresetPrevious"] = cfg.patchPresetPrevious;
    {
        json templates = json::array();
        for (const PatchPreset& p : cfg.patchTemplates) {
            json e;
            e["name"] = p.name;
            e["text"] = p.text;
            templates.push_back(std::move(e));
        }
        j["patchTemplates"] = std::move(templates);
    }
    j["mainView"] = cfg.mainView;
    j["railCollapsed"] = cfg.railCollapsed;
    j["statusCollapsed"] = cfg.statusCollapsed;
    j["displayOpen"] = cfg.displayOpen;
    j["bandPlanSelection"] = cfg.bandPlanSelection;
    j["language"] = cfg.language;
    j["country"] = cfg.country;
    j["bandPlanSize"] = cfg.bandPlanSize;
    j["bandPlanPalette"] = cfg.bandPlanPalette;
    j["tunerDisplayStyle"] = cfg.tunerDisplayStyle;
    j["meterStyleVolume"] = cfg.meterStyleVolume;
    j["meterStyleRate"] = cfg.meterStyleRate;
    j["sourceAdvisoryFolded"] = cfg.sourceAdvisoryFolded;
    j["uiTheme"] = cfg.uiTheme;
    j["counterScale"] = cfg.counterScale;
    j["counterSwitches"] = cfg.counterSwitches;
    j["readingsScale"] = cfg.readingsScale;
    j["interfaceScale"] = cfg.interfaceScale;
    j["mapTrails"] = cfg.mapTrails;
    j["mapTrailAltitudeColours"] = cfg.mapTrailAltitudeColours;
    j["bookmarkMarkers"] = cfg.bookmarkMarkers;
    j["bookmarkStackNames"] = cfg.bookmarkStackNames;
    j["spectrumTraceMode"] = cfg.spectrumTraceMode;
    j["spectrumAverageMs"] = cfg.spectrumAverageMs;
    j["view3d"] = cfg.view3d;
    j["screenLook"] = cfg.screenLook;
    j["simpleMemory"] = cfg.simpleMemory;
    j["pluginMenus"] = cfg.pluginMenus;
    j["uiLook"] = cfg.uiLook;
    j["mapTrailStyle"] = cfg.mapTrailStyle;
    j["aircraftIconPx"] = cfg.aircraftIconPx;
    j["mapTrailWidthPx"] = cfg.mapTrailWidthPx;
    j["mapListOnScreenOnly"] = cfg.mapListOnScreenOnly;
    j["mapListColumns"] = cfg.mapListColumns;
    j["scopeMode"] = cfg.scopeMode;
    j["scopeRangeNm"] = cfg.scopeRangeNm;
    j["demodScopeOpen"] = cfg.demodScopeOpen;
    j["demodScopeSignal"] = cfg.demodScopeSignal;
    j["demodScopeTimebase"] = cfg.demodScopeTimebase;
    j["demodScopeGain"] = cfg.demodScopeGain;
    j["demodScopeAutoGain"] = cfg.demodScopeAutoGain;
    j["demodScopeDisplay"] = cfg.demodScopeDisplay;
    j["transmitOpen"] = cfg.transmitOpen;
    j["transmitMode"] = cfg.transmitMode;
    j["transmitInput"] = cfg.transmitInput;
    j["transmitPowerDb"] = cfg.transmitPowerDb;
    j["transmitSplit"] = cfg.transmitSplit;
    j["transmitSplitHz"] = cfg.transmitSplitHz;
    j["transmitToneHz"] = cfg.transmitToneHz;
    j["transmitMonitor"] = cfg.transmitMonitor;
    j["transmitArgs"] = cfg.transmitArgs;
    // AND NOTHING FOR THE KEY. There is no transmitPtt and no transmitLatched
    // in this object, deliberately - see the note in config.hpp. A saved key
    // would be a radio that came up transmitting.
    j["railBank"] = cfg.railBank;
    j["keyBindings"] = cfg.keyBindings;
    // The legacy single-window rectangle (mapWindowWidth/Height/X/Y) is
    // deliberately NOT written: the map is one page per plugin now, and
    // mapPages below is the rectangle store. The keys are still read (see
    // load) so an older file's rectangle seeds the pages' default placement.
    {
        json pages = json::array();
        for (const AppConfig::MapPage& pg : cfg.mapPages) {
            json e;
            e["plugin"] = pg.plugin;
            e["x"] = pg.x;
            e["y"] = pg.y;
            e["width"] = pg.width;
            e["height"] = pg.height;
            e["open"] = pg.open;
            pages.push_back(std::move(e));
        }
    // THE LEGACY SEED SURVIVES UNTIL IT HAS BEEN SPENT. mapPages replaced the
    // four mapWindow* keys, which are read as the default rectangle for a
    // page with no saved entry and are normally not written back. But
    // migration happens only when a track-capable plugin actually creates a
    // page - and a launch with no such plugin would otherwise save an empty
    // mapPages AND drop the legacy keys, destroying the user's old map
    // rectangle one plugin-less session before it could ever be inherited.
    // So while mapPages is still empty, the legacy keys are written through
    // verbatim; the first real page entry retires them.
    if (cfg.mapPages.empty() && cfg.mapWindowWidth > 0 && cfg.mapWindowHeight > 0) {
        j["mapWindowWidth"] = cfg.mapWindowWidth;
        j["mapWindowHeight"] = cfg.mapWindowHeight;
        j["mapWindowX"] = cfg.mapWindowX;
        j["mapWindowY"] = cfg.mapWindowY;
    }
        j["mapPages"] = std::move(pages);
    }
    j["rxPositionSet"] = cfg.rxPositionSet;
    j["rxLatDeg"] = cfg.rxLatDeg;
    j["rxLonDeg"] = cfg.rxLonDeg;
    j["gpsPort"] = cfg.gpsPort;
    j["gpsBaud"] = cfg.gpsBaud;
    j["pluginCatalogueUrl"] = cfg.pluginCatalogueUrl;
    j["pluginSites"] = cfg.pluginSites;
    j["pluginBrowserOpen"] = cfg.pluginBrowserOpen;
    j["fittedModulesOpen"] = cfg.fittedModulesOpen;
    j["fittedModulesX"] = cfg.fittedModulesX;
    j["fittedModulesY"] = cfg.fittedModulesY;
    j["fittedModulesWidth"] = cfg.fittedModulesWidth;
    j["fittedModulesHeight"] = cfg.fittedModulesHeight;
    j["pluginStoreX"] = cfg.pluginStoreX;
    j["pluginStoreY"] = cfg.pluginStoreY;
    j["pluginStoreWidth"] = cfg.pluginStoreWidth;
    j["pluginStoreHeight"] = cfg.pluginStoreHeight;
    j["pluginLastUpdateCheck"] = cfg.pluginLastUpdateCheck;
    j["pluginTuneAllowed"] = cfg.pluginTuneAllowed;
    j["closedWindows"] = cfg.closedWindows;
    j["pluginsStopped"] = cfg.pluginsStopped;
    {
        json run = json::object();
        for (const auto& [id, word] : cfg.pluginRun) { run[id] = word; }
        j["pluginRun"] = std::move(run);
    }
    j["pluginMuteOverride"] = cfg.pluginMuteOverride;
    j["pluginSettingsAllowed"] = cfg.pluginSettingsAllowed;
    // The grant, and ONLY the grant: the arming window is session-only and has no key.
    j["pluginTransmitAllowed"] = cfg.pluginTransmitAllowed;
    {
        json ps = json::object();
        for (const auto& [plugin, kv] : cfg.pluginSettings) {
            json o = json::object();
            for (const auto& [k, v] : kv) { o[k] = v; }
            ps[plugin] = std::move(o);
        }
        j["pluginSettings"] = std::move(ps);
    }
    {
        json pn = json::object();
        for (const auto& [id, names] : cfg.pluginSettingsNames) { pn[id] = names; }
        j["pluginSettingsNames"] = std::move(pn);
    }
    {
        json presets = json::array();
        for (const UserPreset& p : cfg.userPresets) {
            json e;
            e["plugin"] = p.plugin;
            e["label"] = p.label;
            e["frequencyHz"] = p.frequencyHz;
            e["demodMode"] = p.demodMode;
            e["bandwidthHz"] = p.bandwidthHz;
            presets.push_back(std::move(e));
        }
        j["userPresets"] = std::move(presets);
    }
    // Radios 2 to 8 and each plugin's radio: written ONLY when there are any, so the file of a user with one radio is the file 0.99.104 writes.
    if (const std::map<std::string, int> placed = sanitisePluginRadio(cfg.pluginRadio); !placed.empty()) {
        json pr = json::object();
        for (const auto& [id, radio] : placed) { pr[id] = radio; }
        j["pluginRadio"] = std::move(pr);
    }
    if (!cfg.smeterCal.empty()) {
        json sc = json::object();
        for (const auto& [key, text] : cfg.smeterCal) { sc[key] = text; }
        j["smeterCal"] = std::move(sc);
    }
    if (!cfg.radios.empty()) {
        json radios = json::array();
        for (const SavedRadio& r : sanitiseSavedRadios(cfg.radios)) {
            json e;
            e["number"] = r.number;
            e["sourceKind"] = r.sourceKind;
            e["args"] = r.args;
            e["sampleRateHz"] = r.sampleRateHz;
            e["antenna"] = r.antenna;
            e["toneHz"] = r.toneHz;
            e["centerHz"] = r.centerHz;
            e["mode"] = r.mode;
            e["bandwidthHz"] = r.bandwidthHz;
            e["vfoOffsetHz"] = r.vfoOffsetHz;
            e["squelchDb"] = r.squelchDb;
            e["squelchAuto"] = r.squelchAuto;
            e["volume"] = r.volume;
            e["muted"] = r.muted;
            e["deemphasisIndex"] = r.deemphasisIndex;
            e["stereoEnabled"] = r.stereoEnabled;
            e["nrEnabled"] = r.nrEnabled;
            e["nrStrength"] = r.nrStrength;
            e["agcMode"] = r.agcMode;
            e["agcFixedGainDb"] = r.agcFixedGainDb;
            e["nbEnabled"] = r.nbEnabled;
            e["nbThresholdDb"] = r.nbThresholdDb;
            e["toneSquelchKind"] = r.toneSquelchKind;
            e["toneSquelchHz"] = r.toneSquelchHz;
            e["toneSquelchCode"] = r.toneSquelchCode;
            e["toneSquelchPolarity"] = r.toneSquelchPolarity;
            e["toneRemove"] = r.toneRemove;
            e["meterUnits"] = r.meterUnits;
            e["nrMethod"] = r.nrMethod;
            e["cwPitchHz"] = r.cwPitchHz;
            if (r.eqDb.size() == 8) { e["eqDb"] = r.eqDb; }
            e["audioHighPassHz"] = r.audioHighPassHz;
            e["audioLowPassHz"] = r.audioLowPassHz;
            e["filterShape"] = r.filterShape;
            e["ctun"] = r.ctun;
            e["recordAudioFormat"] = r.recordAudioFormat;
            e["recordIqFormat"] = r.recordIqFormat;
            e["vfoOtherBwHz"] = r.vfoOtherBwHz;
            e["vfoOtherMode"] = r.vfoOtherMode;
            e["vfoOtherHz"] = r.vfoOtherHz;
            e["vfoActive"] = r.vfoActive;
            e["stereoPlaceValue"] = r.stereoPlaceValue;
            e["stereoPlaceMode"] = r.stereoPlaceMode;
            e["cwPeakBoostDb"] = r.cwPeakBoostDb;
            e["cwPeakWidthHz"] = r.cwPeakWidthHz;
            e["cwPeakOn"] = r.cwPeakOn;
            e["afcPullInHz"] = r.afcPullInHz;
            e["afcOn"] = r.afcOn;
            e["iqCorrect"] = r.iqCorrect;
            e["spectrumFrameRateHz"] = r.spectrumFrameRateHz;
            e["spectrumWindow"] = r.spectrumWindow;
            e["spectrumFftSize"] = r.spectrumFftSize;
            e["noiseSquelchOn"] = r.noiseSquelchOn;
            e["noiseSquelchThresholdDb"] = r.noiseSquelchThresholdDb;
            e["noiseSquelchTailMs"] = r.noiseSquelchTailMs;
            writeNotchBank(e, r.notchBank);
            e["notchEnabled"] = r.notchEnabled;
            e["notchFreqHz"] = r.notchFreqHz;
            e["notchQ"] = r.notchQ;
            e["autoNotch"] = r.autoNotch;
            e["audioRoute"] = r.audioRoute;
            e["running"] = r.running;
            radios.push_back(std::move(e));
        }
        j["radios"] = std::move(radios);
    }
    j["webEnabled"] = cfg.webEnabled;
    j["webBindAddress"] = cfg.webBindAddress;
    j["webPort"] = cfg.webPort;
    j["catEnabled"] = cfg.catEnabled;
    j["catBindAll"] = cfg.catBindAll;
    j["catPort"] = cfg.catPort;
    j["catAllow"] = cfg.catAllow;
    j["tciEnabled"] = cfg.tciEnabled;
    j["tciBindAll"] = cfg.tciBindAll;
    j["tciAllow"] = cfg.tciAllow;
    j["tciPort"] = cfg.tciPort;
    j["udpAudioEnabled"] = cfg.udpAudioEnabled;
    j["udpAudioHost"] = cfg.udpAudioHost;
    j["udpAudioPort"] = cfg.udpAudioPort;
    j["udpAudioRadio"] = cfg.udpAudioRadio;
    j["udpAudioPacketFrames"] = cfg.udpAudioPacketFrames;
    // Written only when there is something to write, so the file of a user who never made one is exactly the file it was.
    if (!cfg.schedule.empty()) {
        nlohmann::json arr = nlohmann::json::array();
        for (const sched::Entry& x : sched::sanitise(cfg.schedule)) {
            nlohmann::json e;
            e["id"] = x.id;
            e["name"] = x.name;
            e["radio"] = x.radio;
            e["startUnix"] = x.startUnix;
            e["lengthS"] = x.lengthS;
            e["repeat"] = static_cast<int>(x.repeat);
            e["tune"] = x.tune;
            e["freqHz"] = x.freqHz;
            e["mode"] = x.mode;
            e["bandwidthHz"] = x.bandwidthHz;
            e["recordAudio"] = x.recordAudio;
            e["recordIq"] = x.recordIq;
            e["returnToWhereIWas"] = x.returnToWhereIWas;
            e["enabled"] = x.enabled;
            e["createdUnix"] = x.createdUnix;
            e["lastStartUnix"] = x.lastStartUnix;
            e["lastOutcome"] = static_cast<int>(x.lastOutcome);
            e["missed"] = x.missed;
            arr.push_back(std::move(e));
        }
        j["schedule"] = std::move(arr);
    }
    j["webUsername"] = cfg.webUsername;
    j["webPasswordRecord"] = cfg.webPasswordRecord;
    j["webTlsEnabled"] = cfg.webTlsEnabled;
    j["webTlsCertThumbprint"] = cfg.webTlsCertThumbprint;
    j["webListenersEnabled"] = cfg.webListenersEnabled;
    j["webListenerPasswordRecord"] = cfg.webListenerPasswordRecord;
    j["webMaxListeners"] = cfg.webMaxListeners;
    j["webListenerIdleSeconds"] = cfg.webListenerIdleSeconds;
    j["webListenerSessionSeconds"] = cfg.webListenerSessionSeconds;
    j["webListenersMayTune"] = cfg.webListenersMayTune;
    j["webChatEnabled"] = cfg.webChatEnabled;
    j["updateCheckEnabled"] = cfg.updateCheckEnabled;
    j["updateChannel"] = cfg.updateChannel;
    j["messagesSeen"] = cfg.messagesSeen;
    j["telemetryEnabled"] = cfg.telemetryEnabled;
    j["telemetryChoiceUnread"] = cfg.telemetryChoiceUnread;
    j["telemetryInstallId"] = cfg.telemetryInstallId;
    j["telemetryLaunches"] = cfg.telemetryLaunches;
    j["telemetryCrashes"] = cfg.telemetryCrashes;
    j["telemetryExitsDied"] = cfg.telemetryExitsDied;
    j["telemetryExitsKilled"] = cfg.telemetryExitsKilled;
    j["telemetryExitsEnded"] = cfg.telemetryExitsEnded;
    j["telemetryExitsUnknown"] = cfg.telemetryExitsUnknown;
    j["telemetrySessionStarted"] = cfg.telemetrySessionStarted;
    j["telemetryFirstRun"] = cfg.telemetryFirstRun;
    j["telemetryFirstVersion"] = cfg.telemetryFirstVersion;
    j["telemetryCleanExit"] = cfg.telemetryCleanExit;
    j["telemetryPending"] = cfg.telemetryPending;
    // The tester's own credential - see the field's comment in config.hpp for
    // why it is never logged and always masked on screen. It is written here
    // exactly like any other field because config.json is local to the
    // machine; it is what LEAVES the machine that this file's rules are
    // about, and this line is not that.
    j["testerToken"] = cfg.testerToken;
    j["testerTokenInvalid"] = cfg.testerTokenInvalid;
    j["testerAppToken"] = cfg.testerAppToken;
    j["testerAppTokenName"] = cfg.testerAppTokenName;
    j["testerUsageCurrent"] = cfg.testerUsageCurrent;
    j["testerUsagePending"] = cfg.testerUsagePending;
    j["diagnosticsEnabled"] = cfg.diagnosticsEnabled;
    j["diagnosticsMinidump"] = cfg.diagnosticsMinidump;
    j["crashUploadRecent"] = cfg.crashUploadRecent;
    j["crashUploadWindowStart"] = cfg.crashUploadWindowStart;
    j["crashUploadWindowCount"] = static_cast<std::uint64_t>(cfg.crashUploadWindowCount);
    j["crashUploadBlockedUntil"] = cfg.crashUploadBlockedUntil;
    // error_handler_t::replace, like every dump() in this tree: this text
    // includes user-entered or remote strings, and a byte that is not valid
    // UTF-8 must cost one replacement character, never a throw out of a save
    // path. tests/test_json_dump_policy.cpp holds every site to this.
    return j.dump(4, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
}

namespace {
// The replace of the settings file is tried this many times (see writeFile), the first pause this long, doubling.
constexpr int kReplaceTries = 7;
constexpr std::chrono::milliseconds kReplaceFirstPause{20};
}  // namespace

bool ConfigStore::writeFile(const std::string& path, const std::string& plainText,
                             std::string& error) {
    error.clear();
    // WHEN THIS WRITE WAS ASKED FOR (core/write_fence.hpp): a save the disk made wait may not land on what has replaced the file since.
    const std::uint64_t asked = writefence::thisWrite();
    const auto shutOut = [&error]() {
        diagLogf("config: a late save was not made - the file has been replaced by a newer write since the save was asked for");
        error = "config: this save was left behind, and a newer write has replaced the file since";
        return false;
    };
    // THE SECRETS LEAVE THE TEXT (core/secret_vault.hpp): they go to the per-user protected store beside the file; when the store refuses, the
    // value stays in the file (nothing is lost) and the refusal is reported.
    std::string text;
    {
        std::string why;
        bool kept = false;
        {   // (the protected store is a file of the settings file's own: the same fence)
            const writefence::Landing landing(fs::path(path), asked);
            if (!landing.allowed()) { return shutOut(); }
            text = vault::splitForWrite(path, plainText, why, kept);
        }
        if (kept) { diagWarnf("settings: the protected store could not take a secret (%s): it stays in the settings file", why.c_str());
            health::noteRecovered(health::Recovered::CfgSave); }
    }
    const fs::path target(path);

    std::error_code ec;
    const fs::path parent = target.parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent, ec);
        // create_directories is a no-op without error on an existing
        // directory, but reports one if a FILE squats on the path.
        if (ec || !fs::is_directory(parent)) {
            error = "config: cannot create directory \"" + parent.string() +
                    "\": " + (ec ? ec.message() : "path exists and is not a directory");
            return false;
        }
    }

    // ATOMIC WRITE. The temp file lives in the target's own directory so the
    // final rename is a same-volume move — cross-volume "renames" degrade to
    // copy+delete, which is exactly the partial-write window this exists to
    // close. The pid suffix keeps parallel test suites from colliding. It is
    // NOT a thread id: gui::ConfigWriter runs this on a worker thread, but
    // that worker is the only writer of this process's temp file at a time
    // (requests are coalesced, never raced - see the file header there), so
    // the process-wide pid is still the right scope for "don't collide with
    // another cascade.exe", which is what this suffix has always been for.
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    fs::path tmp = target;
    tmp += "." + std::to_string(pid) + ".tmp";

    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            error = "config: cannot create temp file \"" + tmp.string() + "\"";
            return false;
        }
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        f.flush();
        writeFaultPoint("config", f);  // test seam: a write that fails part way
        if (!f) {
            f.close();
            fs::remove(tmp, ec);  // best effort; the write already failed
            error = "config: write to temp file \"" + tmp.string() + "\" failed";
            return false;
        }
    }

    // THE DATED COPY (docs/engine-stage4.md 6.48). Before the file is replaced, the version a user had is kept beside it as
    // "<file>.<YYYYMMDD-HHMMSS>.bak", and only the newest kBackupsKept such copies stay: a tester whose lists came back empty
    // after a run (the 2026-11-03 shrink from 8,228 to 5,770 bytes) can put the last good one back by hand. Best effort, like
    // the temp file's removal: a copy that cannot be made never refuses the save, and an unchanged text makes no copy at all
    // (the engine writes the whole document on every change, most of them a moving counter). Never for a file that is not
    // there yet, and never more than one copy a second - a second save within the second overwrites the same name.
    std::string replaced;   // the text this write replaces ("" when there was none, or it is the same text)
    const std::string backup = backupBeforeReplace(target, text, replaced);
    if (const SaveStepHook hook = gSaveStepHook.load(); hook != nullptr) { hook(path); }

    // THE LIVE NAME IS NEVER EMPTY: one rename replaces the old file with the new one. (Up to 0.99.117 the old file was first RENAMED to the dated
    // copy, so between the two renames there was no settings file at all, and a run that ended there started fresh next time.)
    //
    // A REFUSED REPLACE IS TRIED AGAIN (0.99.118, 13 reports of "the settings could not be saved" at uptime 0-25 s): on Windows the rename fails with
    // access denied or a sharing violation while anything has the file open without delete sharing - a reader, a scanner, a sync client, a second copy of
    // the program. Those holds last milliseconds, so the rename is tried up to kReplaceTries times, the pauses doubling from 20 ms (about 1.3 s at the most;
    // the callers are a worker thread, the quit and the start-up, and the old file is untouched throughout). The fence's landing is held for ONE try, never
    // across a pause, so a newer write is not kept waiting behind the sleeps. The error names the system's code (a number), which says which kind of hold it was.
    for (int attempt = 0;; ++attempt) {
        {
            const writefence::Landing landing(target, asked);   // held across the rename: a newer write waits for it, or it is never made
            if (!landing.allowed()) {
                std::error_code ignored;
                fs::remove(tmp, ignored);
                if (!backup.empty()) { fs::remove(backup, ignored); }
                return shutOut();
            }
            ec.clear();
            replaceFile(tmp, target, ec);   // (core/file_read.hpp: a rename that a reader holding the file open with delete sharing does not refuse)
        }
        if (!ec || attempt >= kReplaceTries - 1 || !replaceMayClear(ec)) { break; }
        std::this_thread::sleep_for(kReplaceFirstPause * (1 << attempt));
    }
    if (ec) {
        // Target locked, permission lost, etc. The old config is untouched —
        // that is the whole point — but the temp must not accumulate, and a
        // dated copy of a file that was not replaced is not kept.
        std::error_code ignored;
        fs::remove(tmp, ignored);
        if (!backup.empty()) { fs::remove(backup, ignored); }
        error = "config: atomic replace of \"" + path + "\" failed (code " + std::to_string(ec.value()) + "): " + ec.message();
        return false;
    }
    if (!backup.empty()) { pruneBackups(path, backup); }
    if (!replaced.empty()) { switchOffInBackups(path, replaced, text); }
    return true;
}

std::string ConfigStore::backupName(const std::string& path, std::time_t when) {
    char stamp[32];
    std::tm t{};
#ifdef _WIN32
    localtime_s(&t, &when);
#else
    localtime_r(&when, &t);
#endif
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &t);
    return path + "." + stamp + ".bak";
}

std::vector<std::string> ConfigStore::backupsOf(const std::string& path) {
    std::vector<std::string> out;
    const fs::path target(path);
    const std::string stem = target.filename().string() + ".";
    std::error_code ec;
    const fs::path dir = target.parent_path().empty() ? fs::path(".") : target.parent_path();
    // NEVER THROWS (review core-1 finding 6): it is called at the top of start-up, from load() and from the consent merge's worker. The walk steps with an
    // error code, and one entry whose name cannot be read as text (a lone surrogate in a Windows file name makes path::string() throw) is skipped, not the folder.
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        try {
            const std::string name = it->path().filename().string();
            // "<file>.<15-char stamp>.bak": the stamp is digits and one dash, so a user's own "config.json.old.bak" is not ours
            if (name.size() != stem.size() + 15 + 4 || name.rfind(stem, 0) != 0 || name.compare(name.size() - 4, 4, ".bak") != 0) { continue; }
            bool stampOk = true;
            for (std::size_t i = stem.size(); i < stem.size() + 15; ++i) {
                const char c = name[i];
                if (!(std::isdigit(static_cast<unsigned char>(c)) || (i == stem.size() + 8 && c == '-'))) { stampOk = false; }
            }
            if (stampOk) { out.push_back(it->path().string()); }
        } catch (...) {
            continue;
        }
    }
    std::sort(out.begin(), out.end());   // the stamp sorts oldest first
    return out;
}

std::string ConfigStore::backupBeforeReplace(const fs::path& target, const std::string& newText, std::string& oldText) {
    oldText.clear();
    std::error_code ec;
    if (!fs::is_regular_file(target, ec)) { return std::string(); }
    {
        std::ifstream old(target, std::ios::binary);
        if (!old) { return std::string(); }
        std::string had((std::istreambuf_iterator<char>(old)), std::istreambuf_iterator<char>());
        if (had == newText) { return std::string(); }
        oldText = std::move(had);
    }
    // A COPY, NOT A RENAME (0.99.118): the live file stays under its name until the one rename that replaces it. The copy is made under a part
    // name and renamed, so there is never a half-written one.
    std::string copy = backupName(target.string(), std::time(nullptr));
    // THE NAMES CARRY LOCAL TIME AND ARE WHAT ORDERS THE COPIES (review core-1 finding 4): after the clock or the time zone moved back, a copy named from "now"
    // would sort older than copies that already exist - pruned first, and passed over by a recovery that wants the newest. A copy made now is never named
    // earlier than the newest one there is: it takes the second after it.
    try {
        const std::vector<std::string> have = backupsOf(target.string());
        if (!have.empty() && have.back() > copy) {
            const std::string& newest = have.back();
            const std::string stem = newest.substr(0, newest.size() - 4 - 15);
            std::tm t{};
            const std::string s = newest.substr(newest.size() - 4 - 15, 15);   // "YYYYMMDD-HHMMSS"
            t.tm_year = std::atoi(s.substr(0, 4).c_str()) - 1900;
            t.tm_mon = std::atoi(s.substr(4, 2).c_str()) - 1;
            t.tm_mday = std::atoi(s.substr(6, 2).c_str());
            t.tm_hour = std::atoi(s.substr(9, 2).c_str());
            t.tm_min = std::atoi(s.substr(11, 2).c_str());
            t.tm_sec = std::atoi(s.substr(13, 2).c_str());
            // plain calendar arithmetic on the digits (as if they were UTC): no zone is consulted, so no zone change can reorder them
#ifdef _WIN32
            std::time_t next = _mkgmtime(&t) + 1;
            std::tm u{};
            gmtime_s(&u, &next);
#else
            std::time_t next = timegm(&t) + 1;
            std::tm u{};
            gmtime_r(&next, &u);
#endif
            char stamp[32];
            std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &u);
            copy = stem + stamp + ".bak";
        }
    } catch (...) {}
    if (!copyWhole(target, fs::path(copy), ec)) { return std::string(); }
    return copy;
}

void ConfigStore::pruneBackups(const std::string& path, const std::string& justMade) {
    std::error_code ec;
    std::vector<std::string> have = backupsOf(path);
    while (have.size() > kBackupsKept) {
        if (have.front() == justMade) { break; }   // never the one just made
        fs::remove(have.front(), ec);
        have.erase(have.begin());
    }
}

// A DATED COPY NEVER SAYS A DATA SWITCH IS ON AFTER THE LIVE FILE WAS SAVED WITH IT OFF. A copy can stand in for a missing file (load()), and the
// newest one is the file as it was BEFORE the last change - which, after a switch-off, says "on". OFF SENDS NOTHING, so when a save turns a switch
// off, every copy is turned off with it (the Usage switch takes the identifier and what waits under it, as the click itself does). Everything else
// in a copy stays as it was.
void ConfigStore::switchOffInBackups(const std::string& path, const std::string& oldText, const std::string& newText) {
    const json before = json::parse(oldText, nullptr, false);
    const json after = json::parse(newText, nullptr, false);
    if (!before.is_object() || !after.is_object()) { return; }
    auto isFalse = [](const json& j, const char* k) {
        const auto it = j.find(k);
        return it != j.end() && it->is_boolean() && !it->get<bool>();
    };
    std::vector<const char*> off;
    for (const char* k : {"telemetryEnabled", "diagnosticsEnabled", "updateCheckEnabled"}) {
        if (isFalse(after, k) && !isFalse(before, k)) { off.push_back(k); }
    }
    if (off.empty()) { return; }
    for (const std::string& copy : backupsOf(path)) {
        std::string text;
        if (readTextFile(copy, text) != ReadResult::Ok) { continue; }
        json j = json::parse(text, nullptr, false);
        if (!j.is_object()) { continue; }
        bool changed = false;
        for (const char* k : off) {
            if (isFalse(j, k)) { continue; }
            j[k] = false;
            changed = true;
            if (std::string(k) == "telemetryEnabled") {
                for (const char* held : {"telemetryInstallId", "telemetryPending", "testerUsageCurrent", "testerUsagePending"}) {
                    if (j.contains(held)) { j[held] = ""; }
                }
            }
        }
        if (!changed) { continue; }
        std::error_code ec;
        fs::path part(copy);
        part += "." + std::to_string(ownPid()) + ".tmp";
        bool written = false;
        {
            std::ofstream f(part, std::ios::binary | std::ios::trunc);
            f << j.dump(4, ' ', false, json::error_handler_t::replace) << "\n";
            f.flush();
            written = static_cast<bool>(f);
        }
        if (written) { fs::rename(part, copy, ec); }
        if (!written || ec) {
            // A copy that cannot be rewritten must not stay as a way to switch the reporting back on: it is removed.
            std::error_code ignored;
            fs::remove(part, ignored);
            fs::remove(copy, ignored);
        }
    }
}

bool ConfigStore::save(const std::string& path, const AppConfig& cfg, std::string& error) {
    // UNCHANGED BEHAVIOUR, SPLIT IN TWO. Every existing caller of save() -
    // this file's own tests among them - gets exactly the bytes and the
    // atomicity it always got; the split exists so gui::ConfigWriter can call
    // the two halves from different threads (see the header comment on both
    // functions above).
    return writeFile(path, serialize(cfg), error);
}

AppConfig startupState(AppConfig cfg) {
    // WHETHER goes; WHERE stays. See the declaration for why - and for why
    // mainView, the one face-of-the-window setting, is not touched here.
    cfg.scopeMode = false;
    cfg.demodScopeOpen = false;
    cfg.transmitOpen = false;
    cfg.pluginBrowserOpen = false;
    cfg.fittedModulesOpen = false;
    for (AppConfig::MapPage& page : cfg.mapPages) { page.open = false; }
    return cfg;
}

}  // namespace cascade::core
