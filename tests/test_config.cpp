// Tests for core/config.hpp / config.cpp (ConfigStore).
//
// Every fixture file is synthesized in-test under one pid-suffixed directory
// in the OS temp directory (fs::temp_directory_path(), the same base every
// other fixture-writing test in this suite uses - test_image_write.cpp,
// test_web_server.cpp, test_soapy_enum_proc.cpp among them) and the whole
// directory is removed on success, left behind on failure for autopsy.
//
// THIS WAS PREVIOUSLY A BARE RELATIVE NAME IN THE CWD ("cfg_test_<pid>"), on
// the documented assumption that ctest always runs each test from
// build-<slug>/tests. That assumption does not hold for every way this binary
// gets invoked - a direct run from the repository root among them - and each
// one leaves a stray cfg_test_<pid>/ directory behind in whatever the caller's
// working directory was; twelve such directories were found sitting in the
// repository root on a Windows checkout (Linux port, 2026-09-15). Temp is
// correct regardless of cwd, which is what the rest of this suite already
// relies on for exactly this reason.
//
// Reference checking: roundtrip equality is asserted field by field against
// the exact values written, never against re-serialized output. Float/double
// exactness through JSON is legitimate here: nlohmann emits round-trippable
// shortest representations, and float -> double -> text -> double -> float
// is lossless for values that started as floats.
//
// The atomicity tests are Windows-specific by nature (POSIX rename happily
// replaces an open file): the target is held open WITHOUT FILE_SHARE_DELETE,
// which blocks the rename step while still permitting a plain write — so an
// implementation that "saves" by writing the target directly would succeed
// and clobber the file, turning both assertions red. A second variant locks
// with share mode 0 (fully exclusive) to match the contract wording.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/config.hpp"
#include "core/consent_file.hpp"
#include "core/file_read.hpp"
#include "core/smeter_cal.hpp"

#include <limits>  // the manual gain memory's non-finite stages

#include "core/plugin_repo.hpp"  // defaultIndexUrl(), the default catalogue URL
// kSerialBaudRates and kMaxSerialPortNameChars: the GPS port block asserts
// against the port layer's own list and limit, so a change there is a change
// this test sees rather than a number it transcribed.
#include "core/serial_port.hpp"
// For the one block that asks whether a CONFIG file can become a CONTROL
// request - the two vocabularies now share the word `transmitPtt`.
#include "net/web_control.hpp"
// mapGeometryOnScreen(): the SECOND half of validating a saved map window.
// ConfigStore decides whether the numbers are sane; this decides whether the
// rectangle they describe still exists on this machine, and the two only make
// sense read together — so the cases live in one file. Pulls in no GLFW or
// ImGui; see the note at the top of app_window.hpp.
#include "gui/app_window.hpp"
// rememberedSourceAfterFailedOpen()/sourceToSave(): the two pure decisions
// AppWindow makes about WHICH source the file names, exercised here against
// the real store because the defect they fix is only visible as a config that
// came back without the radio in it.
#include "core/tune_control.hpp"
// The interface theme's vocabulary: the config mirrors gui::theme's six preset
// names rather than including it (core must not depend on gui), and the theme
// block below holds the two sides to the same list.
#include "gui/theme.hpp"
// The keyboard table. AppConfig::keyBindings is only a list of strings; what a
// line MEANS lives here, and the round trip that matters to a user is
// "table -> lines -> file -> lines -> table", which needs both halves.
#include "gui/key_bindings.hpp"
#include "gui/meter_styles_math.hpp"
// The demod scope's ladders. The config carries three indices into them, and
// the checks below name the ladder lengths rather than the numbers they
// currently happen to be - an extra time base or gain step must not silently
// make this file assert against the wrong end of its own array.
#include "gui/demod_scope.hpp"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <chrono>
#include <string>
#include <thread>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#define TEST_GETPID _getpid
#else
#include <unistd.h>
#define TEST_GETPID getpid
#endif

#include "config_compare.hpp"
#include "test_check.hpp"

using cascade::core::AppConfig;
using cascade::core::ConfigStore;
namespace fs = std::filesystem;

namespace {

std::string g_root;  // per-process fixture directory, set in main()

std::string p(const char* rel) { return g_root + "/" + rel; }

bool writeText(const std::string& path, const std::string& text) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(f);
}

std::string readAll(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f),
                       std::istreambuf_iterator<char>());
}

// Deliberately out-of-range / nonsensical prefill: proves load() assigns
// every field even on the failure paths instead of leaving stale state.
AppConfig junkConfig() {
    AppConfig c;
    c.schemaVersion = -7;
    c.sourceKind = "garbage";
    c.soapyArgs = "garbage";
    c.nativeArgs = "garbage";
    // A bias tee memory the file never mentioned must not survive a load.
    c.biasTee["garbage|serial=1"] = true;
    // An auto gain memory the file never mentioned must not survive a load.
    c.autoGainByRadio["garbage|serial=1"] = true;
    // A manual gain memory the file never mentioned must not survive a load.
    c.manualGainByRadio["garbage|serial=1"] = {{"GARBAGE", 99.0}};
    // A converter the file never mentioned must not survive a load.
    c.converters["garbage"] = {cascade::core::ConverterMode::Up, 99.0e6, true};
    // A crystal correction the file never mentioned must not survive a load.
    c.ppmCorrection = true;
    c.ppm["garbage|serial=1"] = 5.0;
    // Junk that is NOT empty, because empty is what the loader substitutes
    // its default for - a load that forgot this field entirely would leave
    // the caller's value here and pass a test that used "".
    c.plutoUri = "garbage";
    c.rtlTcpAddr = "garbage";
    c.iqFilePath = "garbage";
    c.centerHz = -1.0;
    c.mode = "garbage";
    c.bandwidthHz = -2.0;
    c.squelchDb = 999.0f;
    c.squelchAuto = true;  // AUTOMATIC squelch (0.99.74): away from its default (off)
    c.volume = 42.0f;
    c.audioBufferMs = 777;   // not one of the four buffers: a load that forgets the field keeps it
    c.audioBufferAutoMs = 777;  // likewise for the depth AUTOMATIC remembered
    c.dbMin = 5.0f;
    c.dbMax = -5.0f;
    c.waterfallRangeMode = "garbage";   // neither spelling: a load that forgets the field keeps it
    c.splitRatio = 77.0f;
    c.vfoOffsetHz = 1e18;
    c.sampleRateHz = -3.0;
    // P7 fields, every one set AWAY from its default (and out of range where
    // the field has one) so a load path that forgets to assign it is caught.
    c.stereoEnabled = false;
    c.deemphasisIndex = 99;
    c.nrEnabled = true;
    c.nrStrength = -4.0f;
    c.agcMode = 9;              // AGC choice and noise blanker: out of range, every one
    c.agcFixedGainDb = -99.0f;
    c.nbEnabled = true;
    c.nbThresholdDb = 99.0f;
    c.notchEnabled = true;
    c.notchFreqHz = -1.0;
    c.notchQ = 1e9;
    c.autoNotch = true;
    c.bandPlanOverlay = false;
    c.bandPlanFollowMode = false;
    // Both a closed three-way choice, away from their "small"/"classic"
    // defaults and NOT the value the round-trip fixture below picks either,
    // so a load path that forgot either field is caught here rather than by
    // the two of them happening to already agree.
    c.bandPlanSize = "large";
    c.bandPlanPalette = "vivid";
    // Not a style name the painter knows, so a load path that forgets the
    // assignment leaves this junk in place instead of the default face.
    c.tunerDisplayStyle = "bogus";
    // Each bench meter's own style: neither a name the painter knows, so a
    // load path that forgets either assignment leaves this junk in place
    // instead of the default face - the tunerDisplayStyle rule, twice.
    c.meterStyleVolume = "bogus";
    c.meterStyleRate = "bogus";
    // The theme and the counter's own settings: a name no preset has, a scale
    // and a readings size out of range, and the switches away from their
    // default - so a load path that forgets any of them leaves junk behind.
    c.uiTheme = "bogus";
    c.counterScale = 99;
    c.counterSwitches = false;
    c.readingsScale = -5.0f;
    // Not "auto" and not one of the six offered steps: a load path that
    // forgets to sanitize this leaves junk behind, the same rule as uiTheme
    // and tunerDisplayStyle above.
    c.interfaceScale = "bogus";
    // Language and country: away from "auto" and "" (not chosen), and not
    // the round-trip fixture's values either, so a load path that forgot
    // either field leaves this junk behind and fails.
    c.language = "garbage";
    c.country = "ZZ";
    // Both trail switches default ON, so false is the away-from-default value
    // a load path that forgets to assign them would have to overwrite.
    c.mapTrails = false;
    c.mapTrailAltitudeColours = false;
    // The map list's "On screen only" switch defaults OFF (0.99.74), so true
    // is the away-from-default value here.
    c.mapListOnScreenOnly = true;
    // The map list's columns default to "" (0.99.118): a chosen layout is the
    // away-from-default value.
    c.mapListColumns = "altitude,callsign,id,speed,-course,-distance,-bearing,-seen,-note";
    // Both bookmark spectrum switches default ON too, the same away-from-
    // default rule.
    c.bookmarkMarkers = false;
    c.bookmarkStackNames = false;
    c.spectrumTraceMode = "peak";
    c.spectrumAverageMs = 250;
    // The 3D views' remembered view and camera (docs 6.64): a text, away from its empty default.
    c.view3d = "waterfall:on=1,az=-30.00,el=50.00,zoom=2.00,o0=2";
    // The Slint window's remembered spectrum and waterfall choices: a text, away from its empty default.
    c.screenLook = "trace=2;map=11;speed=3;stamps=1;shape=2;peaks=2;step=25000;zoom=band:40 m Amateur";
    c.simpleMemory = "recent=adsb-decoder,dab;started=dab:0:0;radio=98400000,98200000,180000,2";
    c.modePassbandHz = {{"NFM", 82650.0}, {"RAW", 180000.0}};
    // Away from its default AND out of range, the same rule every other
    // clamped field here follows.
    c.mapTrailStyle = 99;
    // Out of range both ways from the default of 32.
    c.aircraftIconPx = 999;
    c.mapTrailWidthPx = 999;
    // The radar scope, both fields away from their defaults and the range off
    // the ladder entirely: a load path that forgets either assignment would
    // leave the mode on and the renderer holding a scale it has no rings for.
    c.scopeMode = true;
    c.scopeRangeNm = 12345;
    // The demod scope, the same way: open when it must not be, and all three
    // ladder indices off the end of the constant arrays they index. A load
    // path that forgot any of these three clamps would not be storing a wrong
    // setting - it would be handing the face an index that reads past the end
    // of kScopeTimebaseMs or kScopeGainPerDiv.
    c.demodScopeOpen = true;
    c.demodScopeSignal = 4242;
    c.demodScopeTimebase = -7;
    c.demodScopeGain = 9999;
    c.demodScopeAutoGain = false;
    c.demodScopeDisplay = 99;  // off the end of ScopeDisplay
    // The transmitter, away from every default - and the two indices off the
    // end of the tables they index, because one of them chooses between a
    // test tone and a live microphone.
    c.transmitOpen = true;
    c.transmitMode = 3;
    c.transmitInput = 0;
    c.transmitPowerDb = -33.25;
    c.transmitSplit = true;
    c.transmitSplitHz = 432.1e6;
    c.transmitToneHz = 1500.0;
    c.transmitMonitor = true;
    c.transmitArgs = "uri=ip:10.0.0.9";
    // The rail's bank, off its default of 0 for the same reason.
    c.railBank = 3;
    // The main view (0.99.40), not one of the two names the loader accepts,
    // so a load path that forgets it leaves junk rather than the default.
    c.mainView = "garbage";
    // The Display section open (0.99.74): away from its folded default, so a
    // load path that forgets the field leaves it open rather than folded.
    c.displayOpen = true;
    // Map geometry, away from the "nothing saved" default and out of range, so
    // a load path that forgets to assign it is caught.
    c.mapWindowWidth = -5;
    c.mapWindowHeight = 999999;
    c.mapWindowX = -999999;
    c.mapWindowY = 999999;
    // A map page that must never survive a load: a config that does not
    // mention pages has none, and a leftover here would restore a window
    // rectangle nobody saved.
    c.mapPages = {{"junk-page", -5, 999999, -5, 999999, true}};
    // A receiver position that must never survive a load: a config that does
    // not mention one has none, and a leftover here would put every distance
    // and bearing on the map - and the whole coverage overlay - at a place the
    // user never set.
    c.rxPositionSet = true;
    c.rxLatDeg = 999.0;
    c.rxLonDeg = -999.0;
    // A GPS port that must never survive a load: a config that names no port
    // has none chosen, and a leftover here would open somebody's hardware on
    // the first press of the key. The baud is off the list for the same
    // reason every other clamped field is out of range.
    c.gpsPort = "junk-port";
    c.gpsBaud = 1200;
    // P9 fields, both away from their defaults (and the URL empty-adjacent
    // junk, so a load path that forgets to assign it is caught).
    c.pluginCatalogueUrl = "garbage";
    // A plugin site that must never survive a load: a config that names none has
    // none, and a leftover here would have the store read - and offer the plugins
    // of - an address the user never added (0.99.74).
    c.pluginSites = {"junk-site"};
    c.pluginBrowserOpen = true;
    // The fitted modules window: open, and with a rectangle that is away from
    // the "nothing saved" default AND out of range, so a load path that
    // forgets to assign any of the five is caught here rather than by a window
    // that reopens somewhere nobody put it.
    c.fittedModulesOpen = true;
    c.fittedModulesX = -999999;
    c.fittedModulesY = 999999;
    c.fittedModulesWidth = -5;
    c.fittedModulesHeight = 999999;
    // The plugin store window's rectangle (0.99.72), under the same rule: away
    // from "nothing saved" and out of range, so a load path that forgets one
    // of the four is caught here.
    c.pluginStoreX = -999999;
    c.pluginStoreY = 999999;
    c.pluginStoreWidth = -5;
    c.pluginStoreHeight = 999999;
    // P10: away from its default AND out of range, so a load path that forgets
    // to assign it is caught by the same rule as every other field.
    c.pluginLastUpdateCheck = -999;
    // A grant that must never survive a load: a config that does not mention
    // tune permission has granted none, and a leftover here would mean a
    // plugin could move the receiver on the strength of stale memory.
    c.pluginTuneAllowed = {"junk-grant"};
    // And the transmit grant (0.99.74): a config that does not mention it has granted none, and a
    // leftover here would let a plugin key the radio on the strength of stale memory.
    c.pluginTransmitAllowed = {"junk-tx-grant"};
    // A stop that must never survive a load either: a config that does not
    // mention stopped plugins has stopped none, and a leftover here would
    // silence a decoder the user never switched off.
    c.pluginsStopped = {"junk-stop.dll"};
    // And a run state: a config that says nothing about how plugins run has set none (every plugin
    // AUTO), and a leftover here would pin or stop a plugin the user never touched (0.99.73).
    c.pluginRun = {{"junk-run", "stopped"}};
    // A closed window that must not survive either: a config that says
    // nothing about closed windows has closed none, and a leftover here would
    // hide a panel the user never shut.
    c.closedWindows = {"Junk###panel_Junk"};
    // And an override that must not survive either: a config that says nothing
    // about mute overrides has none, so every plugin's mute follows the rule
    // its capabilities imply. A leftover here would silence a decoder whose
    // author never asked for it, or un-silence one whose user did.
    c.pluginMuteOverride = {"junk-mute.dll"};
    // And a rebound key that must not survive either: a config that says
    // nothing about key bindings has rebound none, so every action keeps its
    // shipped chord. A leftover here would move a key the user never touched.
    c.keyBindings = {"mute=Ctrl+Junk"};
    // And a message marked Seen that must not survive either (0.99.79): a config that says
    // nothing about team messages has seen none, and a leftover here would hide a message
    // from someone who never pressed Seen on it.
    c.messagesSeen = {"junkmsg"};
    c.telemetryChoiceUnread = true;   // a leftover would call a person's choice unread
    // P11 web server: every field away from its default, and the two that
    // matter set to the DANGEROUS value — web access on, bound to every
    // interface — so any load path that forgets to assign them is caught by a
    // test rather than by a receiver that quietly answered the network.
    c.webEnabled = true;
    c.webBindAddress = "0.0.0.0";
    c.webPort = 1;
    c.webUsername = "garbage";
    c.webPasswordRecord = "garbage";
    return c;
}

// Field-by-field equality with one CHECK each, so a mismatch names the field.
void checkEqual(const AppConfig& a, const AppConfig& b) {
    CHECK(a.schemaVersion == b.schemaVersion);
    CHECK(a.telemetryChoiceUnread == b.telemetryChoiceUnread);
    // A patch is a multi-line document carried as one string; it has to
    // be compared here or the round-trip test would not cover it at all.
    CHECK(a.patch == b.patch);
    CHECK(a.mainView == b.mainView);
    CHECK(a.displayOpen == b.displayOpen);
    CHECK(a.sourceKind == b.sourceKind);
    CHECK(a.soapyArgs == b.soapyArgs);
    CHECK(a.nativeArgs == b.nativeArgs);
    CHECK(a.biasTee == b.biasTee);
    CHECK(a.autoGainByRadio == b.autoGainByRadio);
    CHECK(a.manualGainByRadio == b.manualGainByRadio);
    CHECK(a.converters == b.converters);
    CHECK(a.ppmCorrection == b.ppmCorrection);
    CHECK(a.ppm == b.ppm);
    CHECK(a.airspy == b.airspy);
    CHECK(a.plutoUri == b.plutoUri);
    CHECK(a.rtlTcpAddr == b.rtlTcpAddr);
    CHECK(a.iqFilePath == b.iqFilePath);
    CHECK(a.centerHz == b.centerHz);
    CHECK(a.mode == b.mode);
    CHECK(a.bandwidthHz == b.bandwidthHz);
    CHECK(a.squelchDb == b.squelchDb);
    CHECK(a.squelchAuto == b.squelchAuto);
    CHECK(a.volume == b.volume);
    CHECK(a.audioBufferMs == b.audioBufferMs);
    CHECK(a.audioBufferAutoMs == b.audioBufferAutoMs);
    CHECK(a.dbMin == b.dbMin);
    CHECK(a.dbMax == b.dbMax);
    CHECK(a.waterfallRangeMode == b.waterfallRangeMode);
    CHECK(a.splitRatio == b.splitRatio);
    CHECK(a.vfoOffsetHz == b.vfoOffsetHz);
    CHECK(a.sampleRateHz == b.sampleRateHz);
    CHECK(a.stereoEnabled == b.stereoEnabled);
    CHECK(a.deemphasisIndex == b.deemphasisIndex);
    CHECK(a.nrEnabled == b.nrEnabled);
    CHECK(a.nrStrength == b.nrStrength);
    CHECK(a.agcMode == b.agcMode);
    CHECK(a.agcFixedGainDb == b.agcFixedGainDb);
    CHECK(a.nbEnabled == b.nbEnabled);
    CHECK(a.nbThresholdDb == b.nbThresholdDb);
    CHECK(a.toneSquelchKind == b.toneSquelchKind);
    CHECK(a.toneSquelchHz == b.toneSquelchHz);
    CHECK(a.toneSquelchCode == b.toneSquelchCode);
    CHECK(a.toneSquelchPolarity == b.toneSquelchPolarity);
    CHECK(a.toneRemove == b.toneRemove);
    CHECK(a.meterUnits == b.meterUnits);
    CHECK(a.nrMethod == b.nrMethod);
    CHECK(a.cwPitchHz == b.cwPitchHz);
    CHECK(a.eqDb == b.eqDb && a.audioHighPassHz == b.audioHighPassHz && a.audioLowPassHz == b.audioLowPassHz);
    CHECK(a.noiseSquelchOn == b.noiseSquelchOn && a.noiseSquelchThresholdDb == b.noiseSquelchThresholdDb && a.noiseSquelchTailMs == b.noiseSquelchTailMs);
    CHECK(a.filterShape == b.filterShape);
    CHECK(a.ctun == b.ctun);
    CHECK(a.recordIqFormat == b.recordIqFormat && a.recordAudioFormat == b.recordAudioFormat);
    CHECK(a.vfoActive == b.vfoActive && a.vfoOtherHz == b.vfoOtherHz && a.vfoOtherMode == b.vfoOtherMode && a.vfoOtherBwHz == b.vfoOtherBwHz);
    CHECK(a.stereoPlaceMode == b.stereoPlaceMode && a.stereoPlaceValue == b.stereoPlaceValue);
    CHECK(a.cwPeakOn == b.cwPeakOn && a.cwPeakWidthHz == b.cwPeakWidthHz && a.cwPeakBoostDb == b.cwPeakBoostDb);
    CHECK(a.afcOn == b.afcOn && a.afcPullInHz == b.afcPullInHz);
    CHECK(a.iqCorrect == b.iqCorrect);
    CHECK(a.spectrumFftSize == b.spectrumFftSize && a.spectrumWindow == b.spectrumWindow && a.spectrumFrameRateHz == b.spectrumFrameRateHz);
    CHECK(a.notchBank.size() == b.notchBank.size());
    for (std::size_t i = 0; i < a.notchBank.size() && i < b.notchBank.size(); ++i) {
        CHECK(a.notchBank[i].slot == b.notchBank[i].slot && a.notchBank[i].hz == b.notchBank[i].hz && a.notchBank[i].widthHz == b.notchBank[i].widthHz && a.notchBank[i].on == b.notchBank[i].on);
    }
    CHECK(a.smeterCal == b.smeterCal);
    CHECK(a.notchEnabled == b.notchEnabled);
    CHECK(a.notchFreqHz == b.notchFreqHz);
    CHECK(a.notchQ == b.notchQ);
    CHECK(a.autoNotch == b.autoNotch);
    CHECK(a.bandPlanFollowMode == b.bandPlanFollowMode);
    CHECK(a.bandPlanOverlay == b.bandPlanOverlay);
    CHECK(a.bandPlanSize == b.bandPlanSize);
    CHECK(a.bandPlanPalette == b.bandPlanPalette);
    CHECK(a.tunerDisplayStyle == b.tunerDisplayStyle);
    CHECK(a.meterStyleVolume == b.meterStyleVolume);
    CHECK(a.meterStyleRate == b.meterStyleRate);
    CHECK(a.uiTheme == b.uiTheme);
    CHECK(a.counterScale == b.counterScale);
    CHECK(a.counterSwitches == b.counterSwitches);
    CHECK(a.readingsScale == b.readingsScale);
    CHECK(a.interfaceScale == b.interfaceScale);
    CHECK(a.language == b.language);
    CHECK(a.country == b.country);
    CHECK(a.mapTrails == b.mapTrails);
    CHECK(a.mapTrailAltitudeColours == b.mapTrailAltitudeColours);
    CHECK(a.mapListOnScreenOnly == b.mapListOnScreenOnly);
    CHECK(a.mapListColumns == b.mapListColumns);
    CHECK(a.bookmarkMarkers == b.bookmarkMarkers);
    CHECK(a.bookmarkStackNames == b.bookmarkStackNames);
    CHECK(a.spectrumTraceMode == b.spectrumTraceMode);
    CHECK(a.spectrumAverageMs == b.spectrumAverageMs);
    CHECK(a.view3d == b.view3d);
    CHECK(a.screenLook == b.screenLook);
    CHECK(a.simpleMemory == b.simpleMemory);
    CHECK(a.modePassbandHz == b.modePassbandHz);
    CHECK(a.mapTrailStyle == b.mapTrailStyle);
    CHECK(a.aircraftIconPx == b.aircraftIconPx);
    CHECK(a.mapTrailWidthPx == b.mapTrailWidthPx);
    CHECK(a.scopeMode == b.scopeMode);
    CHECK(a.scopeRangeNm == b.scopeRangeNm);
    CHECK(a.demodScopeOpen == b.demodScopeOpen);
    CHECK(a.demodScopeSignal == b.demodScopeSignal);
    CHECK(a.demodScopeTimebase == b.demodScopeTimebase);
    CHECK(a.demodScopeGain == b.demodScopeGain);
    CHECK(a.demodScopeAutoGain == b.demodScopeAutoGain);
    CHECK(a.demodScopeDisplay == b.demodScopeDisplay);
    CHECK(a.transmitOpen == b.transmitOpen);
    CHECK(a.transmitMode == b.transmitMode);
    CHECK(a.transmitInput == b.transmitInput);
    CHECK(a.transmitPowerDb == b.transmitPowerDb);
    CHECK(a.transmitSplit == b.transmitSplit);
    CHECK(a.transmitSplitHz == b.transmitSplitHz);
    CHECK(a.transmitToneHz == b.transmitToneHz);
    CHECK(a.transmitMonitor == b.transmitMonitor);
    CHECK(a.transmitArgs == b.transmitArgs);
    CHECK(a.mapWindowWidth == b.mapWindowWidth);
    CHECK(a.mapWindowHeight == b.mapWindowHeight);
    CHECK(a.mapWindowX == b.mapWindowX);
    CHECK(a.mapWindowY == b.mapWindowY);
    // One whole-container compare, the same way the three plugin-name lists
    // are checked below: indexing into a possibly-shorter vector inside a
    // record-and-continue harness is an out-of-bounds read in exactly the run
    // that has something to report.
    CHECK(a.mapPages == b.mapPages);
    CHECK(a.rxPositionSet == b.rxPositionSet);
    CHECK(a.rxLatDeg == b.rxLatDeg);
    CHECK(a.rxLonDeg == b.rxLonDeg);
    CHECK(a.gpsPort == b.gpsPort);
    CHECK(a.gpsBaud == b.gpsBaud);
    CHECK(a.pluginCatalogueUrl == b.pluginCatalogueUrl);
    CHECK(a.pluginSites == b.pluginSites);
    CHECK(a.pluginBrowserOpen == b.pluginBrowserOpen);
    CHECK(a.fittedModulesOpen == b.fittedModulesOpen);
    CHECK(a.fittedModulesX == b.fittedModulesX);
    CHECK(a.fittedModulesY == b.fittedModulesY);
    CHECK(a.fittedModulesWidth == b.fittedModulesWidth);
    CHECK(a.fittedModulesHeight == b.fittedModulesHeight);
    CHECK(a.pluginStoreX == b.pluginStoreX);
    CHECK(a.pluginStoreY == b.pluginStoreY);
    CHECK(a.pluginStoreWidth == b.pluginStoreWidth);
    CHECK(a.pluginStoreHeight == b.pluginStoreHeight);
    CHECK(a.pluginLastUpdateCheck == b.pluginLastUpdateCheck);
    CHECK(a.pluginTuneAllowed == b.pluginTuneAllowed);
    CHECK(a.pluginTransmitAllowed == b.pluginTransmitAllowed);
    CHECK(a.pluginsStopped == b.pluginsStopped);
    CHECK(a.pluginRun == b.pluginRun);
    CHECK(a.closedWindows == b.closedWindows);
    CHECK(a.pluginMuteOverride == b.pluginMuteOverride);
    CHECK(a.keyBindings == b.keyBindings);
    CHECK(a.messagesSeen == b.messagesSeen);
    CHECK(a.webEnabled == b.webEnabled);
    CHECK(a.webBindAddress == b.webBindAddress);
    CHECK(a.webPort == b.webPort);
    CHECK(a.webUsername == b.webUsername);
    CHECK(a.webPasswordRecord == b.webPasswordRecord);
}

// ---- THE SETTINGS FILE THAT IS NOT THERE (0.99.118: an update must never arrive as a fresh install) ----------------------------------------------
// In-app updates came back as a new install, settings gone. Three ways the program itself could start fresh without saying so: a save that left a
// moment with no live file; an existence check that failed for any reason read as "first run"; and a missing file beside its own dated copies read
// as "first run". Each is held here.

const char* const kLostId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
const char* const kLostIdOlder = "0f1e2d3c4b5a69788796a5b4c3d2e1f0";

AppConfig lostSeed(const char* id, float volume) {
    AppConfig c;
    c.volume = volume;
    c.telemetryEnabled = true;
    c.telemetryInstallId = id;
    c.telemetryLaunches = 41;
    return c;
}

void writeBytesTo(const fs::path& p, const std::string& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << bytes;
}

std::string bytesIn(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// What the save step hook saw, between the dated copy and the replace.
bool g_hookRan = false;
bool g_hookSawLive = false;
std::string g_hookLiveBytes;
std::size_t g_hookCopies = 0;
void seeSaveStep(const std::string& live) {
    g_hookRan = true;
    std::error_code ec;
    g_hookSawLive = fs::is_regular_file(fs::path(live), ec);
    g_hookLiveBytes = g_hookSawLive ? bytesIn(live) : std::string();
    g_hookCopies = ConfigStore::backupsOf(live).size();
}
bool lookAlwaysFails(const std::string&) { return true; }


// ---- A REPLACE THAT A READER OR A SCANNER REFUSES (0.99.118 fix lane B, cause 5; 13 real "settings could not be saved" reports at uptime 0-25 s) ----
// The replace of config.json failed once and was reported once whenever anything held the file open without delete sharing (the old reader of ConfigStore::load did).
// Readers open it so a replace can proceed; the replace itself is tried again, bounded; the error text carries the operating system's code.
#ifdef _WIN32
std::string g_probeTo;     // the file being read when the hook runs
std::string g_probeErr;    // what a save of it said while the reader had it open
bool g_probeSaved = false;
bool g_probeRan = false;
bool saveWhileOpen(const std::string& path) {
    if (path != g_probeTo) { return false; }
    g_probeRan = true;
    AppConfig next;
    next.volume = 0.75f;
    g_probeSaved = ConfigStore::save(g_probeTo, next, g_probeErr);   // the file is OPEN here, as it is for the whole of a read
    return false;   // (no read fault)
}

void testReplaceWhileHeld(const fs::path& root) {
    const fs::path d = root / "replace_held";
    fs::create_directories(d);
    const std::string live = (d / "config.json").string();
    std::string err;

    // A. THE READER NEVER REFUSES A SAVE: while readTextFile has the settings file open (the consent reader's look, a second copy's start-up), a save of it goes through
    // at once - the reader opens with delete sharing, and the save replaces the file with POSIX semantics (a plain MoveFileEx is refused "access denied" even then:
    // measured). The reader keeps the old bytes, the file holds the new ones.
    {
        const AppConfig old = lostSeed(kLostId, 0.25f);
        CHECK(ConfigStore::save(live, old, err));
        g_probeTo = live;
        g_probeRan = false;
        g_probeSaved = false;
        g_probeErr.clear();
        cascade::core::setReadFaultHookForTest(&saveWhileOpen);
        std::string text;
        const cascade::core::ReadResult r = cascade::core::readTextFile(live, text);
        cascade::core::setReadFaultHookForTest(nullptr);
        CHECK(g_probeRan);
        CHECK(r == cascade::core::ReadResult::Ok);
        if (!g_probeSaved) { std::printf("  save while read: %s\n", g_probeErr.c_str()); }
        CHECK(g_probeSaved);   // RED before the fix: refused (access denied) - the reader had no delete sharing
        AppConfig out;
        CHECK(ConfigStore::load(live, out, err));
        CHECK(out.volume == 0.75f);
        CHECK(text.find("0.25") != std::string::npos);   // (what the reader held is the file it opened)
    }

    // B. A HOLDER THAT LETS GO WITHIN A SECOND DOES NOT COST THE SAVE (a scanner, a second copy's reader): the save is tried again.
    {
        AppConfig first = lostSeed(kLostId, 0.25f);
        CHECK(ConfigStore::save(live, first, err));
        HANDLE h = CreateFileA(live.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        std::thread letGo([h] { std::this_thread::sleep_for(std::chrono::milliseconds(150)); CloseHandle(h); });
        AppConfig second = lostSeed(kLostId, 0.75f);
        err.clear();
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = ConfigStore::save(live, second, err);   // RED before the fix: refused at once
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        letGo.join();
        CHECK(ok);
        CHECK(err.empty());
        CHECK(ms < 1500);
        AppConfig out;
        CHECK(ConfigStore::load(live, out, err));
        CHECK(out.volume == 0.75f);
    }

    // C. A FILE HELD FOR GOOD (no sharing at all) ENDS IN A REFUSED SAVE AFTER A BOUNDED WAIT, THE OLD FILE UNTOUCHED, AND THE ERROR NAMES THE SYSTEM'S CODE.
    {
        const std::string before = bytesIn(live);
        HANDLE h = CreateFileA(live.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        AppConfig third = lostSeed(kLostId, 0.5f);
        err.clear();
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = ConfigStore::save(live, third, err);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CloseHandle(h);
        CHECK(!ok);
        CHECK(err.find("atomic replace") != std::string::npos);
        const std::size_t at = err.find("(code ");
        CHECK(at != std::string::npos);
        CHECK(at != std::string::npos && at + 6 < err.size() && err[at + 6] >= '0' && err[at + 6] <= '9');
        CHECK(ms >= 800);    // the tries were made ...
        CHECK(ms < 6000);    // ... and they are bounded
        CHECK(bytesIn(live) == before);
    }
}
#endif

void testSettingsFileGone(const fs::path& root) {
    std::string err;
    auto folder = [&](const char* name) {
        const fs::path d = root / name;
        fs::create_directories(d);
        return d;
    };
    auto seedCopy = [&](const fs::path& dir, const char* name, const AppConfig& c) {
        writeBytesTo(dir / name, ConfigStore::serialize(c));
    };

    // A. NO config.json, ONE DATED COPY: that copy's id and settings, not defaults.
    {
        const fs::path d = folder("gone_a");
        seedCopy(d, "config.json.20261126-101500.bak", lostSeed(kLostId, 0.25f));
        const std::string live = (d / "config.json").string();
        AppConfig out;
        ConfigStore::LoadReport rep;
        CHECK(ConfigStore::load(live, out, err, &rep));
        CHECK(err.empty());
        CHECK(out.telemetryInstallId == kLostId);
        CHECK(out.telemetryEnabled);
        CHECK(out.telemetryLaunches == 41);
        CHECK(out.volume == 0.25f);
        CHECK(fs::path(rep.recoveredFrom).filename() == "config.json.20261126-101500.bak");
        CHECK(rep.unreadableCopies == 0);
        CHECK(!rep.cannotLook);
        CHECK(!fs::exists(live));   // load() reads; it writes nothing

        // ...and restoreFromCopy puts it back under the live name, whole, keeping the copy.
        CHECK(ConfigStore::restoreFromCopy(live, rep.recoveredFrom, err));
        CHECK(bytesIn(live) == bytesIn(d / "config.json.20261126-101500.bak"));
        CHECK(fs::exists(d / "config.json.20261126-101500.bak"));
        // never over a file that is there
        writeBytesTo(live, "{\"volume\": 0.9}");
        CHECK(!ConfigStore::restoreFromCopy(live, (d / "config.json.20261126-101500.bak").string(), err));
        CHECK(bytesIn(live) == "{\"volume\": 0.9}");
        // a copy that is not there is refused and makes nothing
        const std::string other = (d / "other.json").string();
        CHECK(!ConfigStore::restoreFromCopy(other, (d / "no-such.bak").string(), err));
        CHECK(!fs::exists(other));
    }

    // B. THE NEWEST COPY WINS.
    {
        const fs::path d = folder("gone_b");
        seedCopy(d, "config.json.20261126-101500.bak", lostSeed(kLostId, 0.25f));
        seedCopy(d, "config.json.20261101-090000.bak", lostSeed(kLostIdOlder, 0.75f));
        AppConfig out;
        ConfigStore::LoadReport rep;
        CHECK(ConfigStore::load((d / "config.json").string(), out, err, &rep));
        CHECK(out.telemetryInstallId == kLostId);
        CHECK(fs::path(rep.recoveredFrom).filename() == "config.json.20261126-101500.bak");
    }

    // C. A COPY THAT CANNOT BE READ FALLS TO THE NEXT NEWEST: cut off, empty, a schema this build does not know, a folder.
    {
        const fs::path d = folder("gone_c");
        seedCopy(d, "config.json.20261120-000000.bak", lostSeed(kLostId, 0.25f));
        writeBytesTo(d / "config.json.20261121-000000.bak", "{\n    \"volume\": 0.5,\n    \"mo");
        writeBytesTo(d / "config.json.20261122-000000.bak", "");
        writeBytesTo(d / "config.json.20261123-000000.bak", "{\"schemaVersion\": 99}");
        fs::create_directories(d / "config.json.20261124-000000.bak");
        AppConfig out;
        ConfigStore::LoadReport rep;
        CHECK(ConfigStore::load((d / "config.json").string(), out, err, &rep));
        CHECK(err.empty());
        CHECK(out.telemetryInstallId == kLostId);
        CHECK(out.volume == 0.25f);
        CHECK(rep.unreadableCopies == 4);
        CHECK(fs::path(rep.recoveredFrom).filename() == "config.json.20261120-000000.bak");
    }

    // D. NO COPY READS: defaults, said as such.
    {
        const fs::path d = folder("gone_d");
        writeBytesTo(d / "config.json.20261121-000000.bak", "{ not json");
        writeBytesTo(d / "config.json.20261122-000000.bak", "[1, 2]");
        AppConfig out = junkConfig();
        ConfigStore::LoadReport rep;
        CHECK(ConfigStore::load((d / "config.json").string(), out, err, &rep));
        CHECK(rep.recoveredFrom.empty());
        CHECK(rep.unreadableCopies == 2);
        CHECK(out.volume == AppConfig{}.volume);
        CHECK(out.telemetryInstallId.empty());
        // settings were here and cannot be read: so is the Usage choice. Nothing is sent, and the "off" is not recorded as the person's.
        CHECK(!out.telemetryEnabled);
        CHECK(out.telemetryChoiceUnread);
    }

    // E. A REAL FIRST RUN: an empty folder, and a folder that is not there, give defaults.
    {
        const fs::path d = folder("gone_e");
        for (const fs::path& live : {d / "config.json", d / "never-made" / "config.json"}) {
            AppConfig out = junkConfig();
            ConfigStore::LoadReport rep;
            CHECK(ConfigStore::load(live.string(), out, err, &rep));
            CHECK(err.empty());
            checkEqual(out, AppConfig{});
            CHECK(rep.recoveredFrom.empty());
            CHECK(rep.unreadableCopies == 0);
            CHECK(!rep.cannotLook);
        }
    }

    // F. ONLY THE PROGRAM'S OWN DATED COPIES OF THIS FILE COUNT.
    {
        const fs::path d = folder("gone_f");
        seedCopy(d, "config.json.old.bak", lostSeed(kLostId, 0.25f));
        seedCopy(d, "config.json.20261126-101500.bak.tmp", lostSeed(kLostId, 0.25f));
        seedCopy(d, "config.json.bad-20261126-101500", lostSeed(kLostId, 0.25f));
        seedCopy(d, "bookmarks.json.20261126-101500.bak", lostSeed(kLostId, 0.25f));
        seedCopy(d, "second.json.20261126-101500.bak", lostSeed(kLostId, 0.25f));
        AppConfig out;
        ConfigStore::LoadReport rep;
        CHECK(ConfigStore::load((d / "config.json").string(), out, err, &rep));
        CHECK(rep.recoveredFrom.empty());
        CHECK(out.telemetryInstallId.empty());
    }

    // G. THE EXISTENCE CHECK FAILED WITH SOMETHING OTHER THAN "NOT FOUND": a failed load, not a first run, and no copy stands in (the file may be there).
    {
        const fs::path d = folder("gone_g");
        const fs::path live = d / "config.json";
        writeBytesTo(live, ConfigStore::serialize(lostSeed(kLostId, 0.25f)));
        seedCopy(d, "config.json.20261126-101500.bak", lostSeed(kLostIdOlder, 0.75f));
        ConfigStore::setLookFaultForTest(&lookAlwaysFails);
        AppConfig out = junkConfig();
        ConfigStore::LoadReport rep;
        const bool ok = ConfigStore::load(live.string(), out, err, &rep);
        ConfigStore::setLookFaultForTest(nullptr);
        CHECK(!ok);
        CHECK(!err.empty());
        CHECK(rep.cannotLook);
        CHECK(rep.recoveredFrom.empty());
        checkEqual(out, AppConfig{});
    }

    // H. A SAVE NEVER LEAVES A MOMENT WITH NO LIVE FILE: between the dated copy and the replace, the old file is still under its name, whole.
    {
        const fs::path d = folder("gone_h");
        const std::string live = (d / "config.json").string();
        CHECK(ConfigStore::save(live, lostSeed(kLostId, 0.25f), err));
        const std::string oldBytes = bytesIn(live);
        g_hookRan = false;
        ConfigStore::setSaveStepHookForTest(&seeSaveStep);
        const bool saved = ConfigStore::save(live, lostSeed(kLostId, 0.75f), err);
        ConfigStore::setSaveStepHookForTest(nullptr);
        CHECK(saved);
        CHECK(g_hookRan);
        CHECK(g_hookSawLive);
        CHECK(g_hookLiveBytes == oldBytes);
        CHECK(g_hookCopies == 1);   // the dated copy is already there at that moment
        AppConfig now;
        CHECK(ConfigStore::load(live, now, err));
        CHECK(now.volume == 0.75f);
        // and nothing is left over: the live file and the one dated copy
        int entries = 0;
        for (const auto& e : fs::directory_iterator(d)) { (void)e; ++entries; }
        CHECK(entries == 2);
    }

    // I. A DATED COPY NEVER SAYS A DATA SWITCH IS ON AFTER THE LIVE FILE WAS SAVED WITH IT OFF: a copy that stands in for a missing file must not switch
    // reporting back on against the person's choice (off sends nothing).
    {
        const fs::path d = folder("gone_i");
        const std::string live = (d / "config.json").string();
        AppConfig c = lostSeed(kLostId, 0.25f);
        c.diagnosticsEnabled = true;
        c.updateCheckEnabled = true;
        CHECK(ConfigStore::save(live, c, err));
        c.volume = 0.5f;
        CHECK(ConfigStore::save(live, c, err));   // one copy that says on, made by an ordinary save
        {   // control: a save that keeps the switches on leaves the copy as it was
            const auto have = ConfigStore::backupsOf(live);
            CHECK(have.size() == 1);
            if (!have.empty()) {
                AppConfig copy;
                CHECK(ConfigStore::load(have[0], copy, err));
                CHECK(copy.telemetryEnabled && copy.telemetryInstallId == kLostId && copy.diagnosticsEnabled && copy.updateCheckEnabled);
            }
        }
        c.telemetryEnabled = false;
        c.telemetryInstallId.clear();
        c.diagnosticsEnabled = false;
        c.updateCheckEnabled = false;
        CHECK(ConfigStore::save(live, c, err));
        const auto have = ConfigStore::backupsOf(live);
        CHECK(!have.empty());
        for (const std::string& copyPath : have) {
            AppConfig copy;
            CHECK(ConfigStore::load(copyPath, copy, err));
            CHECK(!copy.telemetryEnabled);
            CHECK(copy.telemetryInstallId.empty());
            CHECK(bytesIn(copyPath).find(kLostId) == std::string::npos);
            CHECK(!copy.diagnosticsEnabled);
            CHECK(!copy.updateCheckEnabled);
            CHECK(copy.telemetryLaunches == 41);   // everything else in the copy is as it was
        }
        std::error_code ec;
        fs::remove(live, ec);
        AppConfig back;
        ConfigStore::LoadReport rep;
        CHECK(ConfigStore::load(live, back, err, &rep));
        CHECK(!rep.recoveredFrom.empty());
        CHECK(!back.telemetryEnabled);
        CHECK(back.telemetryInstallId.empty());
        CHECK(!back.diagnosticsEnabled);
        CHECK(!back.updateCheckEnabled);
    }

    // J. A SWITCH CLICK'S MERGE (core/consent_file.hpp mergeKeys) OBEYS THE SAME RULES: a missing file beside a dated copy is merged INTO the copy's
    // settings, never replaced by the click's own document of defaults; a file that cannot be looked at is not written.
    {
        const fs::path d = folder("gone_j");
        const std::string live = (d / "config.json").string();
        seedCopy(d, "config.json.20261126-101500.bak", lostSeed(kLostId, 0.25f));
        AppConfig click;   // defaults, with the one thing the click says
        click.updateCheckEnabled = false;
        CHECK(cascade::core::consent::mergeKeys(live, ConfigStore::serialize(click), {"updateCheckEnabled"}, err));
        AppConfig now;
        CHECK(ConfigStore::load(live, now, err));
        CHECK(!now.updateCheckEnabled);
        CHECK(now.volume == 0.25f);
        CHECK(now.telemetryInstallId == kLostId);

        const std::string before = bytesIn(live);
        ConfigStore::setLookFaultForTest(&lookAlwaysFails);
        const bool merged = cascade::core::consent::mergeKeys(live, ConfigStore::serialize(click), {"updateCheckEnabled"}, err);
        ConfigStore::setLookFaultForTest(nullptr);
        CHECK(!merged);
        CHECK(!err.empty());
        CHECK(bytesIn(live) == before);

        // nothing there at all: the click's document is written whole, as it always was
        const std::string fresh = (d / "fresh" / "config.json").string();
        CHECK(cascade::core::consent::mergeKeys(fresh, ConfigStore::serialize(click), {"updateCheckEnabled"}, err));
        AppConfig first;
        CHECK(ConfigStore::load(fresh, first, err));
        CHECK(!first.updateCheckEnabled);
    }

    // K. WHAT A START WITH NO SETTINGS FILE SAYS IT FOUND (for one log line; nothing is sent).
    {
        const fs::path d = folder("gone_k");
        const fs::path cfgDir = d / "cfg";
        const fs::path plug = d / "plugins";
        const fs::path logs = d / "logs";
        fs::create_directories(cfgDir);
        const std::string live = (cfgDir / "config.json").string();
        // a real first run: no folders, then empty folders: nothing to say
        CHECK(ConfigStore::describeLeftovers(live, plug.string(), logs.string()).empty());
        fs::create_directories(plug);
        fs::create_directories(logs);
        writeBytesTo(plug / "manifest.json", "{}");          // not a plugin file
        writeBytesTo(logs / "notes.txt", "x");               // not a log
        CHECK(ConfigStore::describeLeftovers(live, plug.string(), logs.string()).empty());
        // each of the three alone names itself, and only itself
        writeBytesTo(logs / "foxsdr.log", "x");
        CHECK(ConfigStore::describeLeftovers(live, plug.string(), logs.string()) == "log files from earlier runs: 1");
        fs::remove(logs / "foxsdr.log");
        writeBytesTo(plug / "a.dll", "x");
        writeBytesTo(plug / "b.so", "x");
        CHECK(ConfigStore::describeLeftovers(live, plug.string(), logs.string()) == "plugin files: 2");
        fs::remove(plug / "a.dll");
        fs::remove(plug / "b.so");
        seedCopy(cfgDir, "config.json.20261126-101500.bak", lostSeed(kLostId, 0.25f));
        CHECK(ConfigStore::describeLeftovers(live, plug.string(), logs.string()) == "dated settings copies: 1");
        // all three, with no path and no identifier in the sentence
        writeBytesTo(plug / "a.dll", "x");
        writeBytesTo(logs / "foxsdr.log", "x");
        writeBytesTo(logs / "foxsdr.1.log", "x");
        const std::string all = ConfigStore::describeLeftovers(live, plug.string(), logs.string());
        CHECK(all == "dated settings copies: 1, plugin files: 1, log files from earlier runs: 2");
        // folders that cannot be named give nothing and do not throw
        CHECK(ConfigStore::describeLeftovers(live, "", "") == "dated settings copies: 1");
        CHECK(ConfigStore::describeLeftovers("", plug.string(), logs.string()).empty());
        // the settings file is there, or cannot be looked at: nothing to say
        ConfigStore::setLookFaultForTest(&lookAlwaysFails);
        CHECK(ConfigStore::describeLeftovers(live, plug.string(), logs.string()).empty());
        ConfigStore::setLookFaultForTest(nullptr);
        writeBytesTo(live, "{}");
        CHECK(ConfigStore::describeLeftovers(live, plug.string(), logs.string()).empty());
    }

    // L. "OFF BECAUSE THE CHOICE COULD NOT BE READ" survives the file, and only ever beside "off".
    {
        const fs::path d = folder("gone_l");
        const std::string live = (d / "config.json").string();
        CHECK(!AppConfig{}.telemetryChoiceUnread);
        AppConfig c;
        c.telemetryEnabled = false;
        c.telemetryChoiceUnread = true;
        CHECK(ConfigStore::save(live, c, err));
        CHECK(bytesIn(live).find("\"telemetryChoiceUnread\": true") != std::string::npos);
        CHECK(bytesIn(live).find("\"telemetryEnabled\": false") != std::string::npos);   // what an older version reads: off
        AppConfig back;
        CHECK(ConfigStore::load(live, back, err));
        CHECK(back.telemetryChoiceUnread && !back.telemetryEnabled);
        // a stored "on" is a choice: the mark means nothing beside it
        writeBytesTo(live, "{\"telemetryEnabled\": true, \"telemetryChoiceUnread\": true}");
        CHECK(ConfigStore::load(live, back, err));
        CHECK(back.telemetryEnabled && !back.telemetryChoiceUnread);
        // an ordinary file that says off is a choice
        writeBytesTo(live, "{\"telemetryEnabled\": false}");
        CHECK(ConfigStore::load(live, back, err));
        CHECK(!back.telemetryEnabled && !back.telemetryChoiceUnread);
        // the mark is a consent field: a click writes it, and no ordinary save of another copy puts it back from memory
        const auto& keys = cascade::core::consent::usageKeys();
        CHECK(std::find(keys.begin(), keys.end(), std::string("telemetryChoiceUnread")) != keys.end());
        writeBytesTo(live, "{\"telemetryEnabled\": false}");   // the disk: a chosen off
        AppConfig stale;
        stale.telemetryEnabled = false;
        stale.telemetryChoiceUnread = true;
        const std::string laid = cascade::core::consent::overlay(ConfigStore::serialize(stale), live, cascade::core::consent::Role::Holder);
        CHECK(laid.find("\"telemetryChoiceUnread\": false") != std::string::npos);
    }

    // O. (review core-1 finding 5) A COPY STANDS IN FOR A FILE THAT IS GONE, and is the file as it was BEFORE the last change: a switch the person just turned
    // off may still read "on" in it. The ones that put a service on the network, hand a plugin the tuner or the transmitter, or put power on an antenna port
    // come back at their safe value; every other setting is the copy's.
    {
        const fs::path d = folder("gone_o");
        AppConfig seed = lostSeed(kLostId, 0.25f);
        seed.webEnabled = true;
        seed.pluginTuneAllowed = {"tuner-1.0.0.dll"};
        seed.pluginTransmitAllowed = {"winlink-1.0.0.dll"};
        seed.biasTee["soapy|driver=rtlsdr,serial=00000001"] = true;
        seedCopy(d, "config.json.20261126-101500.bak", seed);
        const std::string live = (d / "config.json").string();
        AppConfig out;
        ConfigStore::LoadReport rep;
        CHECK(ConfigStore::load(live, out, err, &rep));
        CHECK(!rep.recoveredFrom.empty());
        CHECK(!out.webEnabled);
        CHECK(out.pluginTuneAllowed.empty());
        CHECK(out.pluginTransmitAllowed.empty());
        CHECK(out.biasTee.empty());
        CHECK(out.volume == 0.25f);               // the rest is the copy's
        CHECK(out.telemetryInstallId == kLostId);
        // the same settings in the live file itself are the person's, and are read as they are
        writeBytesTo(d / "config.json", ConfigStore::serialize(seed));
        AppConfig direct;
        CHECK(ConfigStore::load(live, direct, err));
        CHECK(direct.webEnabled);
        CHECK(direct.pluginTransmitAllowed.size() == 1);
    }

    // N. (review core-1 finding 3) WHEN THE SETTINGS WERE HERE AND NONE CAN BE READ, no data switch reads as "on": Diagnostics and the update check are
    // off until read, like Usage. A real first run (nothing there at all) keeps the defaults.
    {
        const fs::path d = folder("gone_n");
        seedCopy(d, "config.json.20261126-101500.bak", AppConfig{});
        writeBytesTo(d / "config.json.20261126-101500.bak", "{ cut");
        AppConfig out = junkConfig();
        ConfigStore::LoadReport rep;
        CHECK(ConfigStore::load((d / "config.json").string(), out, err, &rep));
        CHECK(rep.unreadableCopies == 1);
        CHECK(out.telemetryChoiceUnread && !out.telemetryEnabled);
        CHECK(!out.diagnosticsEnabled);
        CHECK(!out.updateCheckEnabled);
        const fs::path e = folder("gone_n_first");
        AppConfig first = junkConfig();
        CHECK(ConfigStore::load((e / "config.json").string(), first, err));
        CHECK(first.diagnosticsEnabled && first.updateCheckEnabled);
    }

    // M. (review core-1 finding 1) A SETTINGS FOLDER THAT DOES NOT ANSWER IS NOT A FIRST RUN. The look at the file says "not found" for a missing
    // PARENT as well (a drive that is not connected, a network folder that did not answer), so a first run is only called when the nearest folder
    // that does exist can be listed.
    {
        const fs::path d = folder("gone_m");
        // (1) the nearest existing ancestor is a FILE, not a folder: nothing can be listed there, so nothing can be said about the settings
        writeBytesTo(d / "blocker.txt", "x");
        {
            const std::string live = (d / "blocker.txt" / "sub" / "config.json").string();
            AppConfig out = junkConfig();
            ConfigStore::LoadReport rep;
            CHECK(!ConfigStore::load(live, out, err, &rep));
            CHECK(!err.empty());
            CHECK(rep.cannotLook);
            checkEqual(out, AppConfig{});
        }
        // (2) a folder that is not there, under one that is: a real first run (the program makes the folder when it first saves)
        {
            const std::string live = (d / "never" / "made" / "config.json").string();
            AppConfig out = junkConfig();
            ConfigStore::LoadReport rep;
            CHECK(ConfigStore::load(live, out, err, &rep));
            CHECK(err.empty());
            CHECK(!rep.cannotLook);
            checkEqual(out, AppConfig{});
        }
        // (3) a file name alone is the working directory: it answers
        {
            AppConfig out = junkConfig();
            ConfigStore::LoadReport rep;
            CHECK(ConfigStore::load("r4_no_such_settings_file_here.json", out, err, &rep));
            CHECK(!rep.cannotLook);
        }
#ifdef _WIN32
        // (4) a drive letter that is not there (a mapped home drive or a removable drive that is not connected)
        {
            const DWORD drives = GetLogicalDrives();
            char letter = 0;
            for (char c = 'Z'; c >= 'D'; --c) {
                if ((drives & (1u << (c - 'A'))) == 0) { letter = c; break; }
            }
            CHECK(letter != 0);
            if (letter != 0) {
                const std::string live = std::string(1, letter) + ":\\FoxSDR-r4-gone\\config.json";
                AppConfig out = junkConfig();
                ConfigStore::LoadReport rep;
                CHECK(!ConfigStore::load(live, out, err, &rep));
                CHECK(rep.cannotLook);
                checkEqual(out, AppConfig{});
            }
        }
#endif
    }
}

}  // namespace

int main() {
    g_root = (fs::temp_directory_path() / ("cfg_test_" + std::to_string(TEST_GETPID()))).string();
    fs::remove_all(g_root);  // stale debris from a failed prior run
    fs::create_directory(g_root);

    // --- defaultPath: documented shape, no filesystem side effects ----------
    {
        const std::string dp = ConfigStore::defaultPath();
        CHECK(!dp.empty());
        CHECK(dp.find("foxsdr") != std::string::npos);
        CHECK(dp.ends_with("config.json"));
        CHECK(!fs::exists(dp) || fs::is_regular_file(dp));  // never a dir
    }

    // --- missing file: defaults + true, error stays empty -------------------
    {
        AppConfig out = junkConfig();
        std::string err = "stale";
        CHECK(ConfigStore::load(p("never_written.json"), out, err));
        CHECK(err.empty());
        checkEqual(out, AppConfig{});
    }

    // --- the update channel (0.99.88): beta, stable, and anything else ------
    // Read as written for the two values the setting has; any other text, and
    // a file that predates the setting, reads as stable - the channel every copy
    // asked for before the setting existed.
    {
        const auto loadWith = [](const char* name, const char* body) {
            std::ofstream(p(name), std::ios::binary) << body;
            AppConfig out;
            std::string err;
            CHECK(ConfigStore::load(p(name), out, err));
            return out.updateChannel;
        };
        CHECK(loadWith("ch_beta.json", "{\"updateChannel\": \"beta\"}") == "beta");
        CHECK(loadWith("ch_stable.json", "{\"updateChannel\": \"stable\"}") == "stable");
        CHECK(loadWith("ch_odd.json", "{\"updateChannel\": \"nightly\"}") == "stable");
        CHECK(loadWith("ch_case.json", "{\"updateChannel\": \"BETA\"}") == "stable");
        CHECK(loadWith("ch_none.json", "{\"updateCheckEnabled\": true}") == "stable");
        CHECK(AppConfig{}.updateChannel == "stable");
    }

    // --- startupState: WHETHER a window was open goes, WHERE it sat stays ----
    //
    // The application starts on the main screen alone whatever the file
    // says was showing at the last exit (0.79.1, the user's instruction).
    // This is the function that makes it so, and the property is stated
    // both ways: every open flag and the scope mode come out cleared, and
    // every other field - the scope's range, the rail's bank, each window's
    // rectangle, the page list itself - comes out exactly as it went in.
    {
        AppConfig in;
        in.scopeMode = true;
        in.scopeRangeNm = 400;
        in.demodScopeOpen = true;
        in.demodScopeSignal = 2;
        in.demodScopeTimebase = 5;
        in.demodScopeGain = 1;
        in.demodScopeAutoGain = false;
        in.demodScopeDisplay = 2;  // PERSIST, a setting: comes through
        in.transmitOpen = true;
        in.transmitMode = 4;
        in.transmitInput = 0;
        in.transmitPowerDb = -12.5;
        in.transmitSplit = true;
        in.railBank = 2;
        // THE ONE VIEW THAT IS RESTORED (0.99.40, the owner: "display the
        // patch panel as the main"). The main view is not a window that opens
        // itself - it is which of the two faces the main window shows, and
        // the owner asked for the last one chosen to come back.
        in.mainView = "receiver";
        in.pluginBrowserOpen = true;
        // The plugin sites are WHAT the store lists, not whether it is open: they come
        // through the start-up state untouched (0.99.74).
        in.pluginSites = {"https://hobbyist.example/hdradio/index.json"};
        in.fittedModulesOpen = true;
        in.fittedModulesX = 40;
        in.fittedModulesY = 50;
        in.fittedModulesWidth = 900;
        in.fittedModulesHeight = 700;
        in.pluginStoreX = 60;
        in.pluginStoreY = 70;
        in.pluginStoreWidth = 1100;
        in.pluginStoreHeight = 800;
        in.mapPages ={{"ADS-B", 10, 20, 800, 600, true},
                       {"Satellites", 30, 40, 640, 480, false}};
        in.volume = 0.25f;
        // A radio's remembered Auto gain (0.99.73) is HOW it opens, not
        // whether a window shows: it comes through the start-up state untouched.
        in.autoGainByRadio["rtlsdr|serial=00000042"] = true;
        in.autoGainByRadio["hackrf|serial=abc"] = false;
        // ...and so is a radio's remembered manual gain (0.99.75).
        in.manualGainByRadio["soapy|driver=uhd,serial=31E0000"] = {{"PGA", 76.0}};
        const AppConfig out = cascade::core::startupState(in);
        CHECK(out.autoGainByRadio.size() == 2);
        CHECK(out.autoGainByRadio == in.autoGainByRadio);
        CHECK(out.manualGainByRadio == in.manualGainByRadio);
        CHECK(!out.scopeMode);
        // The demod scope is a WINDOW, so it obeys the same rule the radar
        // scope and the two plugin windows do: what was showing is recorded
        // and is not reopened. Its three SETTINGS are WHERE and HOW, so they
        // come through untouched - a user who works at 2 ms/DIV on the vector
        // display does not set it again every morning.
        CHECK(!out.demodScopeOpen);
        CHECK(out.demodScopeSignal == 2);
        CHECK(out.demodScopeTimebase == 5);
        CHECK(out.demodScopeGain == 1);
        CHECK(!out.demodScopeAutoGain);
        CHECK(out.demodScopeDisplay == 2);
        // THE TRANSMIT PAGE IS A WINDOW, so it obeys the same rule: what was
        // showing is recorded and is not reopened. Its SETTINGS come through
        // untouched, because they are how it would transmit rather than
        // whether it will - and there is nothing in this object that could
        // make it, which is the block further down.
        CHECK(!out.transmitOpen);
        CHECK(out.transmitMode == 4);
        CHECK(out.transmitInput == 0);
        CHECK(out.transmitPowerDb == -12.5);
        CHECK(out.transmitSplit);
        CHECK(!out.pluginBrowserOpen);
        CHECK(out.pluginSites == in.pluginSites);
        CHECK(!out.fittedModulesOpen);
        CHECK(out.mapPages.size() == 2);
        for (const AppConfig::MapPage& pg : out.mapPages) { CHECK(!pg.open); }
        // Everything that says WHERE, and everything else, untouched.
        CHECK(out.scopeRangeNm == 400);
        CHECK(out.railBank == 2);
        CHECK(out.mainView == "receiver");
        CHECK(out.fittedModulesX == 40);
        CHECK(out.fittedModulesY == 50);
        CHECK(out.fittedModulesWidth == 900);
        CHECK(out.fittedModulesHeight == 700);
        // The store's rectangle comes back too: where it sat, not whether it was open.
        CHECK(out.pluginStoreX == 60);
        CHECK(out.pluginStoreY == 70);
        CHECK(out.pluginStoreWidth == 1100);
        CHECK(out.pluginStoreHeight == 800);
        CHECK(out.mapPages.size() == 2 && out.mapPages[0].plugin == "ADS-B" &&
              out.mapPages[0].x == 10 && out.mapPages[0].y == 20 &&
              out.mapPages[0].width == 800 && out.mapPages[0].height == 600);
        CHECK(out.mapPages.size() == 2 && out.mapPages[1].plugin == "Satellites" &&
              out.mapPages[1].width == 640);
        CHECK(out.volume == 0.25f);
        // The whole of the difference is those flags: put them back and the
        // two configs are equal field for field.
        AppConfig back = out;
        back.scopeMode = true;
        back.demodScopeOpen = true;
        back.transmitOpen = true;
        back.pluginBrowserOpen = true;
        back.fittedModulesOpen = true;
        back.mapPages[0].open = true;
        checkEqual(back, in);
        // Idempotent, and a default config is already in its start-up state.
        checkEqual(cascade::core::startupState(out), out);
        checkEqual(cascade::core::startupState(AppConfig{}), AppConfig{});
        // AUTOMATIC squelch (0.99.74) is a setting and not a window: a start-up keeps it as saved,
        // either way (a restart that forgot it would put the AUTO key back to dark).
        {
            AppConfig s;
            s.squelchAuto = true;
            CHECK(cascade::core::startupState(s).squelchAuto);
            s.squelchAuto = false;
            CHECK(!cascade::core::startupState(s).squelchAuto);
        }
    }

    // --- mainView: the patch is the main view, and the last choice returns ---
    //
    // The owner (0.99.40): "display the patch panel as the main". A fresh
    // install opens on the PATCH view; a user who switched to the receiver
    // view and closed the application gets the receiver view back. Only the
    // two names the window knows are kept - anything else a hand edit or a
    // later build wrote opens the default rather than a view nothing draws.
    {
        CHECK(AppConfig{}.mainView == "patch");
        CHECK(cascade::core::startupState(AppConfig{}).mainView == "patch");
        AppConfig in;
        in.mainView = "receiver";
        CHECK(cascade::core::startupState(in).mainView == "receiver");
        const std::string path = p("main_view.json");
        std::string err;
        CHECK(ConfigStore::save(path, in, err));
        AppConfig out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mainView == "receiver");
        CHECK(readAll(path).find("\"mainView\": \"receiver\"") != std::string::npos);
        in.mainView = "patch";
        CHECK(ConfigStore::save(path, in, err));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mainView == "patch");
        // Not a view: the default, not the junk and not the text.
        CHECK(writeText(path, "{\"mainView\": \"sideways\"}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mainView == "patch");
        // The wrong type: the default.
        CHECK(writeText(path, "{\"mainView\": 5}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mainView == "patch");
        // A file from before 0.99.40 says nothing about it: the patch view,
        // which is what the owner asked every launch to open on.
        CHECK(writeText(path, "{\"volume\": 0.5}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mainView == "patch");
    }

    // --- displayOpen: the Display section starts folded and is remembered ----
    //
    // A tester (0.99.74): "When I open FoxSDR and go to the VIEW tab, the
    // DISPLAY menu is always expanded. Can you have this default to closed or
    // remember the last status." Folded on a fresh install and for a file that
    // never heard of the field; whichever the user left it as after that; and
    // a layout preference rather than a window, so startupState keeps it.
    {
        CHECK(!AppConfig{}.displayOpen);
        CHECK(!cascade::core::startupState(AppConfig{}).displayOpen);
        AppConfig in;
        in.displayOpen = true;
        CHECK(cascade::core::startupState(in).displayOpen);
        const std::string path = p("display_open.json");
        std::string err;
        CHECK(ConfigStore::save(path, in, err));
        CHECK(readAll(path).find("\"displayOpen\": true") != std::string::npos);
        AppConfig out = junkConfig();
        out.displayOpen = false;  // so a load that ignores the file is seen
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.displayOpen);
        // Folded again: the file says so, over a junk object that says open.
        in.displayOpen = false;
        CHECK(ConfigStore::save(path, in, err));
        CHECK(readAll(path).find("\"displayOpen\": false") != std::string::npos);
        out = junkConfig();
        CHECK(out.displayOpen);  // the control: the junk really is open
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.displayOpen);
        // A file from before 0.99.74 says nothing about it: folded, the
        // default, and not the junk's open.
        CHECK(writeText(path, "{\"volume\": 0.5}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.displayOpen);
        // The wrong type (booleans are strict): the default again.
        CHECK(writeText(path, "{\"displayOpen\": \"yes\"}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.displayOpen);
        CHECK(writeText(path, "{\"displayOpen\": 1}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.displayOpen);
    }

    // THE PLUGIN STORE WINDOW'S RECTANGLE (0.99.72): written whole, read back whole, and discarded whole
    // when any one number of it is out of range - the Fitted modules window's rule, and a rectangle a
    // run saves is where the next run opens it. The junk-config test above cannot see a field that is
    // never written (the junk is out of range, so the loaded value is the default either way): this
    // one round-trips a GOOD rectangle.
    {
        const std::string path = p("store_rect.json");
        std::string err;
        AppConfig in;
        in.pluginStoreX = 86;
        in.pluginStoreY = 49;
        in.pluginStoreWidth = 1430;
        in.pluginStoreHeight = 927;
        in.fittedModulesX = 40;
        in.fittedModulesY = 50;
        in.fittedModulesWidth = 900;
        in.fittedModulesHeight = 700;
        CHECK(ConfigStore::save(path, in, err));
        const std::string text = readAll(path);
        CHECK(text.find("\"pluginStoreX\": 86") != std::string::npos);
        CHECK(text.find("\"pluginStoreY\": 49") != std::string::npos);
        CHECK(text.find("\"pluginStoreWidth\": 1430") != std::string::npos);
        CHECK(text.find("\"pluginStoreHeight\": 927") != std::string::npos);
        AppConfig out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginStoreX == 86);
        CHECK(out.pluginStoreY == 49);
        CHECK(out.pluginStoreWidth == 1430);
        CHECK(out.pluginStoreHeight == 927);
        // ...the two windows' rectangles are two records, neither disturbing the other.
        CHECK(out.fittedModulesX == 40 && out.fittedModulesWidth == 900);
        // ONE BAD NUMBER DISCARDS THE RECTANGLE (a half-rejected one is a rectangle nobody chose), and
        // leaves the Fitted modules window's alone.
        CHECK(writeText(path,
                        "{\"pluginStoreX\": 86, \"pluginStoreY\": 49, \"pluginStoreWidth\": -5, "
                        "\"pluginStoreHeight\": 927, \"fittedModulesX\": 40, \"fittedModulesY\": 50, "
                        "\"fittedModulesWidth\": 900, \"fittedModulesHeight\": 700}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginStoreX == 0 && out.pluginStoreY == 0);
        CHECK(out.pluginStoreWidth == 0 && out.pluginStoreHeight == 0);
        CHECK(out.fittedModulesWidth == 900);
        // A config from before 0.99.72 says nothing: "nothing saved", which the window reads as "open at
        // the default size, inside the main window".
        CHECK(writeText(path, "{\"volume\": 0.5}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginStoreWidth == 0 && out.pluginStoreHeight == 0);
        CHECK(AppConfig{}.pluginStoreWidth == 0);
    }

    // --- the spectrum's trace mode is normalised and clamped on load ----------
    // (2026-09-30, core/trace_hold.hpp): the file is user-editable, and an
    // unknown mode or a length outside 50..10000 ms must not reach the draw.
    {
        const std::string path = p("trace_mode.json");
        std::string err;
        AppConfig out = junkConfig();
        CHECK(writeText(path, "{\"spectrumTraceMode\": \"sideways\", \"spectrumAverageMs\": 999999}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.spectrumTraceMode == "normal");
        CHECK(out.spectrumAverageMs == 10000);
        CHECK(writeText(path, "{\"spectrumTraceMode\": \"peak\", \"spectrumAverageMs\": 3}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.spectrumTraceMode == "peak");
        CHECK(out.spectrumAverageMs == 50);
        // A file from before them: normal, one second.
        CHECK(writeText(path, "{\"volume\": 0.5}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.spectrumTraceMode == "normal");
        CHECK(out.spectrumAverageMs == 1000);
    }

    // --- roundtrip every field through a path needing new directories -------
    {
        AppConfig in;
        in.schemaVersion = 1;  // the only value that loads back (schema gate)
        in.sourceKind = "soapy";
        in.soapyArgs = "driver=uhd,serial=ABC123";
        // BOTH FAMILIES' ARGS SURVIVE A ROUND TRIP, and they are separate
        // fields on purpose - see AppConfig::nativeArgs. A config that opened
        // natively still has to carry the Soapy args the prefer-native rule
        // read, or the tuner fallback has nothing to fall back to on the next
        // launch.
        in.nativeArgs = "serial=00000001";
        // THE BIAS TEE, PER RADIO: an on and an off, two families.
        in.biasTee["rtlsdr|serial=00000042"] = true;
        in.biasTee["hackrf|serial=abc"] = false;
        // EACH RADIO'S AUTO GAIN SWITCH (0.99.73): an on and an off for two
        // radios, and an "on" for a radio known only by position (unlike the
        // bias tee's, nothing refuses it).
        in.autoGainByRadio["rtlsdr|serial=00000042"] = true;
        in.autoGainByRadio["hackrf|serial=abc"] = false;
        in.autoGainByRadio["rtlsdr|index=0"] = true;
        // EACH RADIO'S MANUAL GAIN (0.99.75): the owner's B200 at 76 dB, a dongle with two
        // stages (kept sorted by stage name, which is the order a file hands them back in),
        // and a gain with a fraction.
        in.manualGainByRadio["soapy|driver=uhd,serial=31E0000"] = {{"PGA", 76.0}};
        in.manualGainByRadio["rtlsdr|serial=00000042"] = {{"LNA", 33.0}, {"VGA", -4.7}};
        in.manualGainByRadio["hackrf|serial=abc"] = {{"AMP", 14.0}, {"LNA", 16.0}, {"VGA", 20.5}};
        // THE CONVERTERS, one of each shape: the tester's 125 MHz up-converter
        // on a dongle, an inverting down-converter set explicitly on the
        // generator, and one switched OFF that keeps the LO it was given.
        in.converters["rtlsdr|serial=00000001"] = {cascade::core::ConverterMode::Up, 125.0e6,
                                                   false};
        in.converters["siggen"] = {cascade::core::ConverterMode::Down, 9.75e9, true};
        in.converters["hackrf|serial=abc"] = {cascade::core::ConverterMode::Off, 2.0e6, false};
        // LOs a LOSSY WRITER cannot carry: every other LO above is round
        // enough to survive a float (125e6) or nine significant digits
        // (9.75e9), which is how a writer that rounded or narrowed the LO
        // passed this test before. 124998123 Hz needs nine digits and more
        // than a float's 24 bits; 10489123457 Hz needs eleven.
        in.converters["airspy|serial=odd"] = {cascade::core::ConverterMode::Up, 124998123.0,
                                              false};
        in.converters["rx888|serial=lnb"] = {cascade::core::ConverterMode::Down, 10489123457.0,
                                             true};
        // THE CRYSTAL CORRECTION (0.99.56): the switch on, and a value for
        // two radios, one each side of zero.
        in.ppmCorrection = true;
        in.ppm["rtlsdr|serial=00000001"] = 2.5;
        in.ppm["hackrf|serial=abc"] = -12.3;
        // THE AIRSPYS (0.99.41): one in each gain mode, every field off its
        // default, and a decimation on each.
        {
            cascade::core::AirspySetting lin;
            lin.mode = "linear";
            lin.linearity = 17;
            lin.sensitivity = 3;
            lin.decimation = 8;
            in.airspy["airspy|serial=26a464dc28593e93"] = lin;
            cascade::core::AirspySetting fr;
            fr.mode = "free";
            fr.lna = 14;
            fr.mixer = 0;
            fr.vga = 11;
            fr.lnaAgc = true;
            fr.mixerAgc = false;
            fr.decimation = 64;
            in.airspy["airspy|serial=mini"] = fr;
            cascade::core::AirspySetting sen;
            sen.mode = "sensitive";
            sen.sensitivity = 21;
            sen.mixerAgc = true;
            sen.decimation = 2;
            in.airspy["airspy|index=0"] = sen;
        }
        in.plutoUri = "ip:pluto.local";
        in.rtlTcpAddr = "192.168.1.20:1235";
        in.iqFilePath = "C:/iq/capture_2msps.wav";
        in.centerHz = 433920000.0;
        in.mode = "USB";
        in.bandwidthHz = 2700.0;
        in.squelchDb = -63.5f;
        in.squelchAuto = true;   // AUTOMATIC squelch (0.99.74): the default is off, so on is what survives
        in.volume = 0.85f;
        in.audioBufferMs = 480;   // the Sinks rail's AUDIO BUFFER (0.99.73): a fixed 480 ms
        in.audioBufferAutoMs = 960;  // ...and the depth AUTOMATIC had reached (kept, ignored while fixed)
        in.dbMin = -97.0f;
        in.dbMax = -12.5f;  // -97 < -22.5: survives the span rule
        in.waterfallRangeMode = "manual";   // not the default ("auto"); the pair above is its window
        in.splitRatio = 0.62f;
        in.vfoOffsetHz = -125000.0;
        in.sampleRateHz = 2400000.0;
        // P7 fields, each set to something distinguishable from its default
        // AND from junkConfig()'s value, so the roundtrip proves the file is
        // what came back rather than either end's fallback.
        in.stereoEnabled = false;
        in.deemphasisIndex = 1;   // 75 us
        in.nrEnabled = true;
        in.nrStrength = 0.375f;   // dyadic: exact through float<->double<->text
        in.agcMode = 3;           // Slow (default Auto)
        in.agcFixedGainDb = -7.5f;  // below unity: the widened range (default 0)
        in.nbEnabled = true;      // (default off)
        in.nbThresholdDb = 22.5f; // (default 15)
        in.toneSquelchKind = 2;       // DCS (default Off)
        in.toneSquelchHz = 123.0;
        in.toneSquelchCode = 754;
        in.toneSquelchPolarity = 2;
        in.toneRemove = true;
        in.meterUnits = 2;   // dBm (default dBFS)
        in.nrMethod = 1;     // spectral (default standard)
        in.cwPitchHz = 850.0;   // (default 700)
        in.noiseSquelchOn = true;   // (default off)
        in.eqDb = {1.5, 0.0, -3.0, 0.0, 0.0, 6.0, 0.0, -12.0};   // (default flat)
        in.audioHighPassHz = 100;
        in.audioLowPassHz = 2400;
        in.noiseSquelchThresholdDb = -42.5;   // (default -30)
        in.noiseSquelchTailMs = 160.0;        // (default 100)
        in.filterShape = 2;   // (default 0)
        in.ctun = true;   // (default off)
        in.recordIqFormat = 1;   // (default 0)
        in.recordAudioFormat = 2;   // (default 0)
        in.vfoActive = 1;   // (default 0)
        in.vfoOtherHz = 14070000.0;   // (default 0 = never set)
        in.vfoOtherMode = 5;
        in.vfoOtherBwHz = 2700.0;
        in.stereoPlaceMode = 3;   // (default off)
        in.stereoPlaceValue = -40.0;   // (default 0)
        in.cwPeakOn = true;   // (default off)
        in.cwPeakWidthHz = 60.0;   // (default 100)
        in.cwPeakBoostDb = 18.0;   // (default 12)
        in.afcOn = true;   // (default off)
        in.afcPullInHz = 4000.0;   // (default 2500)
        in.iqCorrect = 5;   // (default 0)
        in.spectrumFftSize = 16384;   // (default 1024)
        in.spectrumWindow = 1;        // (default 3)
        in.spectrumFrameRateHz = 25.0;   // (default 0)
        in.notchBank.push_back({2, 1750.0, 33.0, true});   // (default: none)
        in.notchBank.push_back({7, 400.0, 12.5, false});
        {
            cascade::core::smeter::CalTable t;   // (the canonical text, as the loader keeps it)
            t.set({0.0, 30.0e6, 43.5, 20.0, true});
            t.set({30.0e6, 6.0e9, 51.25, 20.0, true});
            in.smeterCal["rtlsdr|serial=00000001"] = t.toText();
        }
        in.notchEnabled = true;
        in.notchFreqHz = 1234.5;
        in.notchQ = 42.25;
        in.autoNotch = true;
        in.bandPlanOverlay = false;
        in.bandPlanFollowMode = false;   // (2026-11-09) away from its default of true
        // A legal value for each, distinct from BOTH the default
        // ("small"/"classic") and junkConfig()'s ("large"/"vivid"), so the
        // roundtrip proves the FILE is what came back rather than either
        // end's fallback.
        in.bandPlanSize = "medium";
        in.bandPlanPalette = "mono";
        // The frequency display style: a REAL name that is neither the default
        // ("nixie") nor junkConfig()'s value, so the roundtrip proves the file is
        // what came back rather than either end's fallback - and proves the
        // unknown-name guard did not "correct" a style the user actually chose.
        in.tunerDisplayStyle = "neon";
        // Each bench meter's own style: real names, neither the default
        // ("classic") nor junkConfig()'s ("bogus") nor each other, so the
        // roundtrip proves the FILE is what came back and that the two
        // fields did not get swapped or merged into one key.
        in.meterStyleVolume = "led";
        in.meterStyleRate = "peak";
        // A real theme that is neither the default nor junk, the counter at
        // 2x with its switches away, and a dyadic readings size (exact through
        // float -> text -> float) inside the range and off its default.
        in.uiTheme = "glass";
        in.counterScale = 2;
        in.counterSwitches = false;
        in.readingsScale = 1.5f;
        // A real step, neither the default ("auto") nor junkConfig()'s value.
        in.interfaceScale = "150";
        // Neither default ("auto", "") nor junkConfig()'s value, so the
        // roundtrip proves the file is what came back.
        in.language = "pt-BR";
        in.country = "BR";
        // The two trail switches. A bool has only one value that is not its
        // default, so these necessarily match junkConfig()'s - the same
        // position bandPlanOverlay is in above. What proves the SAVE half is
        // that load() resets to defaults first: a save that never wrote the
        // key brings back true, and true != false fails here.
        // ASYMMETRIC ON PURPOSE. Both false could be satisfied by a save()
        // that wrote one key twice, or wrote the wrong field into each - the
        // values are indistinguishable. Different values make each key prove
        // it carries its own field. (A reviewer found the both-false version
        // could not tell those apart.)
        in.mapTrails = false;
        in.mapTrailAltitudeColours = true;
        // Defaults OFF, so true is the only away-from-default value: what
        // proves the SAVE half is that load() resets to defaults first, so a
        // save() that never wrote the key brings back false and fails here.
        in.mapListOnScreenOnly = true;
        in.mapTrailStyle = 1;  // Ribbon, which is not the default
        in.aircraftIconPx = 40;  // legal, and neither the default (48) nor junk
        in.mapTrailWidthPx = 12;  // legal, not the default (4)
        // The bookmark spectrum switches - asymmetric for the same reason
        // the trail switches above are: both false is indistinguishable from
        // a save that wrote one key twice.
        in.bookmarkMarkers = false;
        in.bookmarkStackNames = true;
        // Neither the default mode nor the default length.
        in.spectrumTraceMode = "average";
        in.spectrumAverageMs = 2500;
        // The radar scope. The range is a LEGAL ladder value that is neither
        // the default (200) nor what junkConfig() holds (12345, which snaps to
        // 400), so the roundtrip proves the FILE is what came back rather than
        // either end's fallback - and proves the sanitizer did not "correct" a
        // value the user had actually selected.
        in.scopeMode = true;
        in.scopeRangeNm = 25;
        // The demod scope. All four settings on LEGAL but distinct ladder
        // positions - and every one of them different from the others, so a
        // save that wrote one field's value into another key would show here
        // rather than being hidden by two fields that happen to agree.
        in.demodScopeOpen = true;
        in.demodScopeSignal = 3;    // VECTOR
        in.demodScopeTimebase = 1;  // 2 ms/DIV
        in.demodScopeGain = 7;      // 500 mV/DIV
        in.demodScopeAutoGain = false;
        in.demodScopeDisplay = 1;   // AVG - not the default, so a missing save shows
        // Map pages: two, in an order the roundtrip must preserve, each with a
        // rectangle nobody would arrive at by accident and one with a NEGATIVE
        // x, because a second monitor to the left of the primary one is the
        // ordinary case that a naive "must be positive" rule would silently
        // throw away. Opposite open flags, so a save that hard-coded either
        // value is caught. The LEGACY mapWindow* fields stay at their default
        // here on purpose: save() no longer writes those keys — the dedicated
        // map-window block below proves that — so non-default values could
        // never roundtrip and do not belong in a roundtrip fixture.
        in.mapPages = {{"ADS-B", -1600, 42, 1234, 987, true},
                       {"Satellite Tracker", 64, 128, 800, 600, false}};
        // The receiver's position: a real place with a NEGATIVE longitude and
        // fractional minutes, so a load path that rounded it, dropped the sign
        // or forgot the field entirely is caught. This is the field the
        // distance and bearing columns are measured from, so losing it silently
        // is the failure the whole persistence exists to prevent.
        in.rxPositionSet = true;
        in.rxLatDeg = 53.480759;
        in.rxLonDeg = -2.242631;
        // The GPS port and baud: a two-digit port (which needs the "\\.\"
        // spelling to open, so the name must come back exactly as typed) and
        // a rate that is on the list but is not the default, so a load path
        // that fell back to 9600 is caught.
        in.gpsPort = "COM12";
        in.gpsBaud = 38400;
        // P9: the enterprise escape hatch. A URL that is neither the default
        // nor junkConfig()'s value, so the roundtrip proves the FILE is what
        // came back rather than either end's fallback.
        in.pluginCatalogueUrl = "https://plugins.example.invalid/team/index.json";
        // The plugin sites (0.99.74), in the order they are read in: an https address and a
        // local path, so a save that kept only one kind is caught.
        in.pluginSites = {"https://hobbyist.example/hdradio/index.json", "C:\\sites\\extra.json"};
        in.pluginBrowserOpen = true;
        // The fitted modules window, open and with a rectangle nobody would
        // arrive at by accident — a NEGATIVE x, because a second monitor to
        // the left of the primary one is the ordinary case a naive "must be
        // positive" rule would silently throw away. Its sibling above is open
        // too, which is the whole point of this pair: the two flags used to
        // behave differently and now must not.
        in.fittedModulesOpen = true;
        in.fittedModulesX = -1720;
        in.fittedModulesY = 96;
        in.fittedModulesWidth = 1180;
        in.fittedModulesHeight = 844;
        // P10: a timestamp past 2038, which is why the field is 64-bit.
        in.pluginLastUpdateCheck = 4102444800;  // 2100-01-01T00:00:00Z
        // Tune grants, in an order the roundtrip must preserve: the list is
        // what the permission check reads, and a name silently dropped by the
        // save is a permission the user gave and did not get back.
        in.pluginTuneAllowed = {"Satellite Tracker", "ADS-B"};
        // The transmit grant (0.99.74), different names again so a save that crossed the lists shows.
        in.pluginTransmitAllowed = {"winlink-1.0.0-abi3-win-x64.dll"};
        // Stopped plugins, likewise in an order the roundtrip must preserve,
        // and deliberately different names from the grants above so a save
        // that crossed the two lists would show up here.
        in.pluginsStopped = {"sstv-decoder.dll", "ais-decoder.dll"};
        // How each plugin runs (0.99.73), by id, with all three words present.
        in.pluginRun = {{"pocsag-decoder", "always"}, {"ais-decoder", "stopped"}, {"adsb", "auto"}};
        // Windows the user shut, in ImGui's identity form rather than a
        // plugin file name, so a save that confused this list with the plugin
        // lists either side of it would be visible here. This is what makes a
        // close outlive the session: a panel and a decoded-image window used
        // to reopen on every launch however many times they were closed.
        in.closedWindows = {"Satellites###panel_Satellites",
                            "NOAA APT image###image_NOAA APT"};
        // And the mute overrides, again with names of their own, so the full
        // round trip proves the three lists stay three lists.
        in.pluginMuteOverride = {"pocsag-decoder.dll"};
        // And the rebound keys, a fifth list of strings kept beside four lists
        // of names: a save that crossed any two of the five would show here.
        in.keyBindings = {"mute=Ctrl+Shift+M", "record=None"};
        // And the team messages marked Seen (0.99.79), ids of their own, so a save that
        // crossed this list with any of the six above would show here.
        in.messagesSeen = {"k3f9x2ab", "q7w1z0cd"};
        // P11: values distinguishable from both the defaults and junkConfig().
        in.webEnabled = true;
        in.webBindAddress = "192.168.1.20";
        in.webPort = 9090;
        in.webUsername = "steve";
        in.webPasswordRecord = "pbkdf2-sha256$10000$AAECAwQFBgcICQoLDA0ODw==$"
                               "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=";

        const std::string path = p("nested/deeper/config.json");
        std::string err = "stale";
        CHECK(ConfigStore::save(path, in, err));
        CHECK(err.empty());
        CHECK(fs::is_regular_file(path));  // dirs were created on demand

        AppConfig out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(err.empty());
        checkEqual(out, in);
    }

    // --- empty object: every field keeps its default, returns true ----------
    {
        const std::string path = p("empty_object.json");
        CHECK(writeText(path, "{}\n"));
        AppConfig out = junkConfig();
        std::string err;
        CHECK(ConfigStore::load(path, out, err));
        checkEqual(out, AppConfig{});
    }

    // --- unknown keys ignored; known keys still load; ints accepted as reals
    {
        const std::string path = p("unknown_keys.json");
        // tuneStepIndex is a RETIRED key: every config saved by 0.88.0 and
        // 0.89.0 carries it (the tuning knob's step), and the loader must
        // walk past it the same way it walks past a key from the future.
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"futureFeature\":{\"a\":[1,2]},"
                        "\"tuneStepIndex\":4,"
                        "\"colorTheme\":\"neon\",\"centerHz\":144000000,"
                        "\"mode\":\"NFM\"}\n"));
        AppConfig out = junkConfig();
        std::string err;
        CHECK(ConfigStore::load(path, out, err));
        CHECK(err.empty());
        CHECK(out.centerHz == 144000000.0);  // JSON integer -> double field
        CHECK(out.mode == "NFM");
        CHECK(out.volume == 0.5f);  // untouched default
    }

    // --- wrong-typed fields: each keeps its default, the rest load, true ----
    {
        const std::string path = p("wrong_types.json");
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,"
                        "\"volume\":\"loud\","       // string for float
                        "\"centerHz\":\"high\","     // string for double
                        "\"mode\":7,"                // number for string
                        "\"squelchDb\":true,"        // bool is NOT a number
                        "\"squelchAuto\":\"yes\","   // string for bool: strict, stays off
                        "\"splitRatio\":[0.5],"      // array for float
                        "\"vfoOffsetHz\":null,"      // null for double
                        "\"bandwidthHz\":200000.0,"  // valid, must load
                        "\"sourceKind\":\"file\","   // valid, must load
                        // P7: booleans are strict — 1 and "true" are wrong
                        // types, not permissive spellings — and a real
                        // boolean must still load.
                        "\"stereoEnabled\":1,"
                        "\"nrEnabled\":\"true\","
                        "\"deemphasisIndex\":1.5,"   // non-integer number
                        "\"notchQ\":\"high\","
                        "\"autoNotch\":true}"        // valid, must load
                        "\n"));
        AppConfig out = junkConfig();
        std::string err;
        CHECK(ConfigStore::load(path, out, err));
        CHECK(err.empty());
        const AppConfig d;
        CHECK(out.stereoEnabled == d.stereoEnabled);
        CHECK(out.nrEnabled == d.nrEnabled);
        CHECK(out.deemphasisIndex == d.deemphasisIndex);
        CHECK(out.notchQ == d.notchQ);
        CHECK(out.autoNotch);  // the one well-typed P7 field did load
        CHECK(out.volume == d.volume);
        CHECK(out.centerHz == d.centerHz);
        CHECK(out.mode == d.mode);
        CHECK(out.squelchDb == d.squelchDb);
        CHECK(out.squelchAuto == d.squelchAuto);  // junkConfig() had it on: a wrong type loads as off
        CHECK(!out.squelchAuto);
        CHECK(out.splitRatio == d.splitRatio);
        CHECK(out.vfoOffsetHz == d.vfoOffsetHz);
        CHECK(out.bandwidthHz == 200000.0);
        CHECK(out.sourceKind == "file");
    }

    // --- corrupt JSON: defaults + false + error text -------------------------
    {
        const std::string path = p("corrupt.json");
        CHECK(writeText(path, "{ this is not json at all"));
        AppConfig out = junkConfig();
        std::string err;
        CHECK(!ConfigStore::load(path, out, err));
        CHECK(!err.empty());
        checkEqual(out, AppConfig{});
    }

    // --- valid JSON, non-object root: also corrupt --------------------------
    {
        const std::string path = p("array_root.json");
        CHECK(writeText(path, "[1,2,3]\n"));
        AppConfig out = junkConfig();
        std::string err;
        CHECK(!ConfigStore::load(path, out, err));
        CHECK(!err.empty());
        checkEqual(out, AppConfig{});

        const std::string path2 = p("number_root.json");
        CHECK(writeText(path2, "42\n"));
        AppConfig out2 = junkConfig();
        CHECK(!ConfigStore::load(path2, out2, err));
        checkEqual(out2, AppConfig{});
    }

    // --- schemaVersion 999: FULL defaults + false, later fields untrusted ---
    {
        const std::string path = p("schema_999.json");
        CHECK(writeText(path, "{\"schemaVersion\":999,\"volume\":0.9}\n"));
        AppConfig out = junkConfig();
        std::string err;
        CHECK(!ConfigStore::load(path, out, err));
        CHECK(!err.empty());
        checkEqual(out, AppConfig{});  // volume 0.9 must NOT have been taken

        // Non-integer schemaVersion is a mismatch too, not a "keep default".
        const std::string path2 = p("schema_string.json");
        CHECK(writeText(path2, "{\"schemaVersion\":\"one\"}\n"));
        AppConfig out2 = junkConfig();
        CHECK(!ConfigStore::load(path2, out2, err));
        checkEqual(out2, AppConfig{});
    }

    // --- the Airspy memory, as a hand-edited file might have it (0.99.41) -----
    // Out-of-range gains clamp, an unknown mode is Free, a decimation that is
    // not a power of two up to 64 is none, a wrong-typed field keeps its
    // default, a non-object entry and a key that does not name an Airspy are
    // dropped - and an Airspy HF+ key is not an Airspy key.
    {
        const std::string path = p("airspy_junk.json");
        CHECK(writeText(path,
                        "{\"airspy\":{"
                        "\"airspy|serial=a\":{\"mode\":\"loud\",\"linearity\":99,\"sensitivity\":-4,"
                        "\"lna\":30,\"mixer\":-1,\"vga\":16,\"decimation\":48},"
                        "\"airspy|serial=b\":{\"mode\":\"sensitive\",\"lna\":\"high\","
                        "\"decimation\":128,\"lnaAgc\":1},"
                        "\"airspy|serial=c\":7,"
                        "\"airspyhf|serial=d\":{\"mode\":\"linear\"},"
                        "\"rtlsdr|serial=e\":{\"mode\":\"linear\"}}}\n"));
        AppConfig out;
        std::string err;
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.airspy.size() == 2);
        const auto a = out.airspy.find("airspy|serial=a");
        CHECK(a != out.airspy.end());
        if (a != out.airspy.end()) {
            CHECK(a->second.mode == "free");
            CHECK(a->second.linearity == 21);
            CHECK(a->second.sensitivity == 0);
            CHECK(a->second.lna == 14);
            CHECK(a->second.mixer == 0);
            CHECK(a->second.vga == 15);
            CHECK(a->second.decimation == 1);
        }
        const auto b = out.airspy.find("airspy|serial=b");
        CHECK(b != out.airspy.end());
        if (b != out.airspy.end()) {
            CHECK(b->second.mode == "sensitive");
            CHECK(b->second.lna == 8);        // "high" is not a number: default kept
            CHECK(!b->second.lnaAgc);         // 1 is not a bool: default kept
            CHECK(b->second.decimation == 1);
        }
    }

    // --- clamps (documented in config.hpp) -----------------------------------
    {
        const std::string path = p("clamps.json");

        // volume high / splitRatio low
        CHECK(writeText(path, "{\"volume\":3.5,\"splitRatio\":0.01}\n"));
        AppConfig out;
        std::string err;
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.volume == 1.0f);
        CHECK(out.splitRatio == 0.1f);

        // volume low / splitRatio high
        CHECK(writeText(path, "{\"volume\":-0.25,\"splitRatio\":1.5}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.volume == 0.0f);
        CHECK(out.splitRatio == 0.9f);

        // in-range values pass through unclamped
        CHECK(writeText(path, "{\"volume\":0.3,\"splitRatio\":0.55}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.volume == 0.3f);
        CHECK(out.splitRatio == 0.55f);

        // dbMin/dbMax span too small (5 dB): BOTH reset to defaults
        CHECK(writeText(path, "{\"dbMin\":-20.0,\"dbMax\":-15.0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.dbMin == -110.0f);
        CHECK(out.dbMax == 0.0f);

        // inverted span: reset
        CHECK(writeText(path, "{\"dbMin\":0.0,\"dbMax\":-50.0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.dbMin == -110.0f);
        CHECK(out.dbMax == 0.0f);

        // exactly 10 dB is KEPT (0.99.76). This line used to expect a reset - "the contract is
        // strict, dbMin < dbMax - 10" - but the Display sliders, the web control and now the
        // right-click menu all enforce "at least 10 dB" (core/display_range.hpp,
        // kMinRangeSpanDb), so a user who left the two ends exactly 10 apart had them thrown
        // away at the next start. Anything thinner is still refused, below.
        CHECK(writeText(path, "{\"dbMin\":-80.0,\"dbMax\":-70.0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.dbMin == -80.0f);
        CHECK(out.dbMax == -70.0f);

        // a hair under 10 dB is refused, both ends reset
        CHECK(writeText(path, "{\"dbMin\":-80.0,\"dbMax\":-70.5}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.dbMin == -110.0f);
        CHECK(out.dbMax == 0.0f);

        // comfortably valid pair survives untouched
        CHECK(writeText(path, "{\"dbMin\":-95.0,\"dbMax\":-20.0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.dbMin == -95.0f);
        CHECK(out.dbMax == -20.0f);

        // sourceKind outside the whitelist resets to the always-available one
        CHECK(writeText(path, "{\"sourceKind\":\"banana\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "siggen");

        // THE TWO NATIVE KINDS ARE IN THE WHITELIST (0.91.0). A config saying
        // "rtlsdr" must survive: resetting it to the generator would silently
        // demote every user of the native drivers to no radio at all on their
        // next launch, with nothing on screen to say why.
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"sourceKind\":\"rtlsdr\","
                        "\"nativeArgs\":\"serial=00000001\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "rtlsdr");
        CHECK(out.nativeArgs == "serial=00000001");
        CHECK(writeText(path, "{\"schemaVersion\":1,\"sourceKind\":\"hackrf\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "hackrf");

        // ...AND THE TWO AIRSPY KINDS (0.92.0), for the same reason. They are
        // separate keys and not one "airspy" covering both: an R2 and an HF+
        // are different USB ids, different hardware and different bands, and
        // a config that named one must never open the other.
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"sourceKind\":\"airspy\","
                        "\"nativeArgs\":\"serial=644866c83f1a51df\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "airspy");
        CHECK(out.nativeArgs == "serial=644866c83f1a51df");
        CHECK(writeText(path, "{\"schemaVersion\":1,\"sourceKind\":\"airspyhf\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "airspyhf");

        // ...AND THE LAST FOUR (0.93.0). Each is checked with the args it
        // really carries, because the args and the kind travel together and a
        // whitelist that admitted the kind while dropping the args would
        // leave a radio named and unopenable.
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"sourceKind\":\"sdrplay\","
                        "\"nativeArgs\":\"serial=1811003EFB\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "sdrplay");
        CHECK(out.nativeArgs == "serial=1811003EFB");
        // A Mirics device is usually a television stick with no USB serial at
        // all, so "index=N" is its ordinary case rather than its odd one.
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"sourceKind\":\"mirisdr\","
                        "\"nativeArgs\":\"index=0\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "mirisdr");
        CHECK(out.nativeArgs == "index=0");
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"sourceKind\":\"rx888\","
                        "\"nativeArgs\":\"serial=SDDC0012\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "rx888");
        CHECK(out.nativeArgs == "serial=SDDC0012");
        // The Pluto's args are a NETWORK ADDRESS and not a serial - the one
        // kind in this list whose device is not on the bus at all.
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"sourceKind\":\"pluto\","
                        "\"nativeArgs\":\"uri=ip:192.168.2.1\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "pluto");
        CHECK(out.nativeArgs == "uri=ip:192.168.2.1");
        // ...and "mirisdr" is not "sdrplay" even though an early RSP1 IS a
        // Mirics device: one is driven through the vendor service and the
        // other over the bare MSi2500, so a near-miss spelling must reset
        // rather than land on the neighbour.
        CHECK(writeText(path, "{\"schemaVersion\":1,\"sourceKind\":\"miri\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "siggen");
        CHECK(writeText(path, "{\"schemaVersion\":1,\"sourceKind\":\"sddc\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "siggen");

        // THE PLUTO'S ADDRESS IS THE USER'S TYPING AND SURVIVES ON ITS OWN.
        //
        // Every other source is discovered, so its args are written only once
        // something real has been found; a network cannot be walked, so this
        // is typed - and it has to come back after a launch in which the
        // board never answered, or an address that is wrong by one digit has
        // to be retyped from nothing instead of corrected.
        CHECK(writeText(path, "{\"schemaVersion\":1,\"plutoUri\":\"ip:10.0.0.7:12345\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.plutoUri == "ip:10.0.0.7:12345");
        // A config that has never seen the key - which is every config
        // written before 0.93.0 - gets the address the board's own USB
        // Ethernet gadget serves out of the box, not an empty box.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.plutoUri == "ip:192.168.2.1");
        // ...and so does one whose key was cleared or hand-edited to "". An
        // empty box with nothing saying what belongs in it is the state this
        // avoids.
        CHECK(writeText(path, "{\"schemaVersion\":1,\"plutoUri\":\"\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.plutoUri == "ip:192.168.2.1");

        // THE RTL_TCP SERVER'S ADDRESS, the Pluto's rule for the same reasons:
        // typed, kept whether or not the server answered, and an empty or
        // missing one falls back to the server's own default (this machine,
        // port 1234) rather than coming up as a blank box.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"rtlTcpAddr\":\"10.0.0.7:1235\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.rtlTcpAddr == "10.0.0.7:1235");
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.rtlTcpAddr == "127.0.0.1:1234");
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"rtlTcpAddr\":\"\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.rtlTcpAddr == "127.0.0.1:1234");
        // The kind is a whitelisted source, args are a network address like
        // the Pluto's, and a near miss resets rather than landing on another.
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"sourceKind\":\"rtltcp\","
                        "\"nativeArgs\":\"rtltcp=192.168.1.20:1234\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "rtltcp");
        CHECK(out.nativeArgs == "rtltcp=192.168.1.20:1234");
        for (const char* nearMiss : {"rtl_tcp", "rtl-tcp", "RTLTCP", "rtltcp "}) {
            CHECK(writeText(path, std::string("{\"schemaVersion\":1,\"sourceKind\":\"") + nearMiss +
                                      "\"}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.sourceKind == "siggen");
        }

        // THE BIAS TEE SURVIVES A RESTART, and it is the one persisted
        // setting in this file that puts POWER on a connector rather than
        // changing what is heard. It is saved because a mast-head amplifier
        // does not stop needing 4.5 V because the application was closed, and
        // re-ticking it every launch is how a user ends up not noticing it is
        // off. A config that has never seen the field loads as OFF, which is
        // the safe answer and the one every pre-0.92.0 config gets.
        //
        // PER RADIO SINCE THE DECK'S KEY (repair round 1): AppConfig::biasTee.
        CHECK(writeText(path, "{\"schemaVersion\":1,\"biasTee\":{"
                              "\"hackrf|serial=abc\":true,\"rtlsdr|serial=1\":false}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.biasTee.size() == 2);
        CHECK(out.biasTee.count("hackrf|serial=abc") == 1 && out.biasTee.at("hackrf|serial=abc"));
        CHECK(out.biasTee.count("rtlsdr|serial=1") == 1 && !out.biasTee.at("rtlsdr|serial=1"));
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"sourceKind\":\"airspy\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.biasTee.empty());
        // THE OLD GLOBAL SETTING IS NOT CARRIED OVER. "nativeBiasT" was one
        // bool for every HackRF, Airspy, Airspy HF+, SDRplay, Mirics and RX888;
        // it cannot say which radio it meant, so it powers none of them - and
        // the next save does not write it back.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"nativeBiasT\":true,"
                              "\"nativeArgs\":\"serial=abc\",\"sourceKind\":\"hackrf\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.biasTee.empty());
        CHECK(ConfigStore::save(path, out, err));
        {
            std::ifstream in(path, std::ios::binary);
            const std::string text((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            CHECK(text.find("nativeBiasT") == std::string::npos);
            CHECK(text.find("rtlBiasT") == std::string::npos);
        }
        // THE RTL-SDR's OLD MEMORY of one dongle IS carried over - it was per
        // radio already - as that dongle's entry...
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"rtlBiasTArgs\":\"serial=00000042\","
                              "\"rtlBiasT\":true}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.biasTee.size() == 1);
        CHECK(out.biasTee.count("rtlsdr|serial=00000042") == 1 &&
              out.biasTee.at("rtlsdr|serial=00000042"));
        // ...an old "off" for a dongle named by position is kept (off is never
        // the dangerous way, and it keeps a factory-forced dongle off)...
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"rtlBiasTArgs\":\"index=0\","
                              "\"rtlBiasT\":false}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.biasTee.size() == 1 && !out.biasTee.at("rtlsdr|index=0"));
        // ...but an "on" is never kept for a radio with no serial, from the old
        // fields or the new: it could be whichever radio answers in that socket.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"rtlBiasTArgs\":\"index=0\","
                              "\"rtlBiasT\":true,\"biasTee\":{\"hackrf|index=0\":true,"
                              "\"airspy|serial=x\":1,\"nobar\":true}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.biasTee.empty());
        // ...nor for an all-zeros serial, which names nothing (review round 2).
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"biasTee\":{"
                              "\"rx888|serial=0000000000000000\":true,"
                              "\"rx888|serial=0000000000000000x\":false}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.biasTee.size() == 1 && out.biasTee.count("rx888|serial=0000000000000000") == 0);
        // THE CAP HOLDS AT LOAD (review round 2, L1): a file with 65 radios
        // loads 64 of them - a hand-edited or hostile file cannot grow the
        // memory past what the application itself would ever write.
        {
            std::string text = "{\"schemaVersion\":1,\"biasTee\":{";
            for (int i = 0; i < 65; ++i) {
                if (i > 0) { text += ","; }
                text += "\"hackrf|serial=" + std::to_string(1000 + i) + "\":true";
            }
            text += "}}\n";
            out = junkConfig();
            CHECK(writeText(path, text));
            CHECK(ConfigStore::load(path, out, err));
            std::printf("  a 65-radio bias tee memory loads %zu\n", out.biasTee.size());
            CHECK(out.biasTee.size() == 64);
        }

        // EACH RADIO'S AUTO GAIN SWITCH (0.99.73, AppConfig::autoGainByRadio).
        // A config that has never seen the key has none: every radio opens on
        // manual gain, as it did before the memory. (junkConfig set an entry, so
        // a loader that forgot the key would leave it behind.)
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"sourceKind\":\"rtlsdr\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.autoGainByRadio.empty());
        // Two radios, an on and an off, both read back; and one for a radio
        // known only by position, which the bias tee's rules would refuse.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"autoGainByRadio\":{"
                              "\"rtlsdr|serial=00000042\":true,\"hackrf|serial=abc\":false,"
                              "\"rtlsdr|index=0\":true}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.autoGainByRadio.size() == 3);
        CHECK(out.autoGainByRadio.count("rtlsdr|serial=00000042") == 1 &&
              out.autoGainByRadio.at("rtlsdr|serial=00000042"));
        CHECK(out.autoGainByRadio.count("hackrf|serial=abc") == 1 &&
              !out.autoGainByRadio.at("hackrf|serial=abc"));
        CHECK(out.autoGainByRadio.count("rtlsdr|index=0") == 1 &&
              out.autoGainByRadio.at("rtlsdr|index=0"));
        // A MALFORMED ENTRY IS DROPPED AND THE REST ARE KEPT: values that are
        // not a bool (a number, a string, null, an object), a key with no
        // "<kind>|" in front and one with an empty kind.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"autoGainByRadio\":{"
                              "\"airspy|serial=n\":1,\"airspy|serial=s\":\"true\","
                              "\"airspy|serial=z\":null,\"airspy|serial=o\":{\"on\":true},"
                              "\"nobar\":true,\"|serial=nokind\":true,"
                              "\"hackrf|serial=keep\":true}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.autoGainByRadio.size() == 1);
        CHECK(out.autoGainByRadio.count("hackrf|serial=keep") == 1 &&
              out.autoGainByRadio.at("hackrf|serial=keep"));
        // Not an object at all: nothing remembered, and the rest of the file
        // still loads.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"sourceKind\":\"hackrf\","
                              "\"autoGainByRadio\":[true,false]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.autoGainByRadio.empty());
        CHECK(out.sourceKind == "hackrf");
        // THE CAP: a file with 65 radios loads 64, the bias tee memory's bound.
        {
            std::string text = "{\"schemaVersion\":1,\"autoGainByRadio\":{";
            for (int i = 0; i < 65; ++i) {
                if (i > 0) { text += ","; }
                text += "\"rtlsdr|serial=" + std::to_string(1000 + i) + "\":true";
            }
            text += "}}\n";
            out = junkConfig();
            CHECK(writeText(path, text));
            CHECK(ConfigStore::load(path, out, err));
            std::printf("  a 65-radio auto gain memory loads %zu\n", out.autoGainByRadio.size());
            CHECK(out.autoGainByRadio.size() == 64);
        }
        // AND IT IS WRITTEN: save then load keeps both values, and the file
        // names the key.
        {
            AppConfig in;
            in.autoGainByRadio["rtlsdr|serial=1"] = true;
            in.autoGainByRadio["hackrf|serial=2"] = false;
            CHECK(ConfigStore::save(path, in, err));
            CHECK(readAll(path).find("\"autoGainByRadio\"") != std::string::npos);
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.autoGainByRadio == in.autoGainByRadio);
        }

        // EACH RADIO'S MANUAL GAIN (0.99.75, AppConfig::manualGainByRadio). A config that
        // has never seen the key has none (junkConfig set one, so a loader that forgot the
        // key would leave it behind).
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"sourceKind\":\"rtlsdr\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.manualGainByRadio.empty());
        // Two radios, one with two stages the file lists out of order: they come back
        // sorted by stage name, integers and fractions alike.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"manualGainByRadio\":{"
                              "\"soapy|driver=uhd,serial=31E0000\":{\"PGA\":76},"
                              "\"rtlsdr|serial=00000042\":{\"VGA\":-4.7,\"LNA\":33.5}}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.manualGainByRadio.size() == 2);
        {
            const std::vector<std::pair<std::string, double>> b200 = {{"PGA", 76.0}};
            const std::vector<std::pair<std::string, double>> dongle = {{"LNA", 33.5},
                                                                        {"VGA", -4.7}};
            CHECK(out.manualGainByRadio.count("soapy|driver=uhd,serial=31E0000") == 1 &&
                  out.manualGainByRadio.at("soapy|driver=uhd,serial=31E0000") == b200);
            CHECK(out.manualGainByRadio.count("rtlsdr|serial=00000042") == 1 &&
                  out.manualGainByRadio.at("rtlsdr|serial=00000042") == dongle);
        }
        // A MALFORMED ENTRY IS DROPPED AND THE REST ARE KEPT, a level deeper than the
        // switches': a radio whose value is a number, a string, null or an array; a key
        // with no "<kind>|" and one with an empty kind; inside a radio, a stage that is a
        // string, a bool, null, an object or has no name (each skipped, the good stage
        // beside them kept); and a radio left with nothing (all bad, or none) is not kept.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"manualGainByRadio\":{"
                              "\"a|1\":5,\"a|2\":\"x\",\"a|3\":null,\"a|4\":[1],"
                              "\"nobar\":{\"PGA\":1},\"|serial=nokind\":{\"PGA\":1},"
                              "\"b|1\":{\"PGA\":\"76\",\"LNA\":true,\"VGA\":null,"
                              "\"MIX\":{\"x\":1},\"\":3,\"OK\":12.5},"
                              "\"c|1\":{\"PGA\":\"x\"},\"d|1\":{},"
                              "\"keep|serial=k\":{\"PGA\":40}}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.manualGainByRadio.size() == 2);
        {
            const std::vector<std::pair<std::string, double>> ok = {{"OK", 12.5}};
            const std::vector<std::pair<std::string, double>> keep = {{"PGA", 40.0}};
            CHECK(out.manualGainByRadio.count("b|1") == 1 && out.manualGainByRadio.at("b|1") == ok);
            CHECK(out.manualGainByRadio.count("keep|serial=k") == 1 &&
                  out.manualGainByRadio.at("keep|serial=k") == keep);
        }
        // Not an object at all: nothing remembered, and the rest of the file still loads.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"sourceKind\":\"hackrf\","
                              "\"manualGainByRadio\":[1,2]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.manualGainByRadio.empty());
        CHECK(out.sourceKind == "hackrf");
        // THE CAPS: 65 radios load 64 (the bias tee memory's bound), and 17 stages of one
        // radio load 16 - the first sixteen by name.
        {
            std::string text = "{\"schemaVersion\":1,\"manualGainByRadio\":{";
            for (int i = 0; i < 65; ++i) {
                if (i > 0) { text += ","; }
                text += "\"rtlsdr|serial=" + std::to_string(1000 + i) + "\":{\"LNA\":10}";
            }
            text += "}}\n";
            out = junkConfig();
            CHECK(writeText(path, text));
            CHECK(ConfigStore::load(path, out, err));
            std::printf("  a 65-radio manual gain memory loads %zu\n", out.manualGainByRadio.size());
            CHECK(out.manualGainByRadio.size() == 64);

            text = "{\"schemaVersion\":1,\"manualGainByRadio\":{\"soapy|many\":{";
            for (int i = 0; i < 17; ++i) {
                if (i > 0) { text += ","; }
                text += "\"S" + std::string(i < 10 ? "0" : "") + std::to_string(i) + "\":" +
                        std::to_string(i);
            }
            text += "}}}\n";
            out = junkConfig();
            CHECK(writeText(path, text));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.manualGainByRadio.size() == 1);
            const auto many = out.manualGainByRadio.find("soapy|many");
            std::printf("  a 17-stage radio loads %zu stages\n",
                        many == out.manualGainByRadio.end() ? std::size_t{0} : many->second.size());
            CHECK(many != out.manualGainByRadio.end() && many->second.size() == 16);
            CHECK(many != out.manualGainByRadio.end() && many->second.size() == 16 &&
                  many->second.front().first == "S00" && many->second.back().first == "S15");
        }
        // AND IT IS WRITTEN: save then load keeps every stage of every radio, and the file
        // names the key. A stage that is not a finite number is not written, and a radio
        // left with nothing is not either (JSON has no NaN: it would come back as null).
        {
            AppConfig in;
            in.manualGainByRadio["soapy|driver=uhd,serial=31E0000"] = {{"PGA", 76.0}};
            in.manualGainByRadio["rtlsdr|serial=1"] = {{"LNA", 33.0}, {"VGA", -4.7}};
            CHECK(ConfigStore::save(path, in, err));
            CHECK(readAll(path).find("\"manualGainByRadio\"") != std::string::npos);
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.manualGainByRadio == in.manualGainByRadio);

            AppConfig odd;
            odd.manualGainByRadio["x|1"] = {{"LNA", 5.0},
                                            {"PGA", std::numeric_limits<double>::quiet_NaN()},
                                            {"VGA", std::numeric_limits<double>::infinity()}};
            odd.manualGainByRadio["y|1"] = {{"PGA", std::numeric_limits<double>::quiet_NaN()}};
            CHECK(ConfigStore::save(path, odd, err));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.manualGainByRadio.size() == 1);
            const std::vector<std::pair<std::string, double>> lnaOnly = {{"LNA", 5.0}};
            CHECK(out.manualGainByRadio.count("x|1") == 1 && out.manualGainByRadio.at("x|1") == lnaOnly);
        }

        // AUTOMATIC SQUELCH (0.99.74, AppConfig::squelchAuto). A config that has never
        // seen the key has it OFF (junkConfig set it on, so a loader that forgot the key
        // would leave it behind); a real true loads on; anything that is not a boolean is
        // refused and stays off; and it is WRITTEN, by name, so the next start has it.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"squelchDb\":-70}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.squelchAuto);
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"squelchDb\":-70,\"squelchAuto\":true}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.squelchAuto);
        CHECK(out.squelchDb == -70.0f);
        for (const char* wrong : {"1", "\"true\"", "null", "[true]", "{}"}) {
            out = junkConfig();
            CHECK(writeText(path, std::string("{\"schemaVersion\":1,\"squelchAuto\":") + wrong + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(!out.squelchAuto);
        }
        {
            AppConfig in;
            in.squelchAuto = true;
            CHECK(ConfigStore::save(path, in, err));
            CHECK(readAll(path).find("\"squelchAuto\": true") != std::string::npos ||
                  readAll(path).find("\"squelchAuto\":true") != std::string::npos);
            out = junkConfig();
            out.squelchAuto = false;
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.squelchAuto);
            in.squelchAuto = false;
            CHECK(ConfigStore::save(path, in, err));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            CHECK(!out.squelchAuto);
        }

        // THE CONVERTERS (0.99.36), per radio. A config that predates them
        // has none - every radio, the generator and a file start with no
        // converter - and anything the file cannot mean reads as OFF.
        using cascade::core::ConverterMode;
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.converters.empty());
        out = junkConfig();
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"converters\":["
                        "{\"radio\":\"rtlsdr|serial=00000001\",\"mode\":\"up\",\"loHz\":125000000,"
                        "\"inverted\":false},"
                        "{\"radio\":\"rtlsdr|serial=00000002\",\"mode\":\"sideways\",\"loHz\":2000000},"
                        "{\"radio\":\"hackrf|serial=x\",\"mode\":\"down\",\"loHz\":-5,\"inverted\":true},"
                        "{\"radio\":\"airspy|serial=y\",\"mode\":\"up\"},"
                        "{\"mode\":\"up\",\"loHz\":125000000},"
                        "\"not an object\","
                        "{\"radio\":\"siggen\",\"mode\":\"down\",\"loHz\":9750000000,\"inverted\":true},"
                        "{\"radio\":\"rtlsdr|serial=00000003\",\"mode\":\"up\","
                        "\"loHz\":124998123.45678912}"
                        "]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.converters.count("garbage") == 0);
        CHECK(out.converters.count("") == 0);  // no radio: dropped
        CHECK(out.converters.size() == 6);
        {
            const auto& c1 = out.converters["rtlsdr|serial=00000001"];
            CHECK(c1.mode == ConverterMode::Up);
            CHECK(c1.loHz == 125.0e6);
            CHECK(!c1.inverted);
            // An unknown mode is OFF, and keeps the (valid) LO it was given.
            const auto& c2 = out.converters["rtlsdr|serial=00000002"];
            CHECK(c2.mode == ConverterMode::Off);
            CHECK(c2.loHz == 2.0e6);
            // A negative LO turns the converter off and forgets the LO.
            const auto& c3 = out.converters["hackrf|serial=x"];
            CHECK(c3.mode == ConverterMode::Off);
            CHECK(c3.loHz == 0.0);
            // A mode with no LO at all: off.
            CHECK(out.converters["airspy|serial=y"].mode == ConverterMode::Off);
            const auto& c5 = out.converters["siggen"];
            CHECK(c5.mode == ConverterMode::Down);
            CHECK(c5.loHz == 9.75e9);
            CHECK(c5.inverted);
            // A FRACTIONAL LO is rounded to whole hertz on load: a radio keeps
            // whole hertz, and a fraction here would read every tune back a
            // fraction of a hertz away from where it was asked for.
            const auto& c6 = out.converters["rtlsdr|serial=00000003"];
            CHECK(c6.mode == ConverterMode::Up);
            CHECK(c6.loHz == 124998123.0);
        }
        // Not an array: nothing remembered, rather than a guess.
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"converters\":{\"siggen\":\"up\"}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.converters.empty());

        // A CONFIG WRITTEN BEFORE 0.91.0 HAS NO nativeArgs AT ALL, and must
        // load with an empty one rather than whatever the caller's variable
        // happened to hold - the same "every field is assigned on every path"
        // rule junkConfig() exists to prove.
        out = junkConfig();
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"sourceKind\":\"soapy\","
                        "\"soapyArgs\":\"driver=rtlsdr\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceKind == "soapy");
        CHECK(out.soapyArgs == "driver=rtlsdr");
        CHECK(out.nativeArgs.empty());

        // THE CRYSTAL CORRECTION (0.99.56). A config written before it has
        // neither field and loads OFF with no values - exactly the behaviour
        // before it existed. (junkConfig set both, so a loader that forgot
        // them would leave them set.)
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.ppmCorrection);
        CHECK(out.ppm.empty());
        // Strict bool; per-radio values element-wise tolerant: a string is
        // skipped, the range is clamped, the step rounded, a 0 and an empty
        // key dropped.
        out = junkConfig();
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"ppmCorrection\":\"yes\",\"ppm\":{"
                        "\"a|serial=1\":\"5\",\"b|serial=1\":999,\"c|serial=1\":1.26,"
                        "\"d|serial=1\":0,\"\":3,\"e|serial=1\":-7}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.ppmCorrection);
        CHECK(out.ppm.size() == 3u);
        CHECK(out.ppm.count("a|serial=1") == 0);
        CHECK(out.ppm.count("b|serial=1") == 1 && out.ppm.at("b|serial=1") == 200.0);
        CHECK(out.ppm.count("c|serial=1") == 1 && out.ppm.at("c|serial=1") == 1.3);
        CHECK(out.ppm.count("d|serial=1") == 0);
        CHECK(out.ppm.count("e|serial=1") == 1 && out.ppm.at("e|serial=1") == -7.0);
        out = junkConfig();
        CHECK(writeText(path, "{\"schemaVersion\":1,\"ppmCorrection\":true,\"ppm\":[1,2]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.ppmCorrection);
        CHECK(out.ppm.empty());  // not an object: nothing remembered
    }

    // --- a config saved after a FAILED RESTORE still names the radio ---------
    //
    // The whole sequence, through the real store: a config naming a radio is
    // loaded, the radio does not open (a dongle unplugged, in use by another
    // program, or held by a second copy of FoxSDR - the report that found
    // this), the session runs on the generator, and the file is written again
    // at exit. What used to come back was "siggen" with both args slots empty,
    // which is the radio gone for good: the next start had nothing to try.
    //
    // AppWindow cannot be constructed here (it wants a window), so the two
    // pure decisions it now makes are driven directly - which is exactly the
    // reason they are pure. See core/tune_control.hpp.
    {
        const std::string path = p("failed_restore_keeps_radio.json");
        CHECK(writeText(path,
                        "{\"schemaVersion\":1,\"sourceKind\":\"rtlsdr\","
                        "\"nativeArgs\":\"serial=deadbeef\","
                        "\"soapyArgs\":\"driver=rtlsdr\","
                        "\"soapyAntenna\":\"RX2\",\"biasTee\":{\"rtlsdr|serial=deadbeef\":true},"
                        "\"sampleRateHz\":2400000.0,\"centerHz\":98500000.0}\n"));
        AppConfig loaded;
        std::string err;
        CHECK(ConfigStore::load(path, loaded, err));
        CHECK(loaded.sourceKind == "rtlsdr");
        CHECK(loaded.nativeArgs == "serial=deadbeef");

        // The open fails. AppWindow remembers the saved radio...
        const cascade::gui::RememberedSource keep =
            cascade::gui::rememberedSourceAfterFailedOpen(loaded.sourceKind, loaded.soapyArgs,
                                                          loaded.nativeArgs, loaded.iqFilePath,
                                                          loaded.sampleRateHz);
        CHECK(keep.valid());

        // ...and at exit the live source is the generator. Everything the
        // restore seeded from the file BEFORE attempting the open - the
        // antenna, the bias tee, the centre frequency - is still in the
        // mirrors, so it is written out unchanged; only the source fields
        // come from the decision.
        AppConfig saved;
        saved.schemaVersion = 1;
        const cascade::gui::SavedSource src = cascade::gui::sourceToSave(
            "siggen", "", "", "", 2000000.0 /* the generator's fixed rate */, keep);
        saved.sourceKind = src.kind;
        saved.soapyArgs = src.soapyArgs;
        saved.nativeArgs = src.nativeArgs;
        saved.sampleRateHz = src.sampleRateHz;
        saved.soapyAntenna = loaded.soapyAntenna;
        saved.biasTee = loaded.biasTee;
        saved.centerHz = loaded.centerHz;
        CHECK(ConfigStore::save(path, saved, err));

        AppConfig next = junkConfig();
        CHECK(ConfigStore::load(path, next, err));
        // THE DEFECT, STATED AS THE THING THAT MUST NEVER COME BACK: the file
        // written by a session that never opened the radio still names it.
        CHECK(next.sourceKind == "rtlsdr");
        CHECK(next.nativeArgs == "serial=deadbeef");
        CHECK(next.sourceKind != "siggen");
        // Both args slots, for the prefer-native rule and the tuner fallback.
        CHECK(next.soapyArgs == "driver=rtlsdr");
        // The radio's own rate, not the generator's 2 MS/s - this is the
        // number the next start hands to the driver's open().
        CHECK(next.sampleRateHz == 2400000.0);
        // ...and the settings that describe the radio rather than the source
        // choice rode through untouched.
        CHECK(next.soapyAntenna == "RX2");
        CHECK(next.biasTee.size() == 1 && next.biasTee.at("rtlsdr|serial=deadbeef"));
        CHECK(next.centerHz == 98500000.0);

        // A SAVED PLUTO, same sequence, and it is the case the rule was least
        // likely to cover: a board on a network is the source most likely to
        // be absent on any given launch - switched off, on a different
        // subnet, or simply not plugged in - so a Pluto is exactly the radio
        // one bad evening could permanently erase from the config. Its args
        // are a URI rather than a serial, which is the only thing that makes
        // it different, and the rule must not care.
        const cascade::gui::RememberedSource plutoKeep =
            cascade::gui::rememberedSourceAfterFailedOpen("pluto", "", "uri=ip:192.168.2.1", "",
                                                          4000000.0);
        CHECK(plutoKeep.valid());
        AppConfig savedPluto;
        savedPluto.schemaVersion = 1;
        const cascade::gui::SavedSource srcP =
            cascade::gui::sourceToSave("siggen", "", "", "", 2000000.0, plutoKeep);
        savedPluto.sourceKind = srcP.kind;
        savedPluto.soapyArgs = srcP.soapyArgs;
        savedPluto.nativeArgs = srcP.nativeArgs;
        savedPluto.sampleRateHz = srcP.sampleRateHz;
        // The typed address rides with it, which is the half nativeArgs does
        // not cover: the box has to come back filled in even for a session
        // that never reached the board.
        savedPluto.plutoUri = "ip:192.168.2.1";
        CHECK(ConfigStore::save(path, savedPluto, err));
        CHECK(ConfigStore::load(path, next, err));
        CHECK(next.sourceKind == "pluto");
        CHECK(next.sourceKind != "siggen");
        CHECK(next.nativeArgs == "uri=ip:192.168.2.1");
        CHECK(next.plutoUri == "ip:192.168.2.1");
        CHECK(next.sampleRateHz == 4000000.0);

        // A SAVED RTL_TCP SERVER, the same sequence: a server on a network is
        // as likely as a Pluto to be absent on any given launch, and its args
        // are an address too.
        const cascade::gui::RememberedSource tcpKeep =
            cascade::gui::rememberedSourceAfterFailedOpen("rtltcp", "", "rtltcp=192.168.1.20:1234",
                                                          "", 2048000.0);
        CHECK(tcpKeep.valid());
        AppConfig savedTcp;
        savedTcp.schemaVersion = 1;
        const cascade::gui::SavedSource srcT =
            cascade::gui::sourceToSave("siggen", "", "", "", 2000000.0, tcpKeep);
        savedTcp.sourceKind = srcT.kind;
        savedTcp.soapyArgs = srcT.soapyArgs;
        savedTcp.nativeArgs = srcT.nativeArgs;
        savedTcp.sampleRateHz = srcT.sampleRateHz;
        savedTcp.rtlTcpAddr = "192.168.1.20:1234";
        CHECK(ConfigStore::save(path, savedTcp, err));
        CHECK(ConfigStore::load(path, next, err));
        CHECK(next.sourceKind == "rtltcp");
        CHECK(next.nativeArgs == "rtltcp=192.168.1.20:1234");
        CHECK(next.rtlTcpAddr == "192.168.1.20:1234");
        CHECK(next.sampleRateHz == 2048000.0);

        // A SAVED SOAPY DEVICE, same sequence, and the kind that must survive
        // is "soapy" rather than a native driver key.
        const cascade::gui::RememberedSource soapyKeep =
            cascade::gui::rememberedSourceAfterFailedOpen("soapy", "driver=uhd,serial=ABC123",
                                                          "", "", 8000000.0);
        AppConfig savedSoapy;
        savedSoapy.schemaVersion = 1;
        const cascade::gui::SavedSource src2 =
            cascade::gui::sourceToSave("siggen", "", "", "", 2000000.0, soapyKeep);
        savedSoapy.sourceKind = src2.kind;
        savedSoapy.soapyArgs = src2.soapyArgs;
        savedSoapy.nativeArgs = src2.nativeArgs;
        savedSoapy.sampleRateHz = src2.sampleRateHz;
        CHECK(ConfigStore::save(path, savedSoapy, err));
        CHECK(ConfigStore::load(path, next, err));
        CHECK(next.sourceKind == "soapy");
        CHECK(next.soapyArgs == "driver=uhd,serial=ABC123");
        CHECK(next.sampleRateHz == 8000000.0);

        // A SAVED I/Q FILE, which was the last source the config still forgot.
        // The whole sequence again, through the store: the file is what the
        // config named, the recording has moved (an external drive unplugged,
        // a folder renamed, a capture deleted), the session runs on the
        // generator - and what used to come back was "siggen" with
        // iqFilePath EMPTY, so the path box was blank on the next start and
        // nothing anywhere said which file had gone.
        {
            const std::string iq = "D:\\recordings\\noaa-19.wav";
            AppConfig fileCfg;
            fileCfg.schemaVersion = 1;
            fileCfg.sourceKind = "file";
            fileCfg.iqFilePath = iq;
            fileCfg.soapyArgs = "driver=rtlsdr";
            fileCfg.nativeArgs = "serial=deadbeef";
            fileCfg.sampleRateHz = 1024000.0;
            CHECK(ConfigStore::save(path, fileCfg, err));

            AppConfig fileLoaded;
            CHECK(ConfigStore::load(path, fileLoaded, err));
            CHECK(fileLoaded.sourceKind == "file");
            CHECK(fileLoaded.iqFilePath == iq);

            const cascade::gui::RememberedSource fileKeep =
                cascade::gui::rememberedSourceAfterFailedOpen(
                    fileLoaded.sourceKind, fileLoaded.soapyArgs, fileLoaded.nativeArgs,
                    fileLoaded.iqFilePath, fileLoaded.sampleRateHz);
            CHECK(fileKeep.valid());

            AppConfig savedFile;
            savedFile.schemaVersion = 1;
            // The live source is the generator, and iqOpenPath_ is EMPTY -
            // nothing opened, so the mirror that means "the file this session
            // is playing" was never filled. That empty string is exactly what
            // used to be written out.
            const cascade::gui::SavedSource srcF =
                cascade::gui::sourceToSave("siggen", "", "", "", 2000000.0, fileKeep);
            savedFile.sourceKind = srcF.kind;
            savedFile.soapyArgs = srcF.soapyArgs;
            savedFile.nativeArgs = srcF.nativeArgs;
            savedFile.iqFilePath = srcF.filePath;
            savedFile.sampleRateHz = srcF.sampleRateHz;
            CHECK(ConfigStore::save(path, savedFile, err));

            CHECK(ConfigStore::load(path, next, err));
            // THE DEFECT, STATED AS THE THING THAT MUST NEVER COME BACK: the
            // file written by a session that never opened the recording still
            // names it.
            CHECK(next.sourceKind == "file");
            CHECK(next.sourceKind != "siggen");
            CHECK(next.iqFilePath == iq);
            CHECK(next.sampleRateHz == 1024000.0);
            // ...and the radio the config was also carrying is still there. A
            // missing file must not take the dongle with it.
            CHECK(next.soapyArgs == "driver=rtlsdr");
            CHECK(next.nativeArgs == "serial=deadbeef");
        }

        // A SESSION THAT REMEMBERS NOTHING saves the generator, which is what
        // a user deliberately choosing it must still get.
        AppConfig savedGen;
        savedGen.schemaVersion = 1;
        const cascade::gui::SavedSource src3 = cascade::gui::sourceToSave(
            "siggen", "", "", "", 2000000.0, cascade::gui::RememberedSource{});
        savedGen.sourceKind = src3.kind;
        savedGen.soapyArgs = src3.soapyArgs;
        savedGen.nativeArgs = src3.nativeArgs;
        savedGen.sampleRateHz = src3.sampleRateHz;
        CHECK(ConfigStore::save(path, savedGen, err));
        CHECK(ConfigStore::load(path, next, err));
        CHECK(next.sourceKind == "siggen");
        CHECK(next.nativeArgs.empty());
        CHECK(next.soapyArgs.empty());
    }

    // --- the audio buffer (0.99.73): 0 or one of the four steps, nothing between ----
    {
        const std::string path = p("audio_buffer.json");
        AppConfig out;
        std::string err;
        // The default is AUTOMATIC, and a file that never mentions it is automatic.
        CHECK(AppConfig{}.audioBufferMs == 0);
        CHECK(writeText(path, "{}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.audioBufferMs == 0);
        // Each legal value survives.
        for (const int ok : {0, 120, 240, 480, 960}) {
            CHECK(writeText(path, "{\"audioBufferMs\":" + std::to_string(ok) + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.audioBufferMs == ok);
        }
        // Anything else is AUTOMATIC again - not the nearest step, not clamped: a
        // hand-edited 5000 must not become a five second delay, and 300 is not
        // "nearly 240". Wrong-typed values keep the default like every other field.
        for (const char* bad : {"-1", "1", "100", "121", "300", "1000", "5000", "2147483647",
                                "1.5", "\"480\"", "null", "true", "[240]"}) {
            CHECK(writeText(path, std::string("{\"audioBufferMs\":") + bad + "}\n"));
            AppConfig fresh = junkConfig();   // starts at 777: a load that leaves it fails below
            CHECK(ConfigStore::load(path, fresh, err));
            if (fresh.audioBufferMs != 0) {
                std::printf("FAIL audioBufferMs %s loaded as %d\n", bad, fresh.audioBufferMs);
            }
            CHECK(fresh.audioBufferMs == 0);
        }
        // It is written under its own name, and only once.
        AppConfig in;
        in.audioBufferMs = 240;
        const std::string text = ConfigStore::serialize(in);
        CHECK(text.find("\"audioBufferMs\": 240") != std::string::npos ||
              text.find("\"audioBufferMs\":240") != std::string::npos);
        // THE SAVE DEBOUNCE HAS TO SEE IT: a combo pick calls no save of its own, so
        // configsEqual is the only thing that writes it before a clean exit.
        const AppConfig base;
        CHECK(cfgcmp::configsEqual(base, base));
        for (const int ms : {120, 240, 480, 960}) {
            AppConfig other = base;
            other.audioBufferMs = ms;
            CHECK(!cfgcmp::configsEqual(base, other));
            CHECK(!cfgcmp::configsEqual(other, base));
        }
    }

    // --- the depth AUTOMATIC reached, remembered across launches (0.99.73 follow-up) ---------------
    //
    // audioBufferAutoMs: the same legal set as audioBufferMs and the same repair (anything else is 0,
    // "it never had to deepen"), written under its own name, and seen by the save debounce - the raise
    // that fills it happens in the frame loop and calls no save of its own.
    {
        const std::string path = p("audio_buffer_auto.json");
        AppConfig out;
        std::string err;
        CHECK(AppConfig{}.audioBufferAutoMs == 0);
        CHECK(writeText(path, "{}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.audioBufferAutoMs == 0);
        for (const int ok : {0, 120, 240, 480, 960}) {
            CHECK(writeText(path, "{\"audioBufferAutoMs\":" + std::to_string(ok) + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.audioBufferAutoMs == ok);
        }
        for (const char* bad : {"-1", "1", "100", "121", "300", "1000", "5000", "2147483647", "1.5", "\"480\"",
                                "null", "true", "[240]"}) {
            CHECK(writeText(path, std::string("{\"audioBufferAutoMs\":") + bad + "}\n"));
            AppConfig fresh = junkConfig();
            fresh.audioBufferAutoMs = 777;  // a load that forgets the field would keep this
            CHECK(ConfigStore::load(path, fresh, err));
            if (fresh.audioBufferAutoMs != 0) {
                std::printf("FAIL audioBufferAutoMs %s loaded as %d\n", bad, fresh.audioBufferAutoMs);
            }
            CHECK(fresh.audioBufferAutoMs == 0);
        }
        // The two settings are independent: a fixed buffer beside a remembered depth round-trips as both.
        AppConfig in;
        in.audioBufferMs = 240;
        in.audioBufferAutoMs = 480;
        const std::string text = ConfigStore::serialize(in);
        CHECK(text.find("\"audioBufferAutoMs\": 480") != std::string::npos ||
              text.find("\"audioBufferAutoMs\":480") != std::string::npos);
        CHECK(text.find("\"audioBufferMs\": 240") != std::string::npos ||
              text.find("\"audioBufferMs\":240") != std::string::npos);
        const std::string rt = p("audio_buffer_auto_rt.json");
        CHECK(ConfigStore::save(rt, in, err));
        AppConfig back = junkConfig();
        CHECK(ConfigStore::load(rt, back, err));
        CHECK(back.audioBufferMs == 240);
        CHECK(back.audioBufferAutoMs == 480);
        // THE SAVE DEBOUNCE HAS TO SEE IT.
        const AppConfig base;
        for (const int ms : {120, 240, 480, 960}) {
            AppConfig other = base;
            other.audioBufferAutoMs = ms;
            CHECK(!cfgcmp::configsEqual(base, other));
            CHECK(!cfgcmp::configsEqual(other, base));
        }
    }

    // --- P7 clamps (documented in config.hpp) --------------------------------
    {
        const std::string path = p("clamps_p7.json");

        // deemphasisIndex indexes a THREE-entry table; an out-of-range value
        // would read past it, so both ends clamp rather than reset.
        CHECK(writeText(path, "{\"deemphasisIndex\":7}\n"));
        AppConfig out;
        std::string err;
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.deemphasisIndex == 2);
        CHECK(writeText(path, "{\"deemphasisIndex\":-3}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.deemphasisIndex == 0);
        CHECK(writeText(path, "{\"deemphasisIndex\":1}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.deemphasisIndex == 1);  // in range: untouched

        // nrStrength is the module's [0, 1].
        CHECK(writeText(path, "{\"nrStrength\":9.0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.nrStrength == 1.0f);
        CHECK(writeText(path, "{\"nrStrength\":-0.5}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.nrStrength == 0.0f);
        CHECK(writeText(path, "{\"nrStrength\":0.25}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.nrStrength == 0.25f);

        // AGC choice and noise blanker: a file without the keys loads as the audio always was; each key is clamped to its block's range.
        CHECK(writeText(path, "{}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.agcMode == 0 && out.agcFixedGainDb == 0.0f && !out.nbEnabled && out.nbThresholdDb == 15.0f);
        CHECK(writeText(path, "{\"agcMode\":9,\"agcFixedGainDb\":-99.0,\"nbThresholdDb\":99.0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.agcMode == 4 && out.agcFixedGainDb == -20.0f && out.nbThresholdDb == 30.0f);
        CHECK(writeText(path, "{\"agcMode\":-2,\"agcFixedGainDb\":77.0,\"nbThresholdDb\":1.0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.agcMode == 0 && out.agcFixedGainDb == 40.0f && out.nbThresholdDb == 6.0f);
        CHECK(writeText(path, "{\"agcMode\":2,\"agcFixedGainDb\":-20.0,\"nbEnabled\":true,\"nbThresholdDb\":6.0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.agcMode == 2 && out.agcFixedGainDb == -20.0f && out.nbEnabled && out.nbThresholdDb == 6.0f);

        // THE TONE SQUELCH (engine wiring lane 1): a file without the keys loads as Off; a kind out of range lands on the nearest end; a tone that is not one of the 50, a
        // code that is not one of the 83 and a polarity out of range fall back to "any"; an older reader never sees the keys (it ignores what it does not know).
        CHECK(writeText(path, "{}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.toneSquelchKind == 0 && out.toneSquelchHz == 0.0 && out.toneSquelchCode == 0 && out.toneSquelchPolarity == 0 && !out.toneRemove);
        CHECK(writeText(path, "{\"toneSquelchKind\":9,\"toneSquelchHz\":99.0,\"toneSquelchCode\":24,\"toneSquelchPolarity\":7}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.toneSquelchKind == 2 && out.toneSquelchHz == 0.0 && out.toneSquelchCode == 0 && out.toneSquelchPolarity == 2);
        CHECK(writeText(path, "{\"toneSquelchKind\":-3,\"toneSquelchHz\":-1.0,\"toneSquelchCode\":19,\"toneSquelchPolarity\":-1}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.toneSquelchKind == 0 && out.toneSquelchHz == 0.0 && out.toneSquelchCode == 0 && out.toneSquelchPolarity == 0);
        CHECK(writeText(path, "{\"toneSquelchKind\":1,\"toneSquelchHz\":88.5,\"toneSquelchCode\":754,\"toneSquelchPolarity\":1,\"toneRemove\":true}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.toneSquelchKind == 1 && out.toneSquelchHz == 88.5 && out.toneSquelchCode == 754 && out.toneSquelchPolarity == 1 && out.toneRemove);

        // S-METER UNITS AND CALIBRATION (engine wiring lane 1): units clamped, a calibration text that does not parse (or is empty, or is a number) dropped whole, per device.
        CHECK(writeText(path, "{\"meterUnits\":9}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.meterUnits == 2 && out.smeterCal.empty());
        CHECK(writeText(path, "{\"nrMethod\":9}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.nrMethod == 2);
        CHECK(writeText(path, "{\"nrMethod\":-1}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.nrMethod == 0);
        CHECK(writeText(path, "{\"meterUnits\":-4}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.meterUnits == 0);
        CHECK(writeText(path, "{\"smeterCal\":{\"good\":\"0 30000000 43.5 20 1\\n\",\"bad\":\"nonsense\",\"empty\":\"\",\"num\":5,\"\":\"0 30000000 1 0 1\\n\"}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.smeterCal.size() == 1 && out.smeterCal.count("good") == 1);

        // notch frequency stays inside the audible span of the 48 kHz sink,
        // and Q inside the biquad's useful range.
        CHECK(writeText(path, "{\"notchFreqHz\":0.0,\"notchQ\":0.0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.notchFreqHz == 10.0);
        CHECK(out.notchQ == 0.1);
        CHECK(writeText(path, "{\"notchFreqHz\":1e9,\"notchQ\":1e9}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.notchFreqHz == 20000.0);
        CHECK(out.notchQ == 1000.0);
        CHECK(writeText(path, "{\"notchFreqHz\":700.0,\"notchQ\":25.0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.notchFreqHz == 700.0);
        CHECK(out.notchQ == 25.0);

        // The audio-processing switches default OFF so an upgraded install
        // sounds exactly as it did; the two display/decode aids default ON.
        const AppConfig d;
        CHECK(!d.nrEnabled);
        CHECK(!d.notchEnabled);
        CHECK(!d.autoNotch);
        CHECK(d.deemphasisIndex == 0);
        CHECK(d.stereoEnabled);
        CHECK(d.bandPlanOverlay);
        CHECK(d.bandPlanFollowMode);   // the band plan's mode follows a band switch unless the user says otherwise
        CHECK(d.bandPlanSize == "small");
        CHECK(d.bandPlanPalette == "classic");
        // The frequency counter opens on the face it has always had.
        CHECK(d.tunerDisplayStyle == "nixie");
        // Both bench meters open on the face they have always had too.
        CHECK(d.meterStyleVolume == "classic");
        CHECK(d.meterStyleRate == "classic");
    }

    // --- bandPlanSize / bandPlanPalette: a closed three-way choice each,
    // unlike bandPlanSelection (validated elsewhere, against whatever band
    // plans are actually installed) -------------------------------------------
    {
        const std::string path = p("band_plan_style.json");
        AppConfig out;
        std::string err;

        // Every legal value survives, both fields independently.
        for (const char* v : {"small", "medium", "large"}) {
            CHECK(writeText(path, std::string("{\"bandPlanSize\":\"") + v + "\"}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.bandPlanSize == v);
            CHECK(out.bandPlanPalette == "classic");  // untouched key: default
        }
        for (const char* v : {"classic", "vivid", "mono"}) {
            CHECK(writeText(path, std::string("{\"bandPlanPalette\":\"") + v + "\"}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.bandPlanPalette == v);
            CHECK(out.bandPlanSize == "small");  // untouched key: default
        }

        // Hand-edited / future-build garbage falls back to the default
        // rather than reaching the GUI as an unrecognised string.
        CHECK(writeText(path, "{\"bandPlanSize\":\"huge\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.bandPlanSize == "small");
        CHECK(writeText(path, "{\"bandPlanPalette\":\"rainbow\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.bandPlanPalette == "classic");

        // Case is significant: "Small" is not "small" and must not sneak
        // through as though it were the legal spelling.
        CHECK(writeText(path, "{\"bandPlanSize\":\"Small\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.bandPlanSize == "small");

        // Wrong JSON type: absent, per the header's own rule for every
        // string field, so it is the default that survives here too.
        CHECK(writeText(path, "{\"bandPlanSize\":5,\"bandPlanPalette\":true}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.bandPlanSize == "small");
        CHECK(out.bandPlanPalette == "classic");

        // Empty string is exactly as unrecognised as any other garbage.
        CHECK(writeText(path, "{\"bandPlanSize\":\"\",\"bandPlanPalette\":\"\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.bandPlanSize == "small");
        CHECK(out.bandPlanPalette == "classic");
    }

    // --- the frequency display style (GitHub issue #1) ----------------------
    //
    // "Would be nice to be able to swap the frequency display for easier to
    // read display? Maybe a neon effect or something that stands out." Three
    // faces, stored by name; the DEFAULT is the plate the application has
    // always drawn, so nobody's deck changes under them on upgrade.
    {
        const std::string path = p("tuner_style.json");
        AppConfig out;
        std::string err;

        // ABSENT: an upgraded install that has never heard of the key keeps
        // the face it had.
        CHECK(writeText(path, "{}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.tunerDisplayStyle == "nixie");

        // EACH REAL NAME SURVIVES THE FILE. Asserted one at a time rather
        // than through the roundtrip alone, because the roundtrip only ever
        // carries one of the three and a loader that accepted just that one
        // would pass it.
        for (const char* name : {"nixie", "neon", "plain"}) {
            CHECK(writeText(path, std::string("{\"tunerDisplayStyle\":\"") + name +
                                      "\"}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.tunerDisplayStyle == name);
            // And the painter agrees the stored name names a style: a value
            // the file accepts but the painter reads as the default would be a
            // setting that saves and then does nothing.
            CHECK(std::string(cascade::gui::tunerStyleName(
                      cascade::gui::tunerStyleFromName(out.tunerDisplayStyle))) == name);
        }

        // AN UNKNOWN NAME IS THE DEFAULT, NOT A REFUSAL AND NOT A GAP. The
        // file is user-editable and a typo must leave the deck looking like
        // itself; a value carried through unchanged would reach the painter,
        // which would then have to make the same decision a second time.
        // Wrong TYPE too - getString leaves the default for a non-string, and
        // the clamp must not turn that into something else.
        for (const char* bad : {"\"\"", "\"neno\"", "\"NEON\"", "\"plain \"", "7",
                                "null", "[\"neon\"]"}) {
            CHECK(writeText(path, std::string("{\"tunerDisplayStyle\":") + bad + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.tunerDisplayStyle == "nixie");
        }

        // THE SAVE DEBOUNCE HAS TO SEE IT. configsEqual is the whole of the
        // decision about whether the file is written at all, so a field
        // missing from it persists only when something ELSE changes in the
        // same session - the subtlest way a preference is lost, and not a
        // compile error. Two configs identical but for this one field must
        // compare unequal, in both directions, for every pair of styles.
        {
            const AppConfig base;
            CHECK(cfgcmp::configsEqual(base, base));  // control
            for (const char* name : {"neon", "plain", "bogus"}) {
                AppConfig other = base;
                other.tunerDisplayStyle = name;
                CHECK(!cfgcmp::configsEqual(base, other));
                CHECK(!cfgcmp::configsEqual(other, base));
            }
            // The per-radio bias tee memory, both ways: a switch on any radio
            // is a change the file has to see.
            AppConfig biasOn = base;
            biasOn.biasTee["rtlsdr|serial=00000042"] = true;
            CHECK(!cfgcmp::configsEqual(base, biasOn));
            CHECK(!cfgcmp::configsEqual(biasOn, base));
            AppConfig biasOff = biasOn;
            biasOff.biasTee["rtlsdr|serial=00000042"] = false;
            CHECK(!cfgcmp::configsEqual(biasOn, biasOff));
            // The per-radio Auto gain memory (0.99.73), both ways, and a flip
            // of an existing entry: ticking the box calls no save of its own.
            AppConfig agcOn = base;
            agcOn.autoGainByRadio["rtlsdr|serial=00000042"] = true;
            CHECK(!cfgcmp::configsEqual(base, agcOn));
            CHECK(!cfgcmp::configsEqual(agcOn, base));
            AppConfig agcOff = agcOn;
            agcOff.autoGainByRadio["rtlsdr|serial=00000042"] = false;
            CHECK(!cfgcmp::configsEqual(agcOn, agcOff));
            CHECK(!cfgcmp::configsEqual(agcOff, agcOn));
            // The per-radio manual gain memory (0.99.75), every way it can change: a radio
            // appearing, a stage appearing on it, and a stage's number moving. The sliders,
            // the GAIN dial and the scope's knob call no save of their own.
            AppConfig gainOn = base;
            gainOn.manualGainByRadio["soapy|driver=uhd,serial=31E0000"] = {{"PGA", 76.0}};
            CHECK(!cfgcmp::configsEqual(base, gainOn));
            CHECK(!cfgcmp::configsEqual(gainOn, base));
            AppConfig gainMoved = gainOn;
            gainMoved.manualGainByRadio["soapy|driver=uhd,serial=31E0000"][0].second = 60.0;
            CHECK(!cfgcmp::configsEqual(gainOn, gainMoved));
            CHECK(!cfgcmp::configsEqual(gainMoved, gainOn));
            AppConfig gainStage = gainOn;
            gainStage.manualGainByRadio["soapy|driver=uhd,serial=31E0000"].push_back({"VGA", 5.0});
            CHECK(!cfgcmp::configsEqual(gainOn, gainStage));
            CHECK(!cfgcmp::configsEqual(gainStage, gainOn));
            CHECK(cfgcmp::configsEqual(gainOn, gainOn));

            // The transmitter's settings, the rail bank, the rebound keys and
            // the update-check switch: every one of them is changed by a click
            // that calls no save of its own, so the debounce is the only thing
            // that writes it before a clean exit. Without these a TX power or
            // split set in a session that then crashed came back as the OLD
            // value the next morning (bug hunt 2026-09-24, config-persist-1).
            // Each pair is named, so a failure says which field went missing.
            struct Change {
                const char* name;
                void (*apply)(AppConfig&);
            };
            const Change changes[] = {
                // AUTOMATIC squelch (0.99.74): the AUTO key under the SQUELCH knob saves
                // nothing itself, so the debounce has to see the switch here.
                {"squelchAuto", [](AppConfig& c) { c.squelchAuto = true; }},
                {"transmitMode", [](AppConfig& c) { c.transmitMode = 3; }},
                {"transmitInput", [](AppConfig& c) { c.transmitInput = 0; }},
                {"transmitPowerDb", [](AppConfig& c) { c.transmitPowerDb = -40.0; }},
                {"transmitSplit", [](AppConfig& c) { c.transmitSplit = true; }},
                {"transmitSplitHz", [](AppConfig& c) { c.transmitSplitHz = 433.5e6; }},
                {"transmitToneHz", [](AppConfig& c) { c.transmitToneHz = 1750.0; }},
                {"transmitMonitor", [](AppConfig& c) { c.transmitMonitor = true; }},
                {"transmitArgs", [](AppConfig& c) { c.transmitArgs = "driver=plutosdr"; }},
                // The plugin TRANSMIT grant (0.99.74): given by a key on a plugin's plate, which
                // saves nothing itself - a grant that took effect and was not saved is a grant
                // the next launch silently does not have.
                {"pluginTransmitAllowed",
                 [](AppConfig& c) { c.pluginTransmitAllowed = {"winlink-1.0.0.dll"}; }},
                // The rtl_tcp server's address (0.99.70): typed into the Source
                // section's box, which calls no save of its own - so a field
                // missing here is an address that reaches the file only by
                // accident (the Pluto's own plutoUri is the other half).
                {"plutoUri", [](AppConfig& c) { c.plutoUri = "ip:10.1.1.1"; }},
                {"rtlTcpAddr", [](AppConfig& c) { c.rtlTcpAddr = "10.1.1.2:1235"; }},
                {"railBank", [](AppConfig& c) { c.railBank = 4; }},
                // The main view (0.99.40): switched by a key that saves
                // nothing itself.
                {"mainView", [](AppConfig& c) { c.mainView = "receiver"; }},
                // The Display section opened or folded (0.99.74): a click on
                // its header, which saves nothing itself.
                {"displayOpen", [](AppConfig& c) { c.displayOpen = true; }},
                {"keyBindings", [](AppConfig& c) { c.keyBindings = {"mute=Ctrl+Shift+M"}; }},
                {"updateCheckEnabled", [](AppConfig& c) { c.updateCheckEnabled = false; }},
                // The update channel (0.99.88): two radio keys in the Updates
                // section, which save nothing themselves.
                {"updateChannel", [](AppConfig& c) { c.updateChannel = "beta"; }},
                // A team message marked Seen (0.99.79): a press on the card's Seen key.
                // The press asks for a save of its own, but the prune that follows a
                // check does not, and the periodic writer is what catches that one.
                {"messagesSeen", [](AppConfig& c) { c.messagesSeen = {"k3f9x2ab"}; }},
                // Look for network USRPs (2026-09-25): a Source-section tick
                // that calls no save of its own.
                {"lookForNetworkUsrps", [](AppConfig& c) { c.lookForNetworkUsrps = true; }},
                {"pluginPressureOfferOff", [](AppConfig& c) { c.pluginPressureOfferOff = true; }},
                // "Don't show this again" on the RADIO SETUP page (2026-10-06):
                // a tick on a page that calls no save of its own.
                {"radioSetupDontShow", [](AppConfig& c) { c.radioSetupDontShow = true; }},
                // The converters (0.99.36): set in the Source section, which
                // calls no save of its own - a new one, and a changed LO, a
                // changed inversion and a switch-off of an existing one.
                // The crystal correction (0.99.56): the switch and a value,
                // both set in the Source section, which saves nothing itself.
                {"ppmCorrection", [](AppConfig& c) { c.ppmCorrection = true; }},
                {"ppm", [](AppConfig& c) { c.ppm["rtlsdr|serial=1"] = 2.5; }},
                {"converters (new)",
                 [](AppConfig& c) {
                     c.converters["rtlsdr|serial=1"] = {cascade::core::ConverterMode::Up, 125.0e6,
                                                        false};
                 }},
                // Each bench meter's own style (2026-09-29): picked by
                // right-clicking the meter, which saves nothing itself.
                {"meterStyleVolume", [](AppConfig& c) { c.meterStyleVolume = "led"; }},
                {"meterStyleRate", [](AppConfig& c) { c.meterStyleRate = "peak"; }},
                {"sourceAdvisoryFolded", [](AppConfig& c) { c.sourceAdvisoryFolded = "0123456789abcdef"; }},   // E39
                // Bookmark spectrum markers and their stacking (0.99.54):
                // both switched in the Bookmarks section, which saves
                // nothing itself.
                {"bookmarkMarkers", [](AppConfig& c) { c.bookmarkMarkers = false; }},
                {"bookmarkStackNames", [](AppConfig& c) { c.bookmarkStackNames = false; }},
                // The map list's "On screen only" switch (0.99.74): a tick on
                // the map page's toolbar that calls no save of its own.
                {"mapListOnScreenOnly", [](AppConfig& c) { c.mapListOnScreenOnly = true; }},
                // The map list's columns (0.99.118): chosen in the list's
                // Columns menu, which saves nothing itself.
                {"mapListColumns", [](AppConfig& c) { c.mapListColumns = "altitude,callsign,id"; }},
            };
            for (const Change& ch : changes) {
                AppConfig other = base;
                ch.apply(other);
                const bool seenAB = !cfgcmp::configsEqual(base, other);
                const bool seenBA = !cfgcmp::configsEqual(other, base);
                if (!seenAB || !seenBA) {
                    std::printf("  configsEqual cannot see %s\n", ch.name);
                }
                CHECK(seenAB);
                CHECK(seenBA);
            }
            // ...and every field of an EXISTING converter, not only its arrival.
            {
                AppConfig withConv = base;
                withConv.converters["rtlsdr|serial=1"] = {cascade::core::ConverterMode::Up,
                                                          125.0e6, false};
                CHECK(cfgcmp::configsEqual(withConv, withConv));
                AppConfig lo = withConv;
                lo.converters["rtlsdr|serial=1"].loHz = 100.0e6;
                AppConfig inv = withConv;
                inv.converters["rtlsdr|serial=1"].inverted = true;
                AppConfig off = withConv;
                off.converters["rtlsdr|serial=1"].mode = cascade::core::ConverterMode::Off;
                for (const AppConfig* o : {&lo, &inv, &off}) {
                    CHECK(!cfgcmp::configsEqual(withConv, *o));
                    CHECK(!cfgcmp::configsEqual(*o, withConv));
                }
            }
        }
    }

    // --- each bench meter's own style (an Italian user on 0.99.42: "is it
    // possible to customise the VU meter, choosing between 3 or 4 different
    // VU meters?") -------------------------------------------------------------
    //
    // Four faces, stored by name, ONE FIELD PER METER: the DEFAULT is the
    // arc-and-needle face every meter has always drawn, so nobody's deck
    // changes under them on upgrade, and the SAMPLE RATE meter's choice can
    // never leak into the VOLUME meter's or back.
    {
        const std::string path = p("meter_style.json");
        AppConfig out;
        std::string err;

        // ABSENT: an upgraded install that has never heard of either key
        // keeps the face both meters had.
        CHECK(writeText(path, "{}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.meterStyleVolume == "classic");
        CHECK(out.meterStyleRate == "classic");

        // EACH REAL NAME SURVIVES THE FILE, for EACH field independently -
        // the roundtrip only ever carries one combination, and a loader that
        // mixed the two keys up (or read one for the other) would pass it.
        for (const char* name : {"classic", "needle", "led", "peak"}) {
            CHECK(writeText(path, std::string("{\"meterStyleVolume\":\"") + name + "\"}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.meterStyleVolume == name);
            CHECK(out.meterStyleRate == "classic");  // untouched key: default
            // And the painter agrees the stored name names a style: a value
            // the file accepts but the painter reads as the default would be
            // a setting that saves and then does nothing.
            CHECK(std::string(cascade::gui::meterStyleName(
                      cascade::gui::meterStyleFromName(out.meterStyleVolume))) == name);
        }
        for (const char* name : {"classic", "needle", "led", "peak"}) {
            CHECK(writeText(path, std::string("{\"meterStyleRate\":\"") + name + "\"}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.meterStyleRate == name);
            CHECK(out.meterStyleVolume == "classic");  // untouched key: default
            CHECK(std::string(cascade::gui::meterStyleName(
                      cascade::gui::meterStyleFromName(out.meterStyleRate))) == name);
        }

        // E39: THE TRAIL STYLE 2 (the altitude ribbon) LOADS; 3 and negatives are a line; THE FOLDED ADVISORY'S SIGNATURE keeps only 0-9a-f up to 64 characters.
        for (const int style : {0, 1, 2}) {
            CHECK(writeText(path, "{\"mapTrailStyle\":" + std::to_string(style) + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.mapTrailStyle == style);
        }
        for (const int style : {3, -1, 99}) {
            CHECK(writeText(path, "{\"mapTrailStyle\":" + std::to_string(style) + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.mapTrailStyle == 0);
        }
        CHECK(writeText(path, "{\"sourceAdvisoryFolded\":\"0123456789abcdef\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceAdvisoryFolded == "0123456789abcdef");
        for (const char* bad : {"\"XYZ\"", "\"0123456789ABCDEF\"", "7", "null", "[\"ab\"]"}) {
            CHECK(writeText(path, std::string("{\"sourceAdvisoryFolded\":") + bad + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.sourceAdvisoryFolded.empty());
        }
        CHECK(writeText(path, "{\"sourceAdvisoryFolded\":\"" + std::string(65, 'a') + "\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.sourceAdvisoryFolded.empty());

        // AN UNKNOWN NAME IS THE DEFAULT, NOT A REFUSAL AND NOT A GAP - the
        // tunerDisplayStyle rule, for both fields. Wrong TYPE too - getString
        // leaves the default for a non-string, and the clamp must not turn
        // that into something else.
        for (const char* bad : {"\"\"", "\"Needle\"", "\"LED\"", "\"peak \"", "7", "null",
                                "[\"peak\"]"}) {
            CHECK(writeText(path, std::string("{\"meterStyleVolume\":") + bad +
                                      ",\"meterStyleRate\":" + bad + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.meterStyleVolume == "classic");
            CHECK(out.meterStyleRate == "classic");
        }

        // BOTH FIELDS ARE INDEPENDENTLY SAVED. A save that wrote one key
        // twice, or the wrong field into each, would be indistinguishable
        // from a correct one if the two were ever given the SAME value -
        // this round trip gives them different real names precisely so a mix-
        // up fails here rather than passing by coincidence.
        {
            AppConfig in;
            in.meterStyleVolume = "peak";
            in.meterStyleRate = "led";
            std::string werr;
            CHECK(ConfigStore::save(path, in, werr));
            AppConfig back;
            CHECK(ConfigStore::load(path, back, err));
            CHECK(back.meterStyleVolume == "peak");
            CHECK(back.meterStyleRate == "led");
        }
    }

    // --- the interface theme and the counter's settings (config.hpp) -----------
    //
    // Six looks, stored by name; the DEFAULT is today's bench, so nobody's
    // application changes under them on upgrade.
    {
        const std::string path = p("ui_theme.json");
        AppConfig out;
        std::string err;

        // ABSENT: an upgraded install that has never heard of the keys keeps
        // today's bench, the 1x counter with its switches, readings at 1.0.
        const AppConfig d;
        CHECK(d.uiTheme == "today");
        CHECK(d.counterScale == 1);
        CHECK(d.counterSwitches);
        CHECK(d.readingsScale == 1.0f);
        CHECK(writeText(path, "{}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.uiTheme == "today");
        CHECK(out.counterScale == 1);
        CHECK(out.counterSwitches);
        CHECK(out.readingsScale == 1.0f);

        // EACH REAL NAME SURVIVES THE FILE, one at a time (the roundtrip only
        // carries one), and the theme layer reads the stored name as the SAME
        // preset - a name the file accepts but the painter reads as Today
        // would be a setting that saves and then does nothing.
        const char* names[] = {"today", "classic-xl", "night", "glass", "daylight", "field"};
        static_assert(sizeof(names) / sizeof(names[0]) ==
                          static_cast<std::size_t>(cascade::gui::theme::kThemeCount),
                      "one name per preset");
        for (const char* name : names) {
            CHECK(writeText(path, std::string("{\"uiTheme\":\"") + name + "\"}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.uiTheme == name);
            CHECK(std::string(cascade::gui::theme::themeKey(
                      cascade::gui::theme::themeFromKey(out.uiTheme))) == name);
        }

        // AN UNKNOWN NAME IS TODAY, NOT A REFUSAL AND NOT A GAP - wrong case,
        // a stray space, the display name instead of the key, and wrong JSON
        // types included.
        for (const char* bad : {"\"\"", "\"Night\"", "\"night \"", "\"Night Watch\"",
                                "\"classic_xl\"", "7", "null", "[\"glass\"]"}) {
            CHECK(writeText(path, std::string("{\"uiTheme\":") + bad + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.uiTheme == "today");
        }

        // THE COUNTER SCALE is 1 or 2 - the two the painter draws - and a
        // hand-edited value outside that is pulled to the nearer end rather
        // than reaching the geometry.
        const struct {
            const char* json;
            int want;
        } scales[] = {{"1", 1}, {"2", 2}, {"0", 1}, {"-3", 1}, {"3", 2}, {"99", 2},
                      {"\"2\"", 1}, {"null", 1}};
        for (const auto& s : scales) {
            CHECK(writeText(path, std::string("{\"counterScale\":") + s.json + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            if (out.counterScale != s.want) {
                std::printf("  counterScale %s loaded as %d, want %d\n", s.json,
                            out.counterScale, s.want);
            }
            CHECK(out.counterScale == s.want);
        }

        // THE READINGS SIZE is foxsdr-ui/1's sizes.readings range, 1.0 - 3.0.
        const struct {
            const char* json;
            float want;
        } readings[] = {{"1.0", 1.0f}, {"1.5", 1.5f}, {"3", 3.0f}, {"0.5", 1.0f},
                        {"-5", 1.0f},  {"9", 3.0f},   {"\"2\"", 1.0f}};
        for (const auto& r : readings) {
            CHECK(writeText(path, std::string("{\"readingsScale\":") + r.json + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.readingsScale == r.want);
        }

        // The switches: a bool, carried as written.
        CHECK(writeText(path, "{\"counterSwitches\":false}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.counterSwitches);

        // THE INTERFACE SIZE: "auto" or one of the six offered steps survives
        // the file; anything else - a step this build does not offer, a
        // stray type, empty text - is "auto", never a refusal.
        CHECK(d.interfaceScale == "auto");
        for (const char* step : {"auto", "100", "125", "150", "175", "200", "250"}) {
            CHECK(writeText(path, std::string("{\"interfaceScale\":\"") + step + "\"}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.interfaceScale == step);
        }
        for (const char* bad : {"\"\"", "\"110\"", "\"Auto\"", "\"100%\"", "7", "null"}) {
            CHECK(writeText(path, std::string("{\"interfaceScale\":") + bad + "}\n"));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.interfaceScale == "auto");
        }

        // THE SAVE DEBOUNCE HAS TO SEE ALL FOUR: each is changed by a click
        // (the Display picker, or the counter's own right-click menu) that
        // calls no save of its own, so configsEqual is the only thing that
        // writes it before a clean exit.
        const AppConfig base;
        CHECK(cfgcmp::configsEqual(base, base));  // control
        for (const char* name : {"classic-xl", "night", "glass", "daylight", "field", "bogus"}) {
            AppConfig other = base;
            other.uiTheme = name;
            CHECK(!cfgcmp::configsEqual(base, other));
            CHECK(!cfgcmp::configsEqual(other, base));
        }
        AppConfig scaled = base;
        scaled.counterScale = 2;
        CHECK(!cfgcmp::configsEqual(base, scaled));
        CHECK(!cfgcmp::configsEqual(scaled, base));
        AppConfig noSwitches = base;
        noSwitches.counterSwitches = false;
        CHECK(!cfgcmp::configsEqual(base, noSwitches));
        CHECK(!cfgcmp::configsEqual(noSwitches, base));
        AppConfig bigReadings = base;
        bigReadings.readingsScale = 1.4f;
        CHECK(!cfgcmp::configsEqual(base, bigReadings));
        CHECK(!cfgcmp::configsEqual(bigReadings, base));
    }

    // --- language and country (documented in config.hpp) ---------------------
    {
        const std::string path = p("language_country.json");
        AppConfig out;
        std::string err;

        // DEFAULTS: follow the operating system, and no country chosen. An
        // upgraded install must not wake up in a language nobody picked, nor
        // with a band plan changed on behalf of a country nobody named.
        const AppConfig d;
        CHECK(d.language == "auto");
        CHECK(d.country.empty());
        CHECK(writeText(path, "{}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.language == "auto");
        CHECK(out.country.empty());

        // CARRIED AS WRITTEN, like bandPlanSelection: whether "de" or "BR"
        // means anything is decided by the tables of the build that applies
        // them, so the loader does not second-guess a code a newer build wrote.
        CHECK(writeText(path, "{\"language\":\"de\",\"country\":\"AT\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.language == "de");
        CHECK(out.country == "AT");

        // Wrong JSON type: absent, per the header's rule for string fields.
        CHECK(writeText(path, "{\"language\":7,\"country\":[\"BR\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.language == "auto");
        CHECK(out.country.empty());

        // THE SAVE DEBOUNCE HAS TO SEE BOTH, or a choice made in the SYSTEM
        // bank reaches the file only if something else changes the same
        // session - see the tunerDisplayStyle block above for why that is the
        // subtlest way a setting is lost.
        const AppConfig base;
        AppConfig lang = base;
        lang.language = "pl";
        CHECK(!cfgcmp::configsEqual(base, lang));
        CHECK(!cfgcmp::configsEqual(lang, base));
        AppConfig ctry = base;
        ctry.country = "PL";
        CHECK(!cfgcmp::configsEqual(base, ctry));
        CHECK(!cfgcmp::configsEqual(ctry, base));
    }

    // --- the two map trail switches (documented in config.hpp) ---------------
    {
        const std::string path = p("map_trails.json");
        AppConfig out;
        std::string err;

        // BOTH DEFAULT ON. The feature they control was asked for; an install
        // that has never heard of these keys should get it, and only a user
        // who says otherwise should lose it.
        const AppConfig d;
        CHECK(d.mapTrails);
        CHECK(d.mapTrailAltitudeColours);

        // READ FROM THE FILE, which for a bool defaulting true can only be
        // proved by writing false: load() assigns defaults before it parses,
        // so a missing getBool would leave true here. RED WHEN either getBool
        // is dropped.
        CHECK(writeText(path, "{\"mapTrails\":false,"
                              "\"mapTrailAltitudeColours\":false}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(err.empty());
        CHECK(!out.mapTrails);
        CHECK(!out.mapTrailAltitudeColours);

        // INDEPENDENT of one another, which is the whole reason there are two
        // of them: "draw no trails" and "draw them in one colour" are
        // different answers to the tester's request and neither implies the
        // other. RED WHEN one key is wired to both fields.
        CHECK(writeText(path, "{\"mapTrails\":true,"
                              "\"mapTrailAltitudeColours\":false}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mapTrails);
        CHECK(!out.mapTrailAltitudeColours);
        CHECK(writeText(path, "{\"mapTrails\":false,"
                              "\"mapTrailAltitudeColours\":true}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.mapTrails);
        CHECK(out.mapTrailAltitudeColours);

        // A file that predates them - the ordinary upgrade - gets both.
        CHECK(writeText(path, "{\"mode\":\"AM\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mapTrails);
        CHECK(out.mapTrailAltitudeColours);
    }

    // --- the map list's "On screen only" switch (documented in config.hpp,
    // 0.99.74) ---------------------------------------------------------------
    //
    // A tester (2026-10-12): "add a filter or switch to list only the aircraft
    // currently viewable on the screen". A PREFERENCE, not a "whether": it
    // defaults OFF (the list has always shown every aircraft), it is saved, it
    // is restored, and startupState() leaves it alone.
    {
        const std::string path = p("map_list_on_screen.json");
        AppConfig out;
        std::string err;

        // DEFAULT OFF: an install that has never heard of the key lists every
        // aircraft, exactly as before.
        CHECK(!AppConfig{}.mapListOnScreenOnly);

        // READ FROM THE FILE, which for a bool defaulting false can only be
        // proved by writing true. RED WHEN the getBool is dropped.
        CHECK(writeText(path, "{\"mapListOnScreenOnly\":true}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(err.empty());
        CHECK(out.mapListOnScreenOnly);
        CHECK(writeText(path, "{\"mapListOnScreenOnly\":false}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.mapListOnScreenOnly);

        // A FILE THAT PREDATES IT - the ordinary upgrade - gets the default,
        // even into an object that held true before the load.
        out.mapListOnScreenOnly = true;
        CHECK(writeText(path, "{\"mode\":\"AM\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.mapListOnScreenOnly);

        // A value of the wrong type is ignored (getBool's rule) and the default
        // stands, rather than a number being read as a tick.
        CHECK(writeText(path, "{\"mapListOnScreenOnly\":\"yes\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.mapListOnScreenOnly);

        // INDEPENDENT of the trail switches it sits beside: neither key is wired
        // to the other's field.
        CHECK(writeText(path, "{\"mapListOnScreenOnly\":true,\"mapTrails\":false,"
                              "\"mapTrailAltitudeColours\":true}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mapListOnScreenOnly);
        CHECK(!out.mapTrails);
        CHECK(out.mapTrailAltitudeColours);

        // STARTUP STATE LEAVES IT: it is how the list behaves, not whether a
        // window is open, so it must survive the start-up clearing in both
        // directions.
        AppConfig on;
        on.mapListOnScreenOnly = true;
        CHECK(cascade::core::startupState(on).mapListOnScreenOnly);
        AppConfig off;
        off.mapListOnScreenOnly = false;
        CHECK(!cascade::core::startupState(off).mapListOnScreenOnly);
    }

    // --- the map list's columns (documented in config.hpp, 0.99.118) --------
    //
    // The owner (2026-12-01): "on the ADS-B airplane plugin we need it so you
    // can customize the columns". One text key both windows share; empty is the
    // default list; saved, restored, sanitised on load, never cleared by
    // startupState.
    {
        const std::string path = p("map_list_columns.json");
        AppConfig out;
        std::string err;

        // DEFAULT EMPTY = today's list for an install that never chose.
        CHECK(AppConfig{}.mapListColumns.empty());

        // READ FROM THE FILE. RED WHEN the load drops the key.
        const std::string chosen = "callsign,id,altitude,speed,-course,-distance,-bearing,-seen,-note,-vertical_rate,-selected_altitude,-selected_heading";
        CHECK(writeText(path, "{\"mapListColumns\":\"" + chosen + "\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(err.empty());
        CHECK(out.mapListColumns == chosen);

        // SAVED AND RESTORED: a save of a chosen layout reads back the same.
        // RED WHEN the save drops the key.
        {
            AppConfig in;
            in.mapListColumns = "altitude,callsign,id,-speed,-course,-distance,-bearing,-seen,note,-vertical_rate,-selected_altitude,-selected_heading";
            CHECK(ConfigStore::save(path, in, err));
            AppConfig back;
            CHECK(ConfigStore::load(path, back, err));
            CHECK(back.mapListColumns == in.mapListColumns);
        }

        // A FILE THAT PREDATES IT gets the default, even into an object that
        // held a choice before the load.
        out.mapListColumns = chosen;
        CHECK(writeText(path, "{\"mode\":\"AM\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mapListColumns.empty());

        // A value of the wrong type is ignored and the default stands.
        CHECK(writeText(path, "{\"mapListColumns\":42}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mapListColumns.empty());

        // SANITISED ON LOAD: a hidden Callsign is shown again, an unknown name
        // (a newer build's) is kept at the end, junk is dropped, the columns the
        // file did not name come back with their default tick. RED WHEN the load
        // stores the raw text.
        CHECK(writeText(path, "{\"mapListColumns\":\"-callsign,id,squawk,<junk>,altitude\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mapListColumns == "callsign,id,altitude,-speed,-course,-distance,-bearing,-seen,note,-vertical_rate,-selected_altitude,-selected_heading,squawk");

        // A choice spelled out exactly as the default is stored as the default.
        CHECK(writeText(path, "{\"mapListColumns\":\"callsign,id,-altitude,-speed,-course,-distance,-bearing,-seen,note\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mapListColumns.empty());

        // STARTUP STATE LEAVES IT.
        AppConfig keep;
        keep.mapListColumns = chosen;
        CHECK(cascade::core::startupState(keep).mapListColumns == chosen);
    }

    // --- the two bookmark spectrum switches (documented in config.hpp,
    // 0.99.54) --------------------------------------------------------------
    //
    // bookmarkMarkers had NO config field at all before this - AppWindow's
    // bookmarkMarkers_ was a plain member, so "On the spectrum" reset to on
    // at every launch no matter what the user last chose. bookmarkStackNames
    // is new outright ("Stack close names": an Italian user asked to read
    // both of two bookmarks whose names would otherwise touch). Same shape
    // of test as the map trail switches just above, on purpose - it is the
    // same fault.
    {
        const std::string path = p("bookmark_markers.json");
        AppConfig out;
        std::string err;

        // BOTH DEFAULT ON: the markers were already the shipped behaviour and
        // stacking is what was asked for, so a config that has never heard of
        // either key should get both.
        const AppConfig d;
        CHECK(d.bookmarkMarkers);
        CHECK(d.bookmarkStackNames);

        // READ FROM THE FILE - the only way to prove a bool defaulting true
        // came off disk rather than out of the struct's own default. RED WHEN
        // either getBool is dropped.
        CHECK(writeText(path, "{\"bookmarkMarkers\":false,"
                              "\"bookmarkStackNames\":false}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(err.empty());
        CHECK(!out.bookmarkMarkers);
        CHECK(!out.bookmarkStackNames);

        // INDEPENDENT of one another: "no markers at all" and "one row
        // instead of three" are different questions, and a save that wired
        // one key to both fields must not pass.
        CHECK(writeText(path, "{\"bookmarkMarkers\":true,"
                              "\"bookmarkStackNames\":false}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.bookmarkMarkers);
        CHECK(!out.bookmarkStackNames);
        CHECK(writeText(path, "{\"bookmarkMarkers\":false,"
                              "\"bookmarkStackNames\":true}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.bookmarkMarkers);
        CHECK(out.bookmarkStackNames);

        // A file that predates them - the ordinary upgrade - gets both.
        CHECK(writeText(path, "{\"mode\":\"AM\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.bookmarkMarkers);
        CHECK(out.bookmarkStackNames);
    }

    // --- the radar scope's mode and range (documented in config.hpp) ----------
    //
    // The range is the interesting half. Everything the scope draws is derived
    // from it - four ring radii, four ring labels and the corner readout - so a
    // value that is not on the ladder in gui/scope_view.hpp would reach the
    // renderer as a scale nobody chose and nobody could reproduce. The file is
    // hand-editable, which makes this sanitizer the only thing standing between
    // a typo and that state.
    {
        const std::string path = p("scope.json");
        AppConfig out;
        std::string err;

        // OFF, AND 200 NM. Off because a new install needs the receiver's own
        // controls first and because the scope is empty with no aircraft source
        // installed; 200 NM because a good ADS-B site hears 200-250, so it
        // opens showing everything the receiver can realistically reach.
        const AppConfig d;
        CHECK(d.scopeMode == false);
        CHECK(d.scopeRangeNm == 200);

        // READ FROM THE FILE. For a bool defaulting false this can only be
        // proved by writing true, and for the range by writing something that
        // is not the default. RED WHEN either getter is dropped: load()
        // assigns defaults before it parses, so a missing read leaves exactly
        // the values asserted above.
        CHECK(writeText(path, "{\"scopeMode\":true,\"scopeRangeNm\":25}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(err.empty());
        CHECK(out.scopeMode);
        CHECK(out.scopeRangeNm == 25);

        // ...and the mode reads false from the file too, so a getter wired to a
        // constant is caught in both directions.
        CHECK(writeText(path, "{\"scopeMode\":false,\"scopeRangeNm\":400}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.scopeMode);
        CHECK(out.scopeRangeNm == 400);

        // EVERY LEGAL VALUE SURVIVES UNTOUCHED. A sanitizer that "corrected" a
        // range the user actually selected would be worse than none.
        const int legal[] = {10, 25, 50, 100, 200, 400};
        for (int nm : legal) {
            CHECK(writeText(path, "{\"scopeRangeNm\":" + std::to_string(nm) + "}\n"));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            if (out.scopeRangeNm != nm) {
                std::printf("  (legal range moved: %d -> %d)\n", nm, out.scopeRangeNm);
            }
            CHECK(out.scopeRangeNm == nm);
        }

        // ANYTHING ELSE SNAPS TO THE NEAREST LEGAL VALUE - not to the default,
        // which would throw away what an almost-right edit was reaching for,
        // and not to the next one up, which would silently widen the scope. The
        // tie cases (75, 150, 300) go to the SMALLER range, which is the
        // documented rule: a scope set tighter still draws everything inside it
        // correctly, where one set longer claims reach nobody asked for.
        struct RangeCase { int wrote; int want; const char* why; };
        const RangeCase snap[] = {
            {0, 10, "zero, below the ladder"},
            {-40, 10, "negative, below the ladder"},
            {17, 10, "just below the 10/25 midpoint"},
            {18, 25, "just above the 10/25 midpoint"},
            {75, 50, "exactly between 50 and 100 - ties go smaller"},
            {150, 100, "exactly between 100 and 200 - ties go smaller"},
            {173, 200, "a plausible hand-edit, nearest is 200"},
            {300, 200, "exactly between 200 and 400 - ties go smaller"},
            {600, 400, "exactly between 400 and 800 - ties go smaller"},
            {999, 800, "nearest is 800, since 0.78.0 put it on the ladder"},
            {1200, 800, "exactly between 800 and 1600 - ties go smaller"},
            {5000, 1600, "above the ladder"},
            // A hand-edit large enough to overflow int arithmetic if the scan
            // subtracted in int rather than in long long. RED WHEN it does:
            // on this compiler the failure is a wrong answer, not a crash.
            {2000000000, 1600, "near INT_MAX"},
            {-2000000000, 10, "near INT_MIN"},
        };
        for (const RangeCase& c : snap) {
            CHECK(writeText(path, "{\"scopeRangeNm\":" + std::to_string(c.wrote) + "}\n"));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            if (out.scopeRangeNm != c.want) {
                std::printf("  (case: %s, wrote %d, wanted %d, got %d)\n", c.why, c.wrote,
                            c.want, out.scopeRangeNm);
            }
            CHECK(out.scopeRangeNm == c.want);
        }

        // A file that predates both keys - the ordinary upgrade - gets the
        // defaults, and in particular does NOT get a mode nobody switched on.
        CHECK(writeText(path, "{\"mode\":\"AM\"}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.scopeMode);
        CHECK(out.scopeRangeNm == 200);

        // --- THE AIRCRAFT ICON SIZE (0.99.25) ------------------------------
        //
        // Pixels across on every map and the radar scope. 48 is the owner's
        // standard, 16..96 the range - the same numbers
        // gui::clampAircraftIconPx uses, which test_aircraft_icons pins from
        // the other side. RED WHEN the getter, the clamp or the default moves.
        {
            const AppConfig fresh;
            CHECK(fresh.aircraftIconPx == 48);
            CHECK(fresh.mapTrailWidthPx == 4);
            // THE TRAIL WIDTH: read, and clamped to 1..96 on load.
            struct WCase { const char* json; int want; };
            const WCase widths[] = {
                {"{\"mapTrailWidthPx\":20}", 20}, {"{\"mapTrailWidthPx\":0}", 1},
                {"{\"mapTrailWidthPx\":500}", 96}, {"{\"mode\":\"AM\"}", 4},
            };
            for (const WCase& w : widths) {
                CHECK(writeText(path, std::string(w.json) + "\n"));
                out = junkConfig();
                CHECK(ConfigStore::load(path, out, err));
                CHECK(out.mapTrailWidthPx == w.want);
            }
            struct IconCase { const char* json; int want; };
            const IconCase icons[] = {
                {"{\"aircraftIconPx\":40}", 40},
                {"{\"aircraftIconPx\":16}", 16},
                {"{\"aircraftIconPx\":96}", 96},
                {"{\"aircraftIconPx\":15}", 16},
                {"{\"aircraftIconPx\":97}", 96},
                {"{\"aircraftIconPx\":-5}", 16},
                {"{\"aircraftIconPx\":2000000000}", 96},
                {"{\"mode\":\"AM\"}", 48},  // a file from before the setting
            };
            for (const IconCase& c : icons) {
                CHECK(writeText(path, std::string(c.json) + "\n"));
                out = junkConfig();
                CHECK(ConfigStore::load(path, out, err));
                if (out.aircraftIconPx != c.want) {
                    std::printf("  (icon size: %s gave %d, wanted %d)\n", c.json,
                                out.aircraftIconPx, c.want);
                }
                CHECK(out.aircraftIconPx == c.want);
            }
        }

        // --- THE DEMOD SCOPE'S THREE LADDER INDICES ------------------------
        //
        // Every one of them indexes a constant array in gui/demod_scope.hpp,
        // so an unclamped value from a hand-edited file is not a wrong setting
        // - it is a read past the end of kScopeTimebaseMs or kScopeGainPerDiv,
        // in a release build, on the first frame the page draws. Both ends of
        // each ladder, and a value far outside it.
        CHECK(writeText(path,
                        "{\"demodScopeSignal\":99,\"demodScopeTimebase\":99,"
                        "\"demodScopeGain\":99}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        // OUT OF RANGE CLAMPS TO VECTOR, and this used to be written as
        // "kScopeSignalCount - 1" - which passed only because Vector happened
        // to be the last position. It is not any more: MPX is, and MPX is the
        // one position that does not always exist (it needs WFM), so clamping
        // a hand-edited config onto it would open the scope on a signal that
        // may not be there. The rule the code actually follows is the right
        // one and this expectation is now written to say so.
        CHECK(out.demodScopeSignal == static_cast<int>(cascade::gui::ScopeSignal::Vector));
        CHECK(out.demodScopeTimebase == cascade::gui::kScopeTimebaseCount - 1);
        CHECK(out.demodScopeGain == cascade::gui::kScopeGainCount - 1);
        CHECK(writeText(path,
                        "{\"demodScopeSignal\":-99,\"demodScopeTimebase\":-99,"
                        "\"demodScopeGain\":-99}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.demodScopeSignal == 0);
        CHECK(out.demodScopeTimebase == 0);
        CHECK(out.demodScopeGain == 0);
        // A legal position is NOT "corrected" - the sanitizer must not take a
        // setting the user actually selected and move it.
        CHECK(writeText(path,
                        "{\"demodScopeSignal\":2,\"demodScopeTimebase\":4,"
                        "\"demodScopeGain\":3,\"demodScopeAutoGain\":false,"
                        "\"demodScopeDisplay\":1}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.demodScopeSignal == 2);
        CHECK(out.demodScopeTimebase == 4);
        CHECK(out.demodScopeGain == 3);
        CHECK(!out.demodScopeAutoGain);
        CHECK(out.demodScopeDisplay == 1);  // AVG, read from the file
        // THE DISPLAY MODE IS CLAMPED TO THE LIVE TRACE, never to a mode that
        // does not exist. RED WHEN the clamp is dropped.
        for (const char* bad : {"{\"demodScopeDisplay\":3}\n", "{\"demodScopeDisplay\":-1}\n",
                                "{\"demodScopeDisplay\":2000000000}\n"}) {
            CHECK(writeText(path, bad));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.demodScopeDisplay == 0);
        }
        // And a file that predates the whole page opens with it shut, at the
        // defaults, with the auto attenuator on.
        CHECK(writeText(path, "{\"mode\":\"AM\"}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.demodScopeOpen);
        CHECK(out.demodScopeSignal == 0);
        CHECK(out.demodScopeTimebase == 3);
        CHECK(out.demodScopeGain == 5);
        CHECK(out.demodScopeAutoGain);
        CHECK(out.demodScopeDisplay == 0);

        // A WRONG-TYPED VALUE IS TREATED AS ABSENT, the same rule every other
        // field here follows: one hand-edited mistake must not wipe the rest of
        // the settings. The range still comes out on the ladder, because the
        // default it falls back to is on it.
        CHECK(writeText(path, "{\"scopeMode\":\"yes\",\"scopeRangeNm\":\"200\"}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(err.empty());
        CHECK(!out.scopeMode);
        CHECK(out.scopeRangeNm == 200);

        // And both survive a full save/load roundtrip, which is the actual
        // promise: a user who left the application showing a 50 NM scope is
        // looking at a 50 NM scope when they open it again.
        AppConfig in;
        in.schemaVersion = 1;
        in.scopeMode = true;
        in.scopeRangeNm = 50;
        const std::string rt = p("scope_roundtrip.json");
        CHECK(ConfigStore::save(rt, in, err));
        out = junkConfig();
        CHECK(ConfigStore::load(rt, out, err));
        CHECK(out.scopeMode);
        CHECK(out.scopeRangeNm == 50);
    }

    // --- map window geometry (documented in config.hpp) -----------------------
    {
        const std::string path = p("map_window.json");
        AppConfig out;
        std::string err;

        // Nothing saved is the default, and is what makes the window fall back
        // to a size derived from the monitor instead of a fixed constant.
        const AppConfig d;
        CHECK(d.mapWindowWidth == 0);
        CHECK(d.mapWindowHeight == 0);
        CHECK(d.mapWindowX == 0);
        CHECK(d.mapWindowY == 0);

        // A plausible rectangle survives untouched, negative coordinates
        // included: a monitor to the left of the primary one is ordinary.
        CHECK(writeText(path, "{\"mapWindowWidth\":1600,\"mapWindowHeight\":1000,"
                              "\"mapWindowX\":-1920,\"mapWindowY\":0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mapWindowWidth == 1600);
        CHECK(out.mapWindowHeight == 1000);
        CHECK(out.mapWindowX == -1920);
        CHECK(out.mapWindowY == 0);

        // The extremes of the documented range are IN range, not out of it.
        CHECK(writeText(path, "{\"mapWindowWidth\":320,\"mapWindowHeight\":320,"
                              "\"mapWindowX\":-16384,\"mapWindowY\":16384}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.mapWindowWidth == 320);
        CHECK(out.mapWindowHeight == 320);
        CHECK(out.mapWindowX == -16384);
        CHECK(out.mapWindowY == 16384);

        // Absurd values are REJECTED AS A RECTANGLE: one bad component takes
        // all four with it, because half a rectangle is not a rectangle the
        // user chose. Each case below breaks exactly one component and asserts
        // the other three went too.
        struct Case { const char* json; const char* why; };
        const Case bad[] = {
            {"{\"mapWindowWidth\":0,\"mapWindowHeight\":900,\"mapWindowX\":10,"
             "\"mapWindowY\":10}", "width unset but height set"},
            {"{\"mapWindowWidth\":900,\"mapWindowHeight\":0,\"mapWindowX\":10,"
             "\"mapWindowY\":10}", "height unset but width set"},
            {"{\"mapWindowWidth\":319,\"mapWindowHeight\":900,\"mapWindowX\":10,"
             "\"mapWindowY\":10}", "width below the minimum"},
            {"{\"mapWindowWidth\":900,\"mapWindowHeight\":319,\"mapWindowX\":10,"
             "\"mapWindowY\":10}", "height below the minimum"},
            {"{\"mapWindowWidth\":-800,\"mapWindowHeight\":900,\"mapWindowX\":10,"
             "\"mapWindowY\":10}", "negative width"},
            {"{\"mapWindowWidth\":16385,\"mapWindowHeight\":900,\"mapWindowX\":10,"
             "\"mapWindowY\":10}", "width past the maximum"},
            {"{\"mapWindowWidth\":900,\"mapWindowHeight\":100000,\"mapWindowX\":10,"
             "\"mapWindowY\":10}", "height past the maximum"},
            {"{\"mapWindowWidth\":900,\"mapWindowHeight\":700,\"mapWindowX\":16385,"
             "\"mapWindowY\":10}", "x past the maximum"},
            {"{\"mapWindowWidth\":900,\"mapWindowHeight\":700,\"mapWindowX\":10,"
             "\"mapWindowY\":-16385}", "y past the minimum"},
        };
        for (const Case& c : bad) {
            CHECK(writeText(path, std::string(c.json) + "\n"));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            // Reported with the reason so a failure names the case.
            if (out.mapWindowWidth != 0 || out.mapWindowHeight != 0 ||
                out.mapWindowX != 0 || out.mapWindowY != 0) {
                std::printf("  (case: %s)\n", c.why);
            }
            CHECK(out.mapWindowWidth == 0);
            CHECK(out.mapWindowHeight == 0);
            CHECK(out.mapWindowX == 0);
            CHECK(out.mapWindowY == 0);
        }

        // These four keys are LEGACY, and their write rule was REFINED after
        // review (the earlier expectation here — "never written" — was
        // provably wrong): migration into a mapPages entry happens only when
        // a track-capable plugin creates a page, so a plugin-less launch that
        // saved without these keys destroyed the user's old map rectangle one
        // session before it could ever be inherited. The contract now: the
        // legacy keys are WRITTEN THROUGH while mapPages is still empty, and
        // the first real page entry retires them. Both halves are asserted,
        // because either alone can rot: keep-while-unspent is what the review
        // demanded, drop-once-spent is what stops the keys living for ever.
        AppConfig in;
        in.schemaVersion = 1;
        in.mapWindowWidth = 1570;
        in.mapWindowHeight = 1020;
        in.mapWindowX = 1226;
        in.mapWindowY = 169;

        // Unspent seed (no pages): the rectangle must survive a roundtrip.
        const std::string rt = p("map_window_roundtrip.json");
        CHECK(ConfigStore::save(rt, in, err));
        out = junkConfig();
        CHECK(ConfigStore::load(rt, out, err));
        CHECK(out.mapWindowWidth == 1570);
        CHECK(out.mapWindowHeight == 1020);
        CHECK(out.mapWindowX == 1226);
        CHECK(out.mapWindowY == 169);

        // Spent seed (a page exists): the legacy keys are retired. The
        // raw-text check is the half a load alone cannot prove — absent keys
        // and present-but-zero keys load identically.
        in.mapPages = {{"ADS-B", 1, 2, 300, 200, true}};
        const std::string rt2 = p("map_window_retired.json");
        CHECK(ConfigStore::save(rt2, in, err));
        CHECK(readAll(rt2).find("mapWindowWidth") == std::string::npos);
        CHECK(readAll(rt2).find("mapWindowHeight") == std::string::npos);
        CHECK(readAll(rt2).find("mapWindowX") == std::string::npos);
        CHECK(readAll(rt2).find("mapWindowY") == std::string::npos);
        out = junkConfig();
        CHECK(ConfigStore::load(rt2, out, err));
        CHECK(out.mapWindowWidth == 0);
        CHECK(out.mapWindowHeight == 0);
    }

    // --- per-plugin map pages (documented in config.hpp) ----------------------
    {
        const std::string path = p("map_pages.json");
        AppConfig out;
        std::string err;

        // No pages is the default: a first run has no windows to restore.
        CHECK(AppConfig{}.mapPages.empty());

        // A plausible list survives untouched — order, rectangles (negative x
        // included) and both values of the open flag.
        CHECK(writeText(
            path,
            "{\"mapPages\":[{\"plugin\":\"ADS-B\",\"x\":-1600,\"y\":42,"
            "\"width\":1234,\"height\":987,\"open\":true},"
            "{\"plugin\":\"Satellite Tracker\",\"x\":64,\"y\":128,"
            "\"width\":800,\"height\":600,\"open\":false}]}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        const std::vector<AppConfig::MapPage> expectPlausible = {
            {"ADS-B", -1600, 42, 1234, 987, true},
            {"Satellite Tracker", 64, 128, 800, 600, false}};
        CHECK(out.mapPages == expectPlausible);

        // Hygiene, all in one file: a bad rectangle zeroes ONLY that entry's
        // rectangle — the entry itself, with its plugin name and open flag,
        // survives and falls back to default placement; an entry with an
        // empty plugin name is dropped (it can never match a plugin); a
        // duplicate keeps the first, so which entry restores a page's
        // geometry cannot depend on file order luck; and a non-object
        // element is skipped rather than taking the list with it.
        CHECK(writeText(
            path,
            "{\"mapPages\":[{\"plugin\":\"ADS-B\",\"x\":10,\"y\":10,"
            "\"width\":319,\"height\":600,\"open\":true},"
            "{\"plugin\":\"\",\"x\":10,\"y\":10,\"width\":900,\"height\":600},"
            "{\"plugin\":\"ADS-B\",\"x\":5,\"y\":5,\"width\":800,"
            "\"height\":500,\"open\":false},"
            "7,"
            "{\"plugin\":\"AIS\",\"x\":20,\"y\":30,\"width\":900,"
            "\"height\":700,\"open\":false}]}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        const std::vector<AppConfig::MapPage> expectHygiene = {
            {"ADS-B", 0, 0, 0, 0, true}, {"AIS", 20, 30, 900, 700, false}};
        CHECK(out.mapPages == expectHygiene);

        // And the full roundtrip, which is the actual promise: a rectangle
        // the user dragged a page to must outlive the process.
        AppConfig in;
        in.schemaVersion = 1;
        in.mapPages = {{"POCSAG", 1226, 169, 1570, 1020, true}};
        const std::string rt = p("map_pages_roundtrip.json");
        CHECK(ConfigStore::save(rt, in, err));
        out = junkConfig();
        CHECK(ConfigStore::load(rt, out, err));
        CHECK(out.mapPages == in.mapPages);

        // THE CAP IS REAL, NOT DECORATIVE. kMaxMapPages bounds what a config
        // file can make the loader hold; until this block, no input in the
        // suite ever exceeded it, so deleting the cap was behaviourally
        // invisible to every test - the definition of a guard that is not
        // guarded. 80 entries in, exactly kMaxMapPages survive, in file
        // order, and the last kept one is the boundary entry.
        {
            std::string big = "{\"mapPages\":[";
            for (int pageNo = 0; pageNo < 80; ++pageNo) {
                if (pageNo != 0) { big += ","; }
                big += "{\"plugin\":\"P" + std::to_string(pageNo) +
                       "\",\"x\":1,\"y\":2,\"width\":300,\"height\":200,"
                       "\"open\":true}";
            }
            big += "]}\n";
            const std::string capPath = p("map_pages_cap.json");
            CHECK(writeText(capPath, big));
            out = junkConfig();
            CHECK(ConfigStore::load(capPath, out, err));
            CHECK(out.mapPages.size() == AppConfig::kMaxMapPages);
            CHECK(out.mapPages.front().plugin == "P0");
            CHECK(out.mapPages.back().plugin ==
                  "P" + std::to_string(AppConfig::kMaxMapPages - 1));
        }
    }

    // --- the receiver's own position (documented in config.hpp) ---------------
    {
        const std::string path = p("rx_position.json");
        AppConfig out;
        std::string err;

        // Unset is the default, and unset is what makes every distance and
        // bearing say "no RX" instead of measuring from the Gulf of Guinea.
        const AppConfig d;
        CHECK(d.rxPositionSet == false);
        CHECK(d.rxLatDeg == 0.0);
        CHECK(d.rxLonDeg == 0.0);

        // A real position survives untouched, negative longitude included.
        CHECK(writeText(path, "{\"rxPositionSet\":true,\"rxLatDeg\":53.480759,"
                              "\"rxLonDeg\":-2.242631}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.rxPositionSet);
        CHECK(out.rxLatDeg == 53.480759);
        CHECK(out.rxLonDeg == -2.242631);

        // THE ORIGIN IS NOT A RECEIVER. Until 0.78.0 this block asserted the
        // opposite - that 0,0 with the flag set is a place on the equator at
        // the prime meridian and must load as SET, the flag rather than a
        // sentinel saying whether it is meant. That reasoning was sound and
        // the outcome was not: a real user's scope was found measuring from
        // the Gulf of Guinea with the view dragged to Liverpool, the pair
        // having been applied from a control whose fields still read 0.00000.
        // The one receiver that could honestly sit at 0,0 is a buoy. So the
        // pair now loads as UNSET, which is what puts the one-click position
        // offers back in front of the user who has it. RED WHEN the sanitizer
        // goes back to the plain range test.
        CHECK(writeText(path,
                        "{\"rxPositionSet\":true,\"rxLatDeg\":0,\"rxLonDeg\":0}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.rxPositionSet);
        CHECK(out.rxLatDeg == 0.0);
        CHECK(out.rxLonDeg == 0.0);
        // A position on one axis of the origin is still a place: the equator
        // off Ghana, or the prime meridian through Greenwich, are legal.
        CHECK(writeText(path,
                        "{\"rxPositionSet\":true,\"rxLatDeg\":0,\"rxLonDeg\":-1.5}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.rxPositionSet);
        CHECK(out.rxLonDeg == -1.5);
        CHECK(writeText(path,
                        "{\"rxPositionSet\":true,\"rxLatDeg\":51.48,\"rxLonDeg\":0}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.rxPositionSet);
        CHECK(out.rxLatDeg == 51.48);

        // The extremes of the documented range are IN range: the poles and the
        // antimeridian are legal positions, not rounding slop.
        const char* edges[] = {
            "{\"rxPositionSet\":true,\"rxLatDeg\":90,\"rxLonDeg\":180}",
            "{\"rxPositionSet\":true,\"rxLatDeg\":-90,\"rxLonDeg\":-180}",
        };
        for (const char* e : edges) {
            CHECK(writeText(path, std::string(e) + "\n"));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.rxPositionSet);
            CHECK(std::fabs(out.rxLatDeg) == 90.0);
            CHECK(std::fabs(out.rxLonDeg) == 180.0);
        }

        // OUT OF RANGE DISCARDS THE WHOLE POSITION, the same rule the map
        // rectangle follows: half a position clamped to a place nobody chose
        // would still be a place the coverage map measured from.
        struct RxCase { const char* json; const char* why; };
        const RxCase bad[] = {
            {"{\"rxPositionSet\":true,\"rxLatDeg\":90.001,\"rxLonDeg\":0}",
             "latitude past the north pole"},
            {"{\"rxPositionSet\":true,\"rxLatDeg\":-90.001,\"rxLonDeg\":0}",
             "latitude past the south pole"},
            {"{\"rxPositionSet\":true,\"rxLatDeg\":91,\"rxLonDeg\":0}",
             "latitude well out of range"},
            {"{\"rxPositionSet\":true,\"rxLatDeg\":0,\"rxLonDeg\":180.001}",
             "longitude past the antimeridian, east"},
            {"{\"rxPositionSet\":true,\"rxLatDeg\":0,\"rxLonDeg\":-180.001}",
             "longitude past the antimeridian, west"},
            {"{\"rxPositionSet\":true,\"rxLatDeg\":0,\"rxLonDeg\":360}",
             "longitude in 0..360 form, which this field is not"},
            // Coordinates without the flag are not a position either: nothing
            // set them, so nothing may read them.
            {"{\"rxPositionSet\":false,\"rxLatDeg\":53.48,\"rxLonDeg\":-2.24}",
             "coordinates present but the flag says unset"},
        };
        for (const RxCase& c : bad) {
            CHECK(writeText(path, std::string(c.json) + "\n"));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            if (out.rxPositionSet || out.rxLatDeg != 0.0 || out.rxLonDeg != 0.0) {
                std::printf("  (case: %s)\n", c.why);
            }
            CHECK(!out.rxPositionSet);
            CHECK(out.rxLatDeg == 0.0);
            CHECK(out.rxLonDeg == 0.0);
        }

        // A COORDINATE THAT OVERFLOWS A DOUBLE never reaches the range check at
        // all: JSON has no infinity, so nlohmann refuses the literal and the
        // whole file is corrupt. Asserted here rather than left as a case in
        // the table above, because "load fails and every field defaults" is a
        // different outcome from "this one position was discarded" — and it is
        // the outcome that makes an isfinite() test on these two fields
        // unreachable from a file, which is why the sanitizer states its range
        // POSITIVELY (a NaN fails `lat >= -90` without a separate test for it).
        const char* overflow[] = {
            "{\"rxPositionSet\":true,\"rxLatDeg\":51.5,\"rxLonDeg\":1e400}",
            "{\"rxPositionSet\":true,\"rxLatDeg\":-1e400,\"rxLonDeg\":0}",
        };
        for (const char* o : overflow) {
            CHECK(writeText(path, std::string(o) + "\n"));
            out = junkConfig();
            CHECK(!ConfigStore::load(path, out, err));
            CHECK(!err.empty());
            CHECK(!out.rxPositionSet);
            CHECK(out.rxLatDeg == 0.0);
            CHECK(out.rxLonDeg == 0.0);
        }

        // And a set position survives a full save/load roundtrip, which is the
        // actual promise: the antenna has not moved, so neither has the number.
        AppConfig in;
        in.schemaVersion = 1;
        in.rxPositionSet = true;
        in.rxLatDeg = -33.865143;
        in.rxLonDeg = 151.209900;
        const std::string rt = p("rx_position_roundtrip.json");
        CHECK(ConfigStore::save(rt, in, err));
        out = junkConfig();
        CHECK(ConfigStore::load(rt, out, err));
        CHECK(out.rxPositionSet);
        CHECK(out.rxLatDeg == -33.865143);
        CHECK(out.rxLonDeg == 151.209900);
    }

    // --- the GPS port and baud (documented in config.hpp) ----------------------
    // Sanitised by the PORT LAYER'S rules (core/serial_port.hpp), not by a
    // copy of them here: this block pins that the config store actually calls
    // them, with one case per rule, so a load path that stopped sanitising -
    // or grew its own second copy of a rule - goes red on the case that rule
    // owns.
    {
        const std::string path = p("gps_port.json");
        AppConfig out;
        std::string err;

        // No port chosen and 9600 are the defaults: an empty name is "none",
        // never a device somebody's hardware happens to answer on.
        const AppConfig d;
        CHECK(d.gpsPort.empty());
        CHECK(d.gpsBaud == 9600);

        // Missing keys load as the defaults, over junk.
        CHECK(writeText(path, "{\"schemaVersion\":1}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.gpsPort.empty());
        CHECK(out.gpsBaud == 9600);

        // A plain name and a listed rate survive untouched - including a
        // Linux device path, which is longer than a COM name and carries
        // slashes the sanitiser must leave alone.
        CHECK(writeText(path, "{\"gpsPort\":\"/dev/ttyUSB0\",\"gpsBaud\":4800}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.gpsPort == "/dev/ttyUSB0");
        CHECK(out.gpsBaud == 4800);

        // Every rate on the list is accepted as itself.
        for (const int baud : cascade::core::kSerialBaudRates) {
            CHECK(writeText(path, "{\"gpsBaud\":" + std::to_string(baud) + "}\n"));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.gpsBaud == baud);
        }

        // GARBAGE BAUD -> 9600. A rate the port cannot be set to is a request
        // the driver would refuse on every launch; the default is restored
        // rather than the refusal persisted. Includes the one rate that is
        // plausible (1200, an old NMEA rate) but not on the list, zero, a
        // negative, an off-by-one, and a string, which getInt treats as
        // absent and therefore as the default.
        const char* badBaud[] = {
            "{\"gpsBaud\":1200}",
            "{\"gpsBaud\":0}",
            "{\"gpsBaud\":-9600}",
            "{\"gpsBaud\":9601}",
            "{\"gpsBaud\":\"9600\"}",
        };
        for (const char* b : badBaud) {
            CHECK(writeText(path, std::string(b) + "\n"));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            if (out.gpsBaud != 9600) { std::printf("  (case: %s)\n", b); }
            CHECK(out.gpsBaud == 9600);
        }

        // A 500-CHARACTER PORT NAME is cut at the port layer's limit (64), not
        // rejected and not kept: a name that long is a hand-edit, and the
        // limit is what keeps a status line and the log's port field bounded.
        {
            const std::string longName(500, 'A');
            CHECK(writeText(path, "{\"gpsPort\":\"" + longName + "\"}\n"));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.gpsPort.size() == cascade::core::kMaxSerialPortNameChars);
            CHECK(out.gpsPort == std::string(cascade::core::kMaxSerialPortNameChars, 'A'));
        }

        // CONTROL CHARACTERS ARE STRIPPED and the remainder trimmed: a name
        // with a tab, a newline or a NUL in it is not a name any port layer
        // will open, and the printable part is what the user meant.
        CHECK(writeText(path, "{\"gpsPort\":\"  COM\\t3\\n \"}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.gpsPort == "COM3");
        // Non-ASCII goes the same way (UTF-8 bytes are all >= 0x80).
        CHECK(writeText(path, "{\"gpsPort\":\"COM\\u00e94\"}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.gpsPort == "COM4");
        // A name that is nothing but whitespace and control characters loads
        // as "no port chosen", over junk.
        CHECK(writeText(path, "{\"gpsPort\":\" \\t\\r\\n \"}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.gpsPort.empty());
        // The wrong JSON type is treated as absent: load() starts from the
        // defaults, so the field reads "no port chosen" and the junk it was
        // handed does not survive.
        CHECK(writeText(path, "{\"gpsPort\":12}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.gpsPort.empty());

        // And the pair survives a save/load roundtrip exactly, including a
        // device path with the "\\.\" spelling the port layer passes through.
        AppConfig in;
        in.schemaVersion = 1;
        in.gpsPort = "\\\\.\\COM12";
        in.gpsBaud = 115200;
        const std::string rt = p("gps_port_roundtrip.json");
        CHECK(ConfigStore::save(rt, in, err));
        out = junkConfig();
        CHECK(ConfigStore::load(rt, out, err));
        CHECK(out.gpsPort == "\\\\.\\COM12");
        CHECK(out.gpsBaud == 115200);
    }

    // --- a saved rectangle that no monitor can still show ----------------------
    // The sanitizer above passes anything inside +/-16384, which says nothing
    // about whether the DISPLAY it was saved on still exists. Measured on the
    // real application before this check existed: a config holding
    // (-1500,300) 1301x999 restored to (-1282,300) - 19 px of window on
    // screen - and (-16000,-16000) restored to (-1282,-980), where the only
    // on-screen part is the 19x19 resize grip, the title bar is off the top,
    // and the map cannot be reached at all.
    {
        using cascade::gui::ScreenRect;
        using cascade::gui::mapGeometryOnScreen;

        // The machine this was reproduced on: one 5120x1440 display with a
        // 48 px taskbar.
        const std::vector<ScreenRect> one{{0.0f, 0.0f, 5120.0f, 1392.0f}};

        // The ordinary case: a window the user placed and left.
        CHECK(mapGeometryOnScreen(1174, 117, 1120, 930, one));
        CHECK(mapGeometryOnScreen(0, 0, 1120, 930, one));

        // The two measured failures, both refused.
        CHECK(!mapGeometryOnScreen(-1500, 300, 1301, 999, one));
        CHECK(!mapGeometryOnScreen(-16000, -16000, 1301, 999, one));

        // A TITLE BAR OFF THE TOP is unreachable even though most of the
        // window is on screen: an ImGui window is dragged by its title bar,
        // and the resize grip in the far corner can only resize.
        CHECK(!mapGeometryOnScreen(500, -40, 1120, 930, one));
        // One pixel of bar showing is not a bar.
        CHECK(!mapGeometryOnScreen(500, -29, 1120, 930, one));
        // The whole bar showing is.
        CHECK(mapGeometryOnScreen(500, 0, 1120, 930, one));

        // Horizontally: a sliver is refused, a grabbable width is kept. The
        // boundary is the documented 120 px.
        CHECK(!mapGeometryOnScreen(-1181, 100, 1200, 900, one));  // 19 px showing
        CHECK(!mapGeometryOnScreen(-1081, 100, 1200, 900, one));  // 119 px
        CHECK(mapGeometryOnScreen(-1080, 100, 1200, 900, one));   // 120 px
        // And off the right-hand end, which the ordinary "x >= 0" check misses.
        CHECK(!mapGeometryOnScreen(5101, 100, 1200, 900, one));   // 19 px
        CHECK(mapGeometryOnScreen(5000, 100, 1200, 900, one));    // 120 px

        // A SECOND MONITOR TO THE LEFT is the case a naive "must be positive"
        // rule would wrongly reject - and the same rectangle must be refused
        // once that monitor is gone. This pair is the whole point of taking
        // the monitor list as an argument.
        const std::vector<ScreenRect> two{{-1920.0f, 0.0f, 1920.0f, 1032.0f},
                                          {0.0f, 0.0f, 5120.0f, 1392.0f}};
        CHECK(mapGeometryOnScreen(-1500, 300, 1301, 999, two));
        CHECK(!mapGeometryOnScreen(-1500, 300, 1301, 999, one));

        // Degenerate inputs are refused rather than trusted: a zero or
        // negative size is not a window, and no monitors at all means there is
        // nothing to be reachable on.
        CHECK(!mapGeometryOnScreen(100, 100, 0, 900, one));
        CHECK(!mapGeometryOnScreen(100, 100, 1200, 0, one));
        CHECK(!mapGeometryOnScreen(100, 100, -1200, -900, one));
        CHECK(!mapGeometryOnScreen(100, 100, 1200, 900, {}));

        // A window SHORTER than a title bar cannot hide behind the strip
        // clamp: the config sanitizer's 320 px minimum makes this unreachable
        // in practice, and it is asserted so a future minimum cannot quietly
        // make a 10 px window "reachable".
        CHECK(!mapGeometryOnScreen(100, 100, 1200, 10, one));
    }

    // --- a saved rectangle that DOES NOT FIT WHERE IT SITS --------------------
    // Reachability is not the only thing a restored rectangle can get wrong. A
    // geometry saved on a taller or wider display comes back with its bottom -
    // and the resize grip with it - off the screen: draggable by the title bar,
    // impossible to shrink, and written back oversized on every frame.
    //
    // WHAT FITS, NOT A SHARE OF THE MONITOR. The first attempt reused
    // kMapWorkAreaShare (the DEFAULT size's 85%) as the limit, which shrank
    // windows that were entirely on screen and perfectly usable: measured on
    // the application, a saved 1120x1300 at 600,60 - bottom 1360 inside a 1392
    // px work area - was restored as 1120x1183 and the 1183 written back to the
    // config, so a chosen height could not survive a restart.
    {
        using cascade::gui::ScreenRect;
        using cascade::gui::mapClampRestoredSize;
        using cascade::gui::mapReachableMonitor;

        // The machine this was reproduced on, again: 5120x1440 with a 48 px
        // taskbar, so the work area ends at x 5120, y 1392.
        const std::vector<ScreenRect> one{{0.0f, 0.0f, 5120.0f, 1392.0f}};

        // A rectangle that already fits is left exactly alone.
        int w = 1120;
        int h = 930;
        mapClampRestoredSize(1174, 117, w, h, one);
        CHECK(w == 1120);
        CHECK(h == 930);

        // THE REGRESSION: a tall window that still ends above the taskbar is
        // the user's own choice and survives the restore untouched. 60 + 1300
        // = 1360 <= 1392, so nothing here is off the screen.
        w = 1120;
        h = 1300;
        mapClampRestoredSize(600, 60, w, h, one);
        CHECK(w == 1120);
        CHECK(h == 1300);

        // Saved on a 4K panel, reopened here: the bottom would fall past the
        // work area, so the height comes down to exactly what is left below
        // the window's own top (1392 - 117), and the width, which fits, does
        // not move.
        w = 1120;
        h = 1350;
        mapClampRestoredSize(1174, 117, w, h, one);
        CHECK(w == 1120);
        CHECK(h == 1275);

        // Too wide as well, from a wider desktop - and measured from where the
        // window sits, not from the origin: at x 400 there are 4720 px of work
        // area to the right of it, and at y 200 there are 1192 below.
        w = 5000;
        h = 1300;
        mapClampRestoredSize(400, 200, w, h, one);
        CHECK(w == 4720);
        CHECK(h == 1192);

        // The same size at the origin fits the screen whole, so it is NOT
        // touched - which is the case the 85% share used to shrink for no
        // reason at all.
        w = 5000;
        h = 1300;
        mapClampRestoredSize(0, 0, w, h, one);
        CHECK(w == 5000);
        CHECK(h == 1300);

        // A WINDOW PARKED WITH ONLY ITS TITLE BAR SHOWING is not shrunk to a
        // sliver. What fits below y 1362 is 30 px; restoring a 30 px window -
        // and saving it - would destroy the geometry outright, so the
        // sanitizer's own minimum is the floor and a little overhang is kept.
        w = 1120;
        h = 900;
        mapClampRestoredSize(600, 1362, w, h, one);
        CHECK(w == 1120);
        CHECK(h == AppConfig::kMapWindowMinPx);

        // THE MONITOR IT LANDED ON IS THE ONE THAT DECIDES, not the largest
        // one attached: a window whose title bar is on the small left-hand
        // display is measured against that display's edges even though a much
        // bigger one is plugged in beside it.
        const std::vector<ScreenRect> two{{-1920.0f, 0.0f, 1920.0f, 1032.0f},
                                          {0.0f, 0.0f, 5120.0f, 1392.0f}};
        CHECK(mapReachableMonitor(-1500, 300, 1301, 999, two) == 0);
        w = 1800;
        h = 999;
        mapClampRestoredSize(-1500, 300, w, h, two);
        CHECK(w == 1500);  // 0 - (-1500): the left monitor ends at x 0
        CHECK(h == 732);   // 1032 - 300
        // And the same rectangle on the big monitor is not touched.
        CHECK(mapReachableMonitor(1174, 117, 1800, 999, two) == 1);
        w = 1800;
        h = 999;
        mapClampRestoredSize(1174, 117, w, h, two);
        CHECK(w == 1800);
        CHECK(h == 999);

        // A rectangle that is not restorable at all is left untouched: the
        // caller falls back to the monitor-derived default rather than opening
        // a clamped window somewhere the user cannot reach.
        w = 1301;
        h = 999;
        mapClampRestoredSize(-16000, -16000, w, h, one);
        CHECK(w == 1301);
        CHECK(h == 999);
        CHECK(mapReachableMonitor(-16000, -16000, 1301, 999, one) == -1);

        // A work area the platform reports as empty is not reachable, so it
        // caps nothing either - which is what keeps the clamp from shrinking a
        // window to nothing on a monitor list that arrived as zeroes.
        const std::vector<ScreenRect> degenerate{{0.0f, 0.0f, 0.0f, 0.0f}};
        CHECK(mapReachableMonitor(0, 0, 1120, 930, degenerate) == -1);
        w = 1120;
        h = 930;
        mapClampRestoredSize(0, 0, w, h, degenerate);
        CHECK(w == 1120);
        CHECK(h == 930);
        // No monitors at all, same answer.
        w = 1120;
        h = 930;
        mapClampRestoredSize(0, 0, w, h, {});
        CHECK(w == 1120);
        CHECK(h == 930);
    }

    // --- the DEFAULT rectangle, position included -----------------------------
    // The default size is capped at 85% of the work area, but the default
    // POSITION was checked against nothing, so the map opened with its bottom -
    // and the resize grip in it - off the screen whenever the main window sat
    // low, and that rectangle was then persisted and restored verbatim (the
    // restore clamp above does not touch it: it is not too big, only in the
    // wrong place). Measured on the application with the main window dragged to
    // y 400: the map opened at (1248,491) 1120x1168, a bottom of 1659 against a
    // work area of 1392.
    {
        using cascade::gui::ScreenRect;
        using cascade::gui::mapPlaceDefaultRect;

        const std::vector<ScreenRect> one{{0.0f, 0.0f, 5120.0f, 1392.0f}};

        // THE REPRODUCTION, as numbers: the rectangle is moved up until it
        // ends exactly at the bottom of the work area, and keeps its size -
        // the height is what the "it needs to display without a scroller"
        // report asked for.
        float x = 1248.0f;
        float y = 491.0f;
        float w = 1120.0f;
        float h = 1168.0f;
        mapPlaceDefaultRect(x, y, w, h, one);
        CHECK_NEAR(w, 1120.0f, 0.5f);
        CHECK_NEAR(h, 1168.0f, 0.5f);
        CHECK_NEAR(x, 1248.0f, 0.5f);
        CHECK_NEAR(y, 224.0f, 0.5f);  // 1392 - 1168

        // A default that already fits is left exactly where it was asked for.
        x = 600.0f;
        y = 60.0f;
        w = 1120.0f;
        h = 1168.0f;
        mapPlaceDefaultRect(x, y, w, h, one);
        CHECK_NEAR(x, 600.0f, 0.5f);
        CHECK_NEAR(y, 60.0f, 0.5f);
        CHECK_NEAR(w, 1120.0f, 0.5f);
        CHECK_NEAR(h, 1168.0f, 0.5f);

        // Off the RIGHT-HAND end too, which is the same fault on the other
        // axis: the anchor sits 140 px inside the main window's right edge, and
        // a main window near the right of the desktop puts the map past it.
        x = 4500.0f;
        y = 100.0f;
        w = 1120.0f;
        h = 900.0f;
        mapPlaceDefaultRect(x, y, w, h, one);
        CHECK_NEAR(x, 4000.0f, 0.5f);  // 5120 - 1120
        CHECK_NEAR(y, 100.0f, 0.5f);

        // A SECOND MONITOR decides for a window that lands on it, exactly as
        // the restore clamp does: the left-hand panel is shorter, so the same
        // rectangle is pushed up further there.
        const std::vector<ScreenRect> two{{-1920.0f, 0.0f, 1920.0f, 1032.0f},
                                          {0.0f, 0.0f, 5120.0f, 1392.0f}};
        x = -1500.0f;
        y = 400.0f;
        w = 1120.0f;
        h = 900.0f;
        mapPlaceDefaultRect(x, y, w, h, two);
        CHECK_NEAR(x, -1500.0f, 0.5f);
        CHECK_NEAR(y, 132.0f, 0.5f);  // 1032 - 900

        // A rectangle BIGGER than the whole work area - only reachable through
        // the small-screen floor in mapDefaultSize - is shrunk to the work area
        // and put at its origin, rather than nudged off the top by the move.
        const std::vector<ScreenRect> tiny{{0.0f, 0.0f, 400.0f, 300.0f}};
        x = 300.0f;
        y = 300.0f;
        w = 480.0f;
        h = 360.0f;
        mapPlaceDefaultRect(x, y, w, h, tiny);
        CHECK_NEAR(w, 400.0f, 0.5f);
        CHECK_NEAR(h, 300.0f, 0.5f);
        CHECK_NEAR(x, 0.0f, 0.5f);
        CHECK_NEAR(y, 0.0f, 0.5f);

        // NO MONITOR LIST AT ALL - the headless --frames run - leaves the
        // proposal alone: inventing a screen would be worse than the anchor the
        // main viewport already agreed to.
        x = 1248.0f;
        y = 491.0f;
        w = 1120.0f;
        h = 1168.0f;
        mapPlaceDefaultRect(x, y, w, h, {});
        CHECK_NEAR(x, 1248.0f, 0.5f);
        CHECK_NEAR(y, 491.0f, 0.5f);
        CHECK_NEAR(w, 1120.0f, 0.5f);
        CHECK_NEAR(h, 1168.0f, 0.5f);
    }

    // --- P9 plugin browser settings -------------------------------------------
    {
        const std::string path = p("plugin_browser.json");

        // The default catalogue URL is PluginRepo's, not a copied literal.
        // Asserting the identity (rather than the string) is the point: two
        // copies of a security-relevant origin that can drift is the bug.
        const AppConfig d;
        CHECK(d.pluginCatalogueUrl == cascade::core::PluginRepo::defaultIndexUrl());
        CHECK(!d.pluginCatalogueUrl.empty());
        CHECK(!d.pluginBrowserOpen);  // the browser starts closed

        // An EMPTY url is a hand-edit, not "disable the catalogue": it must
        // come back as the default rather than leaving the browser pointed at
        // nothing it could ever fetch.
        CHECK(writeText(path, "{\"pluginCatalogueUrl\":\"\"}\n"));
        AppConfig out = junkConfig();
        std::string err;
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginCatalogueUrl == d.pluginCatalogueUrl);

        // A non-default https URL is kept verbatim — this is the whole point
        // of the field, and validating it a second time here would only add a
        // weaker copy of PluginRepo's rule.
        CHECK(writeText(path,
                        "{\"pluginCatalogueUrl\":\"https://mirror.example.invalid/i.json\","
                        "\"pluginBrowserOpen\":true}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginCatalogueUrl == "https://mirror.example.invalid/i.json");
        CHECK(out.pluginBrowserOpen);

        // A LOCAL path is also kept verbatim: an enterprise catalogue on a
        // share is a supported deployment, and the loader is not the place
        // that decides what a catalogue location may look like.
        CHECK(writeText(path,
                        "{\"pluginCatalogueUrl\":\"C:/deploy/foxsdr/index.json\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginCatalogueUrl == "C:/deploy/foxsdr/index.json");

        // Wrong types keep the defaults, like every other field.
        CHECK(writeText(path,
                        "{\"pluginCatalogueUrl\":42,\"pluginBrowserOpen\":\"yes\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginCatalogueUrl == d.pluginCatalogueUrl);
        CHECK(out.pluginBrowserOpen == d.pluginBrowserOpen);

        // And both survive a save/load roundtrip through a file the store
        // wrote itself (the path the app actually uses).
        AppConfig in;
        in.pluginCatalogueUrl = "\\\\corp-share\\sdr\\plugins\\index.json";
        in.pluginBrowserOpen = true;
        const std::string rt = p("plugin_browser_rt.json");
        CHECK(ConfigStore::save(rt, in, err));
        AppConfig back = junkConfig();
        CHECK(ConfigStore::load(rt, back, err));
        CHECK(back.pluginCatalogueUrl == in.pluginCatalogueUrl);
        CHECK(back.pluginBrowserOpen);
    }

    // --- plugin sites (0.99.74, documented in config.hpp) ----------------------
    //
    // Other people's index.json, added by the user in the store. The loader holds each
    // address to PluginRepo::normaliseSiteUrl - the store's ADD asks the same function - and
    // drops what it refuses, a repeat, the official address and the override of it, and
    // anything past the eighth; the rest keep their order.
    {
        const std::string path = p("plugin_sites.json");
        const AppConfig d;
        std::string err;
        CHECK(d.pluginSites.empty());
        CHECK(AppConfig::kMaxPluginSites == 8u);

        // Absent: none (the junk a previous config left does not survive).
        CHECK(writeText(path, "{}\n"));
        AppConfig out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginSites.empty());

        // https and local-path addresses are kept, trimmed, in the order given.
        CHECK(writeText(path,
                        "{\"pluginSites\":[\"  https://a.example/i.json \",\"C:/sites/x.json\","
                        "\"/srv/y.json\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK((out.pluginSites ==
               std::vector<std::string>{"https://a.example/i.json", "C:/sites/x.json", "/srv/y.json"}));

        // What the validator refuses is dropped, entry by entry: http and other schemes, userinfo,
        // empties, entries that are not strings. The good one beside them survives.
        CHECK(writeText(path,
                        "{\"pluginSites\":[\"http://a.example/i.json\",\"ftp://a.example/i\","
                        "\"file:///C:/i.json\",\"https://u@a.example/i.json\",\"\",\"   \",7,null,[\"x\"],"
                        "\"https://ok.example/i.json\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK((out.pluginSites == std::vector<std::string>{"https://ok.example/i.json"}));

        // Repeats are dropped, also after trimming; the first keeps its place.
        CHECK(writeText(path,
                        "{\"pluginSites\":[\"https://a.example/i.json\",\"https://b.example/i.json\","
                        "\" https://a.example/i.json\",\"https://b.example/i.json\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK((out.pluginSites ==
               std::vector<std::string>{"https://a.example/i.json", "https://b.example/i.json"}));

        // The official address is not a site (it would list every plugin twice, all hidden as the
        // same id) - and neither is the override of it.
        CHECK(writeText(path,
                        "{\"pluginCatalogueUrl\":\"https://mirror.example/i.json\",\"pluginSites\":[\"" +
                            cascade::core::PluginRepo::defaultIndexUrl() +
                            "\",\"https://mirror.example/i.json\",\"https://a.example/i.json\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK((out.pluginSites == std::vector<std::string>{"https://a.example/i.json"}));

        // At most eight, the first eight, in order.
        {
            std::string text = "{\"pluginSites\":[";
            for (int i = 0; i < 12; ++i) {
                if (i > 0) { text += ","; }
                text += "\"https://s" + std::to_string(i) + ".example/i.json\"";
            }
            text += "]}\n";
            CHECK(writeText(path, text));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.pluginSites.size() == AppConfig::kMaxPluginSites);
            if (out.pluginSites.size() == AppConfig::kMaxPluginSites) {
                CHECK(out.pluginSites.front() == "https://s0.example/i.json");
                CHECK(out.pluginSites.back() == "https://s7.example/i.json");
            }
        }

        // Not an array: none.
        CHECK(writeText(path, "{\"pluginSites\":\"https://a.example/i.json\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginSites.empty());

        // The list is written as an array of strings and comes back as it went.
        AppConfig in;
        in.pluginSites = {"https://hobbyist.example/hdradio/index.json", "C:\\sites\\extra.json"};
        const std::string rt = p("plugin_sites_rt.json");
        CHECK(ConfigStore::save(rt, in, err));
        AppConfig back = junkConfig();
        CHECK(ConfigStore::load(rt, back, err));
        CHECK(back.pluginSites == in.pluginSites);
        CHECK(ConfigStore::serialize(in).find("\"pluginSites\"") != std::string::npos);
        // ...and the default config writes an empty one, not the junk of another.
        CHECK(ConfigStore::serialize(AppConfig{}).find("\"pluginSites\": []") != std::string::npos);
    }

    // --- the fitted modules window (documented in config.hpp) -----------------
    //
    // THE BUG THIS BLOCK EXISTS FOR: the store window above remembered whether
    // it was open and the fitted modules window beside it did not, so a window
    // the user left open closed on exit and was gone on the next launch. The
    // two are siblings — a rail key in DECODE that opens a window — and the
    // asymmetry was the whole of the fault.
    {
        const std::string path = p("fitted_modules.json");
        const AppConfig d;
        AppConfig out;
        std::string err;

        // CLOSED, AND NO RECTANGLE, on a machine that has never saved one.
        // Zero width is the "nothing saved" sentinel the map pages use, and it
        // is what makes a first run fall back to the default placement rather
        // than to somebody else's rectangle.
        CHECK(!d.fittedModulesOpen);
        CHECK(d.fittedModulesX == 0);
        CHECK(d.fittedModulesY == 0);
        CHECK(d.fittedModulesWidth == 0);
        CHECK(d.fittedModulesHeight == 0);

        // A plausible rectangle survives untouched, negative coordinates
        // included, and the open flag with it.
        CHECK(writeText(path, "{\"fittedModulesOpen\":true,\"fittedModulesX\":-1600,"
                              "\"fittedModulesY\":40,\"fittedModulesWidth\":1060,"
                              "\"fittedModulesHeight\":720}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.fittedModulesOpen);
        CHECK(out.fittedModulesX == -1600);
        CHECK(out.fittedModulesY == 40);
        CHECK(out.fittedModulesWidth == 1060);
        CHECK(out.fittedModulesHeight == 720);

        // Wrong types keep the defaults, like every other field.
        CHECK(writeText(path, "{\"fittedModulesOpen\":\"yes\",\"fittedModulesX\":\"far\","
                              "\"fittedModulesWidth\":true}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.fittedModulesOpen == d.fittedModulesOpen);
        CHECK(out.fittedModulesX == d.fittedModulesX);
        CHECK(out.fittedModulesWidth == d.fittedModulesWidth);

        // A BAD COMPONENT TAKES THE WHOLE RECTANGLE AND LEAVES THE OPEN FLAG,
        // which is the rule the map pages follow and the reason it is written
        // once: half a rectangle is a rectangle nobody chose, while "the
        // window was open" is a separate decision that did not go bad. Each
        // case breaks exactly one component.
        struct FitCase { const char* json; const char* why; };
        const FitCase badFit[] = {
            {"{\"fittedModulesOpen\":true,\"fittedModulesWidth\":0,"
             "\"fittedModulesHeight\":900,\"fittedModulesX\":10,\"fittedModulesY\":10}",
             "width unset but height set"},
            {"{\"fittedModulesOpen\":true,\"fittedModulesWidth\":900,"
             "\"fittedModulesHeight\":0,\"fittedModulesX\":10,\"fittedModulesY\":10}",
             "height unset but width set"},
            {"{\"fittedModulesOpen\":true,\"fittedModulesWidth\":319,"
             "\"fittedModulesHeight\":900,\"fittedModulesX\":10,\"fittedModulesY\":10}",
             "width below the minimum"},
            {"{\"fittedModulesOpen\":true,\"fittedModulesWidth\":900,"
             "\"fittedModulesHeight\":319,\"fittedModulesX\":10,\"fittedModulesY\":10}",
             "height below the minimum"},
            {"{\"fittedModulesOpen\":true,\"fittedModulesWidth\":16385,"
             "\"fittedModulesHeight\":900,\"fittedModulesX\":10,\"fittedModulesY\":10}",
             "width past the maximum"},
            {"{\"fittedModulesOpen\":true,\"fittedModulesWidth\":900,"
             "\"fittedModulesHeight\":900,\"fittedModulesX\":16385,\"fittedModulesY\":10}",
             "x past the maximum"},
            {"{\"fittedModulesOpen\":true,\"fittedModulesWidth\":900,"
             "\"fittedModulesHeight\":900,\"fittedModulesX\":10,\"fittedModulesY\":-16385}",
             "y past the minimum"},
        };
        for (const FitCase& c : badFit) {
            CHECK(writeText(path, std::string(c.json) + "\n"));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            if (out.fittedModulesX != 0 || out.fittedModulesY != 0 ||
                out.fittedModulesWidth != 0 || out.fittedModulesHeight != 0) {
                std::printf("  (case: %s)\n", c.why);
            }
            CHECK(out.fittedModulesX == 0);
            CHECK(out.fittedModulesY == 0);
            CHECK(out.fittedModulesWidth == 0);
            CHECK(out.fittedModulesHeight == 0);
            // The open flag is NOT collateral damage.
            CHECK(out.fittedModulesOpen);
        }

        // The extremes of the documented range are IN range, not out of it —
        // the same bounds the map rectangle is held to, because it is the same
        // lambda.
        CHECK(writeText(path, "{\"fittedModulesWidth\":320,\"fittedModulesHeight\":320,"
                              "\"fittedModulesX\":-16384,\"fittedModulesY\":16384}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.fittedModulesWidth == 320);
        CHECK(out.fittedModulesHeight == 320);
        CHECK(out.fittedModulesX == -16384);
        CHECK(out.fittedModulesY == 16384);

        // AND THE WHOLE THING SURVIVES A FILE THE STORE WROTE ITSELF, which is
        // the path the application actually uses: a save that never emitted
        // these keys, or a load that never read them back, is exactly how the
        // window came to forget where it was.
        AppConfig in;
        in.fittedModulesOpen = true;
        in.fittedModulesX = -1720;
        in.fittedModulesY = 96;
        in.fittedModulesWidth = 1180;
        in.fittedModulesHeight = 844;
        const std::string rt = p("fitted_modules_rt.json");
        CHECK(ConfigStore::save(rt, in, err));
        AppConfig back = junkConfig();
        CHECK(ConfigStore::load(rt, back, err));
        CHECK(back.fittedModulesOpen);
        CHECK(back.fittedModulesX == -1720);
        CHECK(back.fittedModulesY == 96);
        CHECK(back.fittedModulesWidth == 1180);
        CHECK(back.fittedModulesHeight == 844);

        // CLOSED ROUNDTRIPS AS CLOSED. The keys are written unconditionally,
        // so a user who shuts the window gets it shut on the next launch —
        // "false" and "absent" load identically, and only the raw text can
        // tell them apart.
        AppConfig shut;
        shut.fittedModulesOpen = false;
        const std::string rt2 = p("fitted_modules_shut.json");
        CHECK(ConfigStore::save(rt2, shut, err));
        CHECK(readAll(rt2).find("fittedModulesOpen") != std::string::npos);
        back = junkConfig();
        CHECK(ConfigStore::load(rt2, back, err));
        CHECK(!back.fittedModulesOpen);
    }

    // --- P10 plugin version policy -------------------------------------------
    {
        const std::string path = p("plugin_policy.json");
        const AppConfig d;

        // "Never checked" is the default, and there is deliberately NO
        // auto-update switch in this struct: nothing in the product fetches a
        // catalogue on its own, so there is no setting that could turn a
        // launch into a network call. Retirement is enforced from the locally
        // cached policy instead (see PluginRepo), which needs no network and
        // therefore needs no consent to collect an IP address.
        CHECK(d.pluginLastUpdateCheck == 0);

        // An ordinary timestamp loads verbatim.
        CHECK(writeText(path, "{\"pluginLastUpdateCheck\":1755200000}\n"));
        AppConfig out = junkConfig();
        std::string err;
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginLastUpdateCheck == 1755200000);

        // Past 2038: the field is 64-bit precisely so this does not wrap.
        CHECK(writeText(path, "{\"pluginLastUpdateCheck\":4102444800}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginLastUpdateCheck == 4102444800);

        // Negative (hand-edit, or a clock that went backwards) resets to
        // "never" rather than reporting a time before the epoch to the UI.
        CHECK(writeText(path, "{\"pluginLastUpdateCheck\":-1}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginLastUpdateCheck == 0);

        // Wrong types keep the default, like every other field.
        CHECK(writeText(path, "{\"pluginLastUpdateCheck\":\"yesterday\"}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginLastUpdateCheck == d.pluginLastUpdateCheck);
        CHECK(writeText(path, "{\"pluginLastUpdateCheck\":1.5}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginLastUpdateCheck == d.pluginLastUpdateCheck);
    }

    // --- Plugin tune permission ----------------------------------------------
    {
        const std::string path = p("plugin_tune.json");
        const AppConfig d;

        // NO GRANTS BY DEFAULT. This is the security-relevant one: a fresh
        // install, a missing field and a wrong-typed field must all mean "no
        // plugin may move the receiver", because the check that enforces it
        // reads exactly this list.
        CHECK(d.pluginTuneAllowed.empty());

        AppConfig out = junkConfig();
        std::string err;
        CHECK(writeText(path, "{\"volume\":0.5}\n"));  // field absent entirely
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginTuneAllowed.empty());

        out = junkConfig();
        CHECK(writeText(path, "{\"pluginTuneAllowed\":\"Tracker\"}\n"));  // not an array
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginTuneAllowed.empty());

        // Compared as WHOLE VECTORS, never element by element after a size
        // check: CHECK records a failure and carries on, so an indexed read
        // guarded only by a preceding size CHECK is an out-of-bounds read the
        // moment the size is wrong - which is exactly the run where the test
        // needs to report rather than crash.
        using Names = std::vector<std::string>;

        // An ordinary list loads verbatim and in order.
        CHECK(writeText(path, "{\"pluginTuneAllowed\":[\"Tracker\",\"ADS-B\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginTuneAllowed == Names({"Tracker", "ADS-B"}));

        // Non-string elements are dropped and the usable ones kept: refusing
        // the whole file over one bad element would wipe every other setting.
        CHECK(writeText(path, "{\"pluginTuneAllowed\":[\"Tracker\",7,null,\"AIS\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginTuneAllowed == Names({"Tracker", "AIS"}));

        // Empty names can match no plugin, and a DUPLICATE would make revoking
        // look like it failed - the second copy would still be there.
        CHECK(writeText(path,
                        "{\"pluginTuneAllowed\":[\"Tracker\",\"\",\"Tracker\",\"AIS\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginTuneAllowed == Names({"Tracker", "AIS"}));

        // The cap: a file claiming thousands of grants is a hand-edit, and the
        // list is scanned on every request_tune.
        {
            std::string big = "{\"pluginTuneAllowed\":[";
            for (std::size_t i = 0; i < AppConfig::kMaxTuneGrants + 50u; ++i) {
                if (i != 0) { big += ","; }
                big += "\"p" + std::to_string(i) + "\"";
            }
            big += "]}\n";
            CHECK(writeText(path, big));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.pluginTuneAllowed.size() == AppConfig::kMaxTuneGrants);
        }

        // And a roundtrip through a file the store wrote itself.
        AppConfig in;
        in.pluginTuneAllowed = {"Satellite Tracker"};
        const std::string rt = p("plugin_tune_rt.json");
        CHECK(ConfigStore::save(rt, in, err));
        AppConfig back = junkConfig();
        CHECK(ConfigStore::load(rt, back, err));
        CHECK(back.pluginTuneAllowed == Names({"Satellite Tracker"}));
    }

    // --- Plugins the user has stopped ----------------------------------------
    //
    // The same shape of list as the grants above, sanitised by the same code,
    // so it is asserted against the same cases: a stop that survives a launch
    // is the whole of what persisting it buys, and a stop the file cannot
    // express (empty) or states twice (duplicate) must not reach the runner.
    {
        const std::string path = p("plugin_stopped.json");
        const AppConfig d;
        using Names = std::vector<std::string>;

        // NOTHING IS STOPPED BY DEFAULT. A fresh install, a missing field and
        // a wrong-typed field all mean "every installed plugin runs" - the
        // behaviour every release before this one had.
        CHECK(d.pluginsStopped.empty());

        AppConfig out = junkConfig();
        std::string err;
        CHECK(writeText(path, "{\"volume\":0.5}\n"));  // field absent entirely
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginsStopped.empty());

        out = junkConfig();
        CHECK(writeText(path, "{\"pluginsStopped\":\"adsb.dll\"}\n"));  // not an array
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginsStopped.empty());

        // An ordinary list loads verbatim and in order.
        CHECK(writeText(path, "{\"pluginsStopped\":[\"adsb.dll\",\"ais.dll\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginsStopped == Names({"adsb.dll", "ais.dll"}));

        // Non-string elements are dropped, the usable ones kept.
        CHECK(writeText(path, "{\"pluginsStopped\":[\"adsb.dll\",7,null,\"ais.dll\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginsStopped == Names({"adsb.dll", "ais.dll"}));

        // Empty names match no module, and a DUPLICATE would make Start look
        // like it failed - the second copy would still be stopping it.
        CHECK(writeText(path,
                        "{\"pluginsStopped\":[\"adsb.dll\",\"\",\"adsb.dll\",\"ais.dll\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginsStopped == Names({"adsb.dll", "ais.dll"}));

        // The cap, for the same reason the grants have one.
        {
            std::string big = "{\"pluginsStopped\":[";
            for (std::size_t i = 0; i < AppConfig::kMaxTuneGrants + 50u; ++i) {
                if (i != 0) { big += ","; }
                big += "\"p" + std::to_string(i) + ".dll\"";
            }
            big += "]}\n";
            CHECK(writeText(path, big));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.pluginsStopped.size() == AppConfig::kMaxTuneGrants);
        }

        // THE ROUND TRIP, which is the property the feature is sold on: a
        // plugin stopped in one session is still stopped in the next. The two
        // lists are written and read independently - a stop must not become a
        // tune grant, and revoking one must not start the other.
        AppConfig in;
        in.pluginsStopped = {"adsb-decoder-1.0.1-abi3-win-x64.dll"};
        in.pluginTuneAllowed = {"tracker.dll"};
        const std::string rt = p("plugin_stopped_rt.json");
        CHECK(ConfigStore::save(rt, in, err));
        AppConfig back = junkConfig();
        CHECK(ConfigStore::load(rt, back, err));
        CHECK(back.pluginsStopped == Names({"adsb-decoder-1.0.1-abi3-win-x64.dll"}));
        CHECK(back.pluginTuneAllowed == Names({"tracker.dll"}));
    }

    // --- How each plugin runs (0.99.73) ----------------------------------------
    //
    // plugin id -> "auto" | "always" | "stopped". Sanitised ENTRY BY ENTRY: one bad line costs
    // nothing else. A decision about a plugin must survive the plugin being absent for a while, so
    // an id that matches nothing installed is kept; and it is kept by ID, so an update (a new file
    // name) leaves it alone. The old file-name list is still READ, for the application to migrate
    // once, and is separate.
    {
        const std::string path = p("plugin_run.json");
        const AppConfig d;
        using Run = std::map<std::string, std::string>;

        // EVERY PLUGIN IS AUTO BY DEFAULT: a fresh install, a missing field and a wrong-typed field
        // all mean no plugin has been pinned or stopped.
        CHECK(d.pluginRun.empty());
        AppConfig out = junkConfig();
        std::string err;
        CHECK(writeText(path, "{\"volume\":0.5}\n"));  // field absent entirely
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginRun.empty());

        out = junkConfig();
        CHECK(writeText(path, "{\"pluginRun\":[\"adsb\"]}\n"));  // an array, not an object
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginRun.empty());
        out = junkConfig();
        CHECK(writeText(path, "{\"pluginRun\":\"always\"}\n"));  // a string
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginRun.empty());

        // An ordinary object loads verbatim.
        CHECK(writeText(path, "{\"pluginRun\":{\"adsb\":\"always\",\"ais\":\"stopped\",\"dmr\":\"auto\"}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginRun == Run({{"adsb", "always"}, {"ais", "stopped"}, {"dmr", "auto"}}));

        // A VALUE THAT IS NOT ONE OF THE THREE WORDS is dropped, and so is one that is not a string -
        // the rest survive.
        CHECK(writeText(path,
                        "{\"pluginRun\":{\"adsb\":\"always\",\"a\":\"ALWAYS\",\"b\":\"running\",\"c\":\"\","
                        "\"d\":7,\"e\":null,\"f\":true,\"ais\":\"stopped\"}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginRun == Run({{"adsb", "always"}, {"ais", "stopped"}}));

        // An EMPTY id names no plugin and one longer than 128 bytes is not a plugin id.
        CHECK(writeText(path, "{\"pluginRun\":{\"\":\"stopped\",\"" + std::string(129, 'x') +
                                  "\":\"always\",\"" + std::string(128, 'y') +
                                  "\":\"always\",\"adsb\":\"stopped\"}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginRun.size() == 2u);
        CHECK(out.pluginRun.count("") == 0u);
        CHECK(out.pluginRun.count(std::string(129, 'x')) == 0u);
        CHECK(out.pluginRun.count(std::string(128, 'y')) == 1u);
        CHECK(out.pluginRun.count("adsb") == 1u);

        // The cap, for the reason the lists beside it have one.
        {
            std::string big = "{\"pluginRun\":{";
            for (std::size_t i = 0; i < AppConfig::kMaxTuneGrants + 50u; ++i) {
                if (i != 0) { big += ","; }
                big += "\"p" + std::to_string(i) + "\":\"always\"";
            }
            big += "}}\n";
            CHECK(writeText(path, big));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.pluginRun.size() == AppConfig::kMaxTuneGrants);
        }

        // THE OLD LIST IS STILL READ, beside the new map, for the one-time migration; neither
        // replaces the other at this layer.
        CHECK(writeText(path,
                        "{\"pluginsStopped\":[\"sstv-decoder-1.0.0-abi3-win-x64.dll\"],"
                        "\"pluginRun\":{\"adsb\":\"always\"}}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginsStopped.size() == 1u);
        CHECK(out.pluginRun == Run({{"adsb", "always"}}));

        // THE ROUND TRIP: a decision made in one session is still there in the next, and the other
        // lists neither feed it nor are fed by it.
        AppConfig in;
        in.pluginRun = {{"pocsag-decoder", "always"}, {"ais-decoder", "stopped"}};
        in.pluginTuneAllowed = {"tracker.dll"};
        const std::string rt = p("plugin_run_rt.json");
        CHECK(ConfigStore::save(rt, in, err));
        AppConfig back = junkConfig();
        CHECK(ConfigStore::load(rt, back, err));
        CHECK(back.pluginRun == in.pluginRun);
        CHECK(back.pluginTuneAllowed == std::vector<std::string>({"tracker.dll"}));
        CHECK(back.pluginsStopped.empty());
        // ...and an empty map round-trips as an empty map, not as a leftover.
        AppConfig none;
        CHECK(ConfigStore::save(rt, none, err));
        back = junkConfig();
        CHECK(ConfigStore::load(rt, back, err));
        CHECK(back.pluginRun.empty());
    }

    // --- Plugins whose mute setting is not the default -----------------------
    //
    // The THIRD list of module file names, sanitised by the same function, and
    // asserted here rather than assumed from the other two: the shared helper
    // is only shared for as long as somebody keeps calling it, and a list that
    // quietly stopped being sanitised would show up as a preference that
    // flipped twice and therefore did nothing.
    {
        const std::string path = p("plugin_mute.json");
        const AppConfig d;
        using Names = std::vector<std::string>;

        // NOBODY HAS OVERRIDDEN ANYTHING by default, which is what makes the
        // capability-derived default the live rule for a fresh install.
        CHECK(d.pluginMuteOverride.empty());

        AppConfig out = junkConfig();
        std::string err;
        CHECK(writeText(path, "{\"volume\":0.5}\n"));  // field absent entirely
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginMuteOverride.empty());

        out = junkConfig();
        CHECK(writeText(path, "{\"pluginMuteOverride\":\"adsb.dll\"}\n"));  // not an array
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginMuteOverride.empty());

        CHECK(writeText(path, "{\"pluginMuteOverride\":[\"adsb.dll\",\"sstv.dll\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginMuteOverride == Names({"adsb.dll", "sstv.dll"}));

        // Empties and duplicates: a duplicated override is a setting applied
        // twice, and "the opposite of the opposite of the default" is the
        // default - i.e. exactly the state the user did NOT choose.
        CHECK(writeText(
            path,
            "{\"pluginMuteOverride\":[\"adsb.dll\",\"\",\"adsb.dll\",7,\"sstv.dll\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.pluginMuteOverride == Names({"adsb.dll", "sstv.dll"}));

        {
            std::string big = "{\"pluginMuteOverride\":[";
            for (std::size_t i = 0; i < AppConfig::kMaxTuneGrants + 50u; ++i) {
                if (i != 0) { big += ","; }
                big += "\"p" + std::to_string(i) + ".dll\"";
            }
            big += "]}\n";
            CHECK(writeText(path, big));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.pluginMuteOverride.size() == AppConfig::kMaxTuneGrants);
        }

        // THE ROUND TRIP, with all three lists carrying different names at
        // once: an override must not become a stop or a grant, and none of the
        // three may be dropped by a save that only remembered two of them.
        AppConfig in;
        in.pluginMuteOverride = {"sstv-decoder-1.0.0-abi3-win-x64.dll"};
        in.pluginsStopped = {"ais-decoder-1.0.1-abi3-win-x64.dll"};
        in.pluginTuneAllowed = {"tracker.dll"};
        const std::string rt = p("plugin_mute_rt.json");
        CHECK(ConfigStore::save(rt, in, err));
        AppConfig back = junkConfig();
        CHECK(ConfigStore::load(rt, back, err));
        CHECK(back.pluginMuteOverride == Names({"sstv-decoder-1.0.0-abi3-win-x64.dll"}));
        CHECK(back.pluginsStopped == Names({"ais-decoder-1.0.1-abi3-win-x64.dll"}));
        CHECK(back.pluginTuneAllowed == Names({"tracker.dll"}));
    }

    // --- Team messages marked Seen (0.99.79) ----------------------------------
    //
    // "They click Seen and it doesn't show up again" is this list surviving a restart. A
    // list that did not come back would show the same message at every launch; a list that
    // came back with something nobody pressed would hide a message from a person who never
    // saw it; one that grew without bound would be a settings file that a service's ids
    // could fill. So: absent means none, the usable entries survive, and the cap keeps the
    // NEWEST (the list is oldest first), unlike the grant lists, whose cap keeps the first.
    {
        const std::string path = p("messages_seen.json");
        const AppConfig d;
        using Names = std::vector<std::string>;
        CHECK(d.messagesSeen.empty());

        AppConfig out = junkConfig();
        std::string err;
        CHECK(writeText(path, "{\"volume\":0.5}\n"));  // field absent entirely
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.messagesSeen.empty());

        out = junkConfig();
        CHECK(writeText(path, "{\"messagesSeen\":\"k3f9x2ab\"}\n"));  // not an array
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.messagesSeen.empty());

        CHECK(writeText(path, "{\"messagesSeen\":[\"k3f9x2ab\",\"q7w1z0cd\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.messagesSeen == Names({"k3f9x2ab", "q7w1z0cd"}));

        // Empties, repeats and entries that are not strings are noise a hand-edit left; the
        // first copy of a repeat keeps its place.
        CHECK(writeText(
            path, "{\"messagesSeen\":[\"m1\",\"\",\"m1\",7,null,\"m2\",\"m1\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.messagesSeen == Names({"m1", "m2"}));

        // FIFTY-ONE ids keep fifty, and the one that goes is the OLDEST.
        {
            std::string big = "{\"messagesSeen\":[";
            for (std::size_t i = 0; i <= AppConfig::kMaxMessagesSeen; ++i) {
                if (i != 0) { big += ","; }
                big += "\"id" + std::to_string(i) + "\"";
            }
            big += "]}\n";
            CHECK(writeText(path, big));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(AppConfig::kMaxMessagesSeen == 50u);
            CHECK(out.messagesSeen.size() == AppConfig::kMaxMessagesSeen);
            if (out.messagesSeen.size() == AppConfig::kMaxMessagesSeen) {
                CHECK(out.messagesSeen.front() == "id1");
                CHECK(out.messagesSeen.back() == "id50");
            }
        }

        // THE ROUND TRIP, and the list is its own list: it must not turn up in the keys.
        AppConfig in;
        in.messagesSeen = {"k3f9x2ab", "q7w1z0cd"};
        in.keyBindings = {"mute=Ctrl+Shift+M"};
        const std::string rt = p("messages_seen_rt.json");
        CHECK(ConfigStore::save(rt, in, err));
        AppConfig back = junkConfig();
        CHECK(ConfigStore::load(rt, back, err));
        CHECK(back.messagesSeen == Names({"k3f9x2ab", "q7w1z0cd"}));
        CHECK(back.keyBindings == Names({"mute=Ctrl+Shift+M"}));
    }

    // --- keyboard shortcuts ---------------------------------------------------
    // The store's side is only a list of strings, so what is checked here is
    // the pairing: the lines survive the file unchanged, and the TABLE they
    // describe survives with them. A custom binding must come back; a line
    // nothing can read must cost the user nothing but itself.
    {
        const std::string path = p("keys.json");
        using Names = std::vector<std::string>;
        using cascade::gui::KeyAction;
        using cascade::gui::KeyBindings;
        using cascade::gui::defaultKeyBindings;
        using cascade::gui::formatChord;
        using cascade::gui::keyBindingsFromConfig;
        using cascade::gui::keyBindingsToConfig;

        // NOBODY HAS REBOUND ANYTHING by default, which is what makes the
        // shipped table the live one for a fresh install - and what lets a
        // later build improve a default for everybody who never touched it.
        const AppConfig d;
        CHECK(d.keyBindings.empty());
        CHECK(keyBindingsToConfig(defaultKeyBindings()).empty());

        AppConfig out = junkConfig();
        std::string err;
        CHECK(writeText(path, "{\"volume\":0.5}\n"));  // field absent entirely
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.keyBindings.empty());

        out = junkConfig();
        CHECK(writeText(path, "{\"keyBindings\":\"mute=M\"}\n"));  // not an array
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.keyBindings.empty());

        // Empties, non-strings and verbatim duplicates are dropped by the same
        // sanitiser the four name lists use.
        CHECK(writeText(path,
                        "{\"keyBindings\":[\"mute=Ctrl+Shift+M\",\"\",7,"
                        "\"mute=Ctrl+Shift+M\",\"record=None\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.keyBindings == Names({"mute=Ctrl+Shift+M", "record=None"}));

        {
            std::string big = "{\"keyBindings\":[";
            for (std::size_t i = 0; i < AppConfig::kMaxTuneGrants + 50u; ++i) {
                if (i != 0) { big += ","; }
                big += "\"a" + std::to_string(i) + "=M\"";
            }
            big += "]}\n";
            CHECK(writeText(path, big));
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.keyBindings.size() == AppConfig::kMaxTuneGrants);
        }

        // A HAND-EDITED FILE, read as a table. The good line takes effect, the
        // unreadable ones are dropped one at a time, and every action the file
        // never mentioned still has its shipped chord.
        CHECK(writeText(path,
                        "{\"keyBindings\":[\"mute=Ctrl+Shift+M\",\"notAnAction=Ctrl+Q\","
                        "\"zoomIn\",\"zoomOut=Zork\",\"quickTune=\"]}\n"));
        CHECK(ConfigStore::load(path, out, err));
        const KeyBindings loaded = keyBindingsFromConfig(out.keyBindings);
        CHECK(formatChord(loaded[KeyAction::Mute]) == "Ctrl+Shift+M");
        CHECK(loaded[KeyAction::ZoomIn] == defaultKeyBindings()[KeyAction::ZoomIn]);
        CHECK(loaded[KeyAction::ZoomOut] == defaultKeyBindings()[KeyAction::ZoomOut]);
        CHECK(!loaded[KeyAction::QuickTune].bound());
        CHECK(loaded[KeyAction::StartStop] == defaultKeyBindings()[KeyAction::StartStop]);

        // THE WHOLE LOOP, the way the application performs it: a table the user
        // edited, written out, saved, loaded, and read back as a table.
        KeyBindings edited = defaultKeyBindings();
        edited[KeyAction::StartStop] = loaded[KeyAction::Mute];  // deliberately a clash-free move
        edited[KeyAction::Mute] = defaultKeyBindings()[KeyAction::Mute];
        edited[KeyAction::Record] = cascade::gui::Chord{};       // unbound on purpose
        AppConfig in;
        in.keyBindings = keyBindingsToConfig(edited);
        CHECK(in.keyBindings.size() == 2u);
        const std::string rt = p("keys_rt.json");
        CHECK(ConfigStore::save(rt, in, err));
        AppConfig back = junkConfig();
        CHECK(ConfigStore::load(rt, back, err));
        CHECK(back.keyBindings == in.keyBindings);
        const KeyBindings restored = keyBindingsFromConfig(back.keyBindings);
        for (int i = 0; i < cascade::gui::kKeyActionCount; ++i) {
            CHECK(restored.chords[i] == edited.chords[i]);
        }
    }

    // --- P11 web server settings ---------------------------------------------
    {
        const std::string path = p("web.json");
        const AppConfig d;

        // THE DEFAULTS ARE THE SAFE ONES, and this is the security-relevant
        // assertion in this file: a fresh install, a missing field and a
        // corrupt file must all mean "web access off, and if it is ever turned
        // on it listens only to this machine". Every other web assertion below
        // is about a hand-edit failing safe.
        CHECK(!d.webEnabled);
        CHECK(d.webBindAddress == "127.0.0.1");
        CHECK(d.webPort == 8073);
        CHECK(d.webPasswordRecord.empty());

        AppConfig out = junkConfig();
        std::string err;
        CHECK(writeText(path, "{\"volume\":0.5}\n"));  // web fields absent
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.webEnabled);
        CHECK(out.webBindAddress == "127.0.0.1");
        CHECK(out.webPasswordRecord.empty());

        // AN EMPTIED ADDRESS MUST NOT WIDEN THE BINDING. web_policy reads ""
        // as "every interface", so a field a hand-edit blanked would mean the
        // opposite of the safe default. It comes back as loopback.
        CHECK(writeText(path, "{\"webEnabled\":true,\"webBindAddress\":\"\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.webEnabled);
        CHECK(out.webBindAddress == "127.0.0.1");

        // The port is sanitized, because it drives a numeric control.
        CHECK(writeText(path, "{\"webPort\":80}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.webPort == 8073);
        CHECK(writeText(path, "{\"webPort\":0}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.webPort == 8073);
        CHECK(writeText(path, "{\"webPort\":70000}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.webPort == 8073);
        CHECK(writeText(path, "{\"webPort\":9000}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.webPort == 9000);  // in range: untouched

        // The ADDRESS is NOT validated here — evaluateBind is its one
        // enforcement point, and a second weaker copy in the loader is how the
        // two come to disagree. A nonsense value is kept verbatim and refused
        // later, where the refusal can explain itself.
        CHECK(writeText(path, "{\"webBindAddress\":\"nas.local\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.webBindAddress == "nas.local");

        // Likewise the password record: a corrupt one is kept so the policy can
        // refuse the bind and say so, rather than being blanked here — which
        // would silently downgrade it to "no password set".
        CHECK(writeText(path, "{\"webPasswordRecord\":\"not-a-record\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.webPasswordRecord == "not-a-record");

        // An emptied user name resets, like the catalogue URL.
        CHECK(writeText(path, "{\"webUsername\":\"\"}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.webUsername == "admin");

        // Wrong types keep the defaults, like every other field. The one that
        // matters is webEnabled: a string "true" must NOT switch the server on.
        out = junkConfig();
        CHECK(writeText(path,
                        "{\"webEnabled\":\"true\",\"webPort\":\"8073\","
                        "\"webBindAddress\":42}\n"));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.webEnabled == d.webEnabled);
        CHECK(out.webPort == d.webPort);
        CHECK(out.webBindAddress == d.webBindAddress);

        // A corrupt file leaves the safe defaults, not junkConfig()'s
        // enabled-and-wide-open prefill.
        out = junkConfig();
        CHECK(writeText(path, "{ not json"));
        CHECK(!ConfigStore::load(path, out, err));
        CHECK(!out.webEnabled);
        CHECK(out.webBindAddress == "127.0.0.1");
    }

#ifdef _WIN32
    // --- ATOMICITY: locked target => save fails, original byte-intact -------
    {
        fs::create_directory(p("atomic"));
        const std::string path = p("atomic/config.json");
        AppConfig original;
        original.volume = 0.25f;
        std::string err;
        CHECK(ConfigStore::save(path, original, err));
        const std::string origBytes = readAll(path);
        CHECK(!origBytes.empty());

        // Variant 1 — the mutant killer. Share READ+WRITE but NOT DELETE:
        // rename-over is blocked, yet a naive direct rewrite of the target
        // would still open fine and clobber it. Atomic save must fail and
        // leave every original byte in place.
        HANDLE h = CreateFileA(path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        AppConfig update;
        update.volume = 0.75f;
        err.clear();
        CHECK(!ConfigStore::save(path, update, err));
        CHECK(!err.empty());
        CloseHandle(h);
        CHECK(readAll(path) == origBytes);

        // Variant 2 — fully exclusive open (share mode 0), per the contract
        // wording; both the temp write's rename and any direct write are
        // denied, and the original must again survive byte-for-byte.
        HANDLE h2 = CreateFileA(path.c_str(), GENERIC_READ, 0, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h2 != INVALID_HANDLE_VALUE);
        err.clear();
        CHECK(!ConfigStore::save(path, update, err));
        CHECK(!err.empty());
        CloseHandle(h2);
        CHECK(readAll(path) == origBytes);

        // No temp-file debris may survive a failed save.
        std::size_t entries = 0;
        for (const auto& e : fs::directory_iterator(p("atomic"))) {
            (void)e;
            ++entries;
        }
        CHECK(entries == 1u);

        // And the file still loads as the ORIGINAL config.
        AppConfig out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.volume == 0.25f);

        // Lock released: the same save now succeeds and the content flips.
        CHECK(ConfigStore::save(path, update, err));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.volume == 0.75f);
    }
#endif

    // --- save into a path whose "directory" is a file: clean failure --------
    {
        const std::string blocker = p("blocker");
        CHECK(writeText(blocker, "not a directory\n"));
        AppConfig cfg;
        std::string err;
        CHECK(!ConfigStore::save(blocker + "/config.json", cfg, err));
        CHECK(!err.empty());
    }

    // --- load where the path is a directory: unreadable => defaults + false -
    {
        AppConfig out = junkConfig();
        std::string err;
        CHECK(!ConfigStore::load(g_root, out, err));
        CHECK(!err.empty());
        checkEqual(out, AppConfig{});
    }

    // --- THE PLUGIN'S TRANSMIT GRANT IS SAVED; THE ARMING WINDOW NEVER IS ---
    //
    // 0.99.74 (CASCADE_CAP_TX_AUDIO). A plugin may now key the radio, under two conditions the
    // OPERATOR controls: a per-plugin GRANT (a decision about a piece of software, kept in the
    // config like the tune and settings grants) and an ARMING WINDOW opened on the TRANSMIT page for
    // 5, 15 or 60 minutes (a decision about NOW, which must never survive a restart - a window that
    // did would be a transmitter that came back able to be keyed by whatever the plugin did first).
    // So the grant is a field and the window has no field, and a file that carries one anyway
    // changes nothing, exactly as the PTT and the latch above.
    {
        const std::string dir = g_root;
        std::string err;

        // Off by default, and a wrong type is off.
        CHECK(AppConfig{}.pluginTransmitAllowed.empty());
        {
            const std::string path = dir + "/tx_grant_default.json";
            {
                std::ofstream f(path, std::ios::binary);
                f << "{\"schemaVersion\":1,\"pluginTransmitAllowed\":\"Winlink\"}";  // not an array
            }
            AppConfig out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.pluginTransmitAllowed.empty());
        }
        // Sanitised like the other two lists: non-strings, empties and duplicates dropped, order kept.
        {
            const std::string path = dir + "/tx_grant_sanitise.json";
            {
                std::ofstream f(path, std::ios::binary);
                f << "{\"schemaVersion\":1,\"pluginTransmitAllowed\":"
                     "[\"a-1.0.0.dll\",7,null,\"\",\"b-2.0.0.dll\",\"a-1.0.0.dll\"]}";
            }
            AppConfig out;
            CHECK(ConfigStore::load(path, out, err));
            const std::vector<std::string> want = {"a-1.0.0.dll", "b-2.0.0.dll"};
            CHECK(out.pluginTransmitAllowed == want);
        }
        // The grant round-trips, and is NOT confused with the other two grants.
        {
            AppConfig in;
            in.pluginTransmitAllowed = {"winlink-1.0.0.dll"};
            in.pluginTuneAllowed = {"satellites-1.0.0.dll"};
            in.pluginSettingsAllowed = {"scanner-1.0.0.dll"};
            const std::string path = dir + "/tx_grant_roundtrip.json";
            CHECK(ConfigStore::save(path, in, err));
            AppConfig out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.pluginTransmitAllowed == in.pluginTransmitAllowed);
            CHECK(out.pluginTuneAllowed == in.pluginTuneAllowed);
            CHECK(out.pluginSettingsAllowed == in.pluginSettingsAllowed);
            // A start-up leaves the grant alone: it is a setting, and nothing in it keys anything.
            CHECK(cascade::core::startupState(in).pluginTransmitAllowed == in.pluginTransmitAllowed);
        }
        // THE WINDOW: a file that names one (every spelling a future build or a hand might try)
        // changes nothing, and the file a save writes back has no word for it.
        {
            const std::string path = dir + "/tx_armed.json";
            {
                std::ofstream f(path, std::ios::binary);
                f << "{\"schemaVersion\":1,"
                     "\"pluginTransmitAllowed\":[\"winlink-1.0.0.dll\"],"
                     "\"pluginTransmitArmed\":true,"
                     "\"transmitArmed\":true,"
                     "\"transmitArmMinutes\":60,"
                     "\"pluginsArmed\":true,"
                     "\"armedUntil\":4102444800,"
                     "\"txArmed\":true,"
                     "\"pluginKeyed\":true}";
            }
            AppConfig out;
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.pluginTransmitAllowed.size() == 1u);  // the grant it does understand
            const std::string back = dir + "/tx_armed_back.json";
            CHECK(ConfigStore::save(back, out, err));
            std::string lower = readAll(back);
            for (char& ch : lower) { ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); }
            CHECK(lower.find("plugintransmitallowed") != std::string::npos);
            CHECK(lower.find("arm") == std::string::npos);      // armed, arming, armedUntil, ...
            CHECK(lower.find("pluginkeyed") == std::string::npos);
            CHECK(lower.find("keyed") == std::string::npos);
            // Every key the SAVED file has, listed: not one of them is about an arming window.
            const AppConfig defaults;
            const std::string defText = dir + "/tx_defaults.json";
            CHECK(ConfigStore::save(defText, defaults, err));
            std::string dl = readAll(defText);
            for (char& ch : dl) { ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); }
            CHECK(dl.find("arm") == std::string::npos);
        }
    }

    // --- A CONFIG FILE CANNOT KEY THE RADIO ---------------------------------
    //
    // THE ONE CHECK IN THIS FILE THAT IS NOT ABOUT A SETTING. The transmit
    // page saves how it would transmit and never whether it is transmitting,
    // and the way that is enforced is that AppConfig has nowhere to put the
    // key: no transmitPtt, no transmitLatched, no transmitKeyed. A file that
    // carries them anyway - hand-edited, or written by some future build that
    // had lost this argument - must change nothing at all, because unknown
    // fields are ignored.
    //
    // It is written as a load of a REAL FILE rather than as a statement about
    // the struct, because "the struct has no such member" is a thing a
    // compiler checks and "a file saying so does nothing" is not.
    {
        const std::string path = g_root + "/keyed.json";
        {
            std::ofstream f(path, std::ios::binary);
            f << "{\"schemaVersion\":1,"
                 "\"transmitPtt\":true,"
                 "\"transmitLatched\":true,"
                 "\"transmitKeyed\":true,"
                 "\"transmitting\":true,"
                 "\"transmitOpen\":true,"
                 "\"transmitPowerDb\":0.0}";
        }
        AppConfig out;
        std::string err;
        CHECK(ConfigStore::load(path, out, err));
        // The settings it DOES understand were taken...
        CHECK(out.transmitOpen);
        CHECK(out.transmitPowerDb == 0.0);
        // ...and nothing it does not understand became a key, because there
        // is nothing for it to become. The proof that survives a refactor is
        // the SAVE: write this back out and the file that comes back has no
        // key in it either.
        const std::string back = g_root + "/keyed_back.json";
        CHECK(ConfigStore::save(back, out, err));
        const std::string text = readAll(back);
        CHECK(text.find("transmitPtt") == std::string::npos);
        CHECK(text.find("transmitLatched") == std::string::npos);
        CHECK(text.find("transmitKeyed") == std::string::npos);
        CHECK(text.find("\"transmitting\"") == std::string::npos);
        // And the page it would reopen is closed at startup like every other.
        CHECK(!cascade::core::startupState(out).transmitOpen);

        // AN UNKNOWN INPUT INDEX LANDS ON THE TONE. A hand-edited file that
        // named an input this build does not have must not point a
        // transmitter at a microphone.
        const std::string weird = g_root + "/weirdinput.json";
        {
            std::ofstream f(weird, std::ios::binary);
            f << "{\"schemaVersion\":1,\"transmitInput\":77,\"transmitMode\":-3,"
                 "\"transmitToneHz\":-5,\"transmitSplitHz\":0}";
        }
        AppConfig odd;
        CHECK(ConfigStore::load(weird, odd, err));
        CHECK(odd.transmitInput == 1);  // TONE
        CHECK(odd.transmitMode == 0);   // CW
        CHECK(odd.transmitToneHz == 1000.0);
        CHECK(odd.transmitSplitHz == 145.5e6);

        // --- AND `transmitPtt` IS NOW A REAL WORD SOMEWHERE ELSE (0.95.1) ---
        //
        // The web remote's key is spelled `transmitPtt`, which is exactly the
        // name this file has been feeding to the config loader since the day
        // it was written. Two vocabularies now share a word, and only one of
        // them can key a radio - so this block says which, in both
        // directions.
        //
        // DIRECTION ONE: the config store still has nowhere to put it. Proved
        // above by the save; restated here against the FULL round trip,
        // because a future build that added an AppConfig field of that name
        // would make every check above pass and this one fail.
        {
            AppConfig loaded;
            CHECK(ConfigStore::load(path, loaded, err));
            const std::string round = g_root + "/keyed_round.json";
            CHECK(ConfigStore::save(round, loaded, err));
            AppConfig back2;
            CHECK(ConfigStore::load(round, back2, err));
            const std::string roundText = readAll(round);
            CHECK(roundText.find("transmitPtt") == std::string::npos);
            CHECK(roundText.find("transmitLatch") == std::string::npos);
        }

        // DIRECTION TWO: the CONTROL vocabulary will not read a config file.
        // The two are deliberately different languages - a control request
        // refuses every key it does not know (net/web_control.hpp rule 1),
        // while a config file ignores them - so a config that reached the
        // control parser by any route at all is REFUSED rather than
        // half-applied with its key honoured. This is what stops the file
        // above from ever becoming a key: not that the words differ, but that
        // nothing will accept the file as an instruction.
        {
            cascade::net::ControlRequest cr;
            std::string cerr;
            CHECK(!cascade::net::parseControlRequest(readAll(path), cr, cerr));
            CHECK(!cerr.empty());
            CHECK(cr.empty());
            CHECK(!cr.transmitPtt.has_value());
            std::printf("the config file as a control request: \"%s\"\n", cerr.c_str());
        }
        // And a transmit key is a LIVE INSTRUCTION, never a setting: the only
        // body that carries one is one a client sent on purpose, and the
        // latch the config file also named is refused by name.
        {
            cascade::net::ControlRequest cr;
            std::string cerr;
            CHECK(!cascade::net::parseControlRequest(
                "{\"transmitLatched\":true,\"transmitPtt\":true}", cr, cerr));
            CHECK(cr.empty());
            CHECK(cascade::net::parseControlRequest("{\"transmitPtt\":true}", cr, cerr));
            CHECK(cr.transmitPtt.value_or(false));
        }
    }

    // --- a patch survives the config, newlines and all ---------------------
    //
    // The patch is core/patch_io.hpp's line-based document stored as ONE JSON
    // string, so every record separator is a newline inside a quoted value.
    // A single-line fixture would pass whatever the escaper did with those, so
    // this one is deliberately several lines with a name containing spaces.
    {
        AppConfig in;
        in.patch =
            "foxsdr-patch 1\n"
            "view -120 45.5 1.25\n"
            "node 1 0 0 60 80 Radio A\n"
            "node 2 1 0 260 40 131.725\n"
            "wire 1 0 2 0\n";

        const std::string path = p("patch_roundtrip.json");
        std::string err = "stale";
        CHECK(ConfigStore::save(path, in, err));
        CHECK(err.empty());

        AppConfig out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(err.empty());
        CHECK(out.patch == in.patch);

        // The newlines really are still newlines, not the two characters
        // backslash-n, which is what a naive escaper leaves behind.
        CHECK(out.patch.find('\n') != std::string::npos);
        CHECK(out.patch.find("\\n") == std::string::npos);

        // And a config that never mentions a patch leaves it empty rather than
        // inventing one.
        const std::string none = p("patch_absent.json");
        CHECK(writeText(none, "{}\n"));
        AppConfig blank = junkConfig();
        CHECK(ConfigStore::load(none, blank, err));
        CHECK(blank.patch.empty());
    }

    // --- Look for network USRPs (2026-09-25) ---------------------------------
    //
    // OFF unless the user turned it on: a config that never mentions it - every
    // config written before this build - must not start asking UHD to walk the
    // network and the USB bus on a machine with no USRP (F204602B5329B268).
    // On survives a round trip; a value of the wrong type is the default.
    {
        CHECK(!AppConfig{}.lookForNetworkUsrps);
        std::string err;
        const std::string none = p("usrp_absent.json");
        CHECK(writeText(none, "{}\n"));
        AppConfig blank = junkConfig();
        blank.lookForNetworkUsrps = true;
        CHECK(ConfigStore::load(none, blank, err));
        CHECK(!blank.lookForNetworkUsrps);

        AppConfig in;
        in.lookForNetworkUsrps = true;
        const std::string path = p("usrp_roundtrip.json");
        CHECK(ConfigStore::save(path, in, err));
        AppConfig out;
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.lookForNetworkUsrps);

        const std::string bad = p("usrp_badtype.json");
        CHECK(writeText(bad, "{\"lookForNetworkUsrps\": \"yes\"}\n"));
        AppConfig typed;
        CHECK(ConfigStore::load(bad, typed, err));
        CHECK(!typed.lookForNetworkUsrps);
    }

    // --- "Don't show this again" on the RADIO SETUP page (2026-10-06) ---------
    //
    // OFF unless the person ticked it: every config written before this build -
    // every install that has never seen the page - must get the page. On
    // survives a round trip, and a value of the wrong type is the default (a
    // hand-edited "yes" must not silence a page that exists to help).
    {
        CHECK(!AppConfig{}.radioSetupDontShow);
        std::string err;
        const std::string none = p("radiosetup_absent.json");
        CHECK(writeText(none, "{}\n"));
        AppConfig blank = junkConfig();
        blank.radioSetupDontShow = true;
        CHECK(ConfigStore::load(none, blank, err));
        CHECK(!blank.radioSetupDontShow);

        AppConfig in;
        in.radioSetupDontShow = true;
        const std::string path = p("radiosetup_roundtrip.json");
        CHECK(ConfigStore::save(path, in, err));
        AppConfig out;
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.radioSetupDontShow);
        // ...and the tick is the only thing that changed.
        in.radioSetupDontShow = false;
        CHECK(ConfigStore::save(path, in, err));
        CHECK(ConfigStore::load(path, out, err));
        CHECK(!out.radioSetupDontShow);

        const std::string bad = p("radiosetup_badtype.json");
        CHECK(writeText(bad, "{\"radioSetupDontShow\": \"yes\"}\n"));
        AppConfig typed;
        CHECK(ConfigStore::load(bad, typed, err));
        CHECK(!typed.radioSetupDontShow);
    }

    // --- the window the spectrum and the waterfall are drawn through (0.99.76) -----------------
    //
    // The owner, answering a dislike ("the spectrum and the waterfall are very milky"): "allow the
    // users to set it themselves to what they prefer by right clicking on it". The choice is two
    // keys - waterfallRangeMode, new, and dbMin / dbMax, which are the Display section's Min dB and
    // Max dB and have been in the file since the first release. The file is user-editable and
    // old: a missing, wrong-typed or unknown mode is read from the pair, so a range somebody set
    // before there was a mode is still theirs, and a hand-edit cannot produce a third spelling.
    {
        std::string err;
        const std::string path = p("range_mode.json");
        CHECK(AppConfig{}.waterfallRangeMode == "auto");

        // Nothing in the file: Automatic and the program's own pair, whatever the caller held.
        CHECK(writeText(path, "{}\n"));
        AppConfig out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.waterfallRangeMode == "auto");
        CHECK(out.dbMin == -110.0f && out.dbMax == 0.0f);

        // A 0.99.75 file whose user had moved Min dB / Max dB: that range is theirs.
        CHECK(writeText(path, "{\"dbMin\":-95.0,\"dbMax\":-20.0}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.waterfallRangeMode == "manual");
        CHECK(out.dbMin == -95.0f && out.dbMax == -20.0f);

        // ...and one that left them at the defaults stays Automatic.
        CHECK(writeText(path, "{\"dbMin\":-110.0,\"dbMax\":0.0}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.waterfallRangeMode == "auto");

        // The word wins over the pair, both ways: Automatic keeps the pair Manual returns to.
        CHECK(writeText(path, "{\"waterfallRangeMode\":\"auto\",\"dbMin\":-95.0,\"dbMax\":-20.0}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.waterfallRangeMode == "auto");
        CHECK(out.dbMin == -95.0f && out.dbMax == -20.0f);
        CHECK(writeText(path, "{\"waterfallRangeMode\":\"manual\"}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.waterfallRangeMode == "manual");
        CHECK(out.dbMin == -110.0f && out.dbMax == 0.0f);

        // A word nobody wrote, or a value that is not a word, is read from the pair.
        for (const char* bad : {"\"sideways\"", "\"MANUAL\"", "\"\"", "7", "true", "null", "[]"}) {
            CHECK(writeText(path, std::string("{\"waterfallRangeMode\":") + bad +
                                      ",\"dbMin\":-95.0,\"dbMax\":-20.0}\n"));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            if (out.waterfallRangeMode != "manual") {
                std::printf("FAIL mode %s with a range of its own loaded as \"%s\"\n", bad,
                            out.waterfallRangeMode.c_str());
            }
            CHECK(out.waterfallRangeMode == "manual");
            CHECK(writeText(path, std::string("{\"waterfallRangeMode\":") + bad + "}\n"));
            out = junkConfig();
            CHECK(ConfigStore::load(path, out, err));
            CHECK(out.waterfallRangeMode == "auto");
        }

        // A pair the loader refuses is reset (both ends), and the mode is then read from what is
        // left: a thin pair with no word is Automatic, not Manual on a window nobody chose.
        CHECK(writeText(path, "{\"dbMin\":-20.0,\"dbMax\":-15.0}\n"));
        out = junkConfig();
        CHECK(ConfigStore::load(path, out, err));
        CHECK(out.waterfallRangeMode == "auto");
        CHECK(out.dbMin == -110.0f && out.dbMax == 0.0f);

        // It is written under its own name, in one of its two spellings, and comes back.
        for (const char* mode : {"manual", "auto"}) {
            AppConfig in;
            in.waterfallRangeMode = mode;
            in.dbMin = -70.0f;
            in.dbMax = -30.0f;
            const std::string text = ConfigStore::serialize(in);
            CHECK(text.find(std::string("\"waterfallRangeMode\": \"") + mode + "\"") !=
                      std::string::npos ||
                  text.find(std::string("\"waterfallRangeMode\":\"") + mode + "\"") != std::string::npos);
            const std::string rt = p("range_mode_roundtrip.json");
            CHECK(ConfigStore::save(rt, in, err));
            out = junkConfig();
            CHECK(ConfigStore::load(rt, out, err));
            CHECK(out.waterfallRangeMode == mode);
            CHECK(out.dbMin == -70.0f && out.dbMax == -30.0f);
        }

        // Exactly 10 dB apart survives a save and a load, which is what "at least 10" means.
        {
            AppConfig in;
            in.waterfallRangeMode = "manual";
            in.dbMin = -50.0f;
            in.dbMax = -40.0f;
            const std::string rt = p("range_mode_tight.json");
            CHECK(ConfigStore::save(rt, in, err));
            out = junkConfig();
            CHECK(ConfigStore::load(rt, out, err));
            CHECK(out.waterfallRangeMode == "manual");
            CHECK(out.dbMin == -50.0f && out.dbMax == -40.0f);
        }

        // THE SAVE DEBOUNCE HAS TO SEE EACH OF THE THREE: the menu's radio keys and sliders call
        // no save of their own, so configsEqual is the only thing that writes the file before a
        // clean exit.
        const AppConfig base;
        CHECK(cfgcmp::configsEqual(base, base));  // control
        AppConfig mode = base;
        mode.waterfallRangeMode = "manual";
        CHECK(!cfgcmp::configsEqual(base, mode));
        CHECK(!cfgcmp::configsEqual(mode, base));
        AppConfig floorMoved = base;
        floorMoved.dbMin = -90.0f;
        CHECK(!cfgcmp::configsEqual(base, floorMoved));
        CHECK(!cfgcmp::configsEqual(floorMoved, base));
        AppConfig ceilingMoved = base;
        ceilingMoved.dbMax = -10.0f;
        CHECK(!cfgcmp::configsEqual(base, ceilingMoved));
        CHECK(!cfgcmp::configsEqual(ceilingMoved, base));
    }

    testSettingsFileGone(g_root);
#ifdef _WIN32
    testReplaceWhileHeld(g_root);
#endif

    const int rc = testSummary("test_config");
    if (rc == 0) {
        std::error_code ec;
        fs::remove_all(g_root, ec);  // success: leave nothing behind
    }
    return rc;
}
