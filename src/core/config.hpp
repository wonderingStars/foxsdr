// Persistent application configuration: one plain aggregate, serialized as
// JSON. The aggregate carries the current app defaults in its member
// initializers so "missing field" and "fresh install" are the same code path:
// start from AppConfig{} and overwrite only what the file provides.
//
// Load semantics (all documented here because callers depend on them):
//   - missing file            -> out = defaults, returns true (first run is
//                                not an error; nothing to report)
//   - unreadable / corrupt /  -> out = defaults, returns false, error says why
//     non-object root
//   - schemaVersion mismatch  -> out = defaults, returns false (a future
//     (present but != 1)         schema may renumber/reinterpret fields, so
//                                trusting any of them would be a guess)
//   - unknown fields          -> ignored (forward compatibility)
//   - missing fields          -> keep their defaults
//   - wrong-typed fields      -> that field keeps its default, the rest load
//                                normally, returns true
//
// Range sanitization on load (bad values are repaired, not rejected — a
// hand-edited file should degrade gracefully, never brick the GUI):
//   - volume      clamped to [0, 1]        (sink contract)
//   - audioBufferMs  0 | 120 | 240 | 480 | 960; anything else -> 0 (automatic).
//                 A value between the steps is not "nearly 240": the sink's
//                 lead only has those four (sink/audio_out.hpp), and a hand-
//                 edited 5000 must not become a 5 s delay.
//   - audioBufferAutoMs  the same set, the same rule: the depth AUTOMATIC had
//                 deepened to when the application last ran (0 = it had not).
//   - splitRatio  clamped to [0.1, 0.9]    (either panel collapsing to zero
//                                           height makes the divider
//                                           ungrabbable — the user could
//                                           never recover by mouse)
//   - dbMin/dbMax must be at least 10 dB apart (core/display_range.hpp,
//     spanIsEnough; exactly 10 is legal, as it is for every writer of the
//     pair - it used to be "more than 10", which threw away a pair the
//     sliders allowed); otherwise BOTH reset to defaults (the display maps
//     dB to pixels via 1/(dbMax-dbMin); a degenerate or inverted span is a
//     divide-by-zero, and clamping only one end would invent a range the
//     user never chose)
//   - waterfallRangeMode  "auto" | "manual"; read AFTER the repair above. A
//     file without it, or with a word that is not one of the two, is "manual"
//     if the pair is anything but -110/0 (before the key existed the pair WAS
//     the window, so a range somebody set is theirs) and "auto" otherwise
//   - sourceKind  must be "siggen" | "file" | "soapy" | "rtlsdr" | "hackrf" |
//     "airspy" | "airspyhf" | "sdrplay" | "mirisdr" | "rx888" | "pluto" |
//     "soundcard" (a sound card's input, settings in `soundCard` below) |
//     "aor" (the native AOR digital-I/Q driver, source/aor_source.hpp) |
//     "hydrasdr" (the HydraSDR RFOne, source/hydrasdr_source.hpp, an Airspy
//     driver given the RFOne's profile) |
//     "rtltcp" (a client for an rtl_tcp server, source/rtl_tcp_source.hpp,
//     its address in `rtlTcpAddr` below);
//     anything else resets to "siggen" (the only source that can never fail
//     to exist). The last nine are the native drivers, which reach their
//     radio without any SoapySDR install at all - six of them over our own
//     WinUSB transport, "sdrplay" through the vendor API the user installed,
//     "pluto" over TCP to the board's own iiod daemon and "rtltcp" over TCP
//     to an rtl_tcp server.
//     EVERY ONE IS ITS OWN KEY AND NOT A FAMILY NAME: they are different USB
//     ids (or no USB at all), different hardware and different bands, and a
//     config that named one must never open another. "airspy" and "airspyhf"
//     are the pair that makes that concrete - one spelling is a prefix of the
//     other - and "mirisdr" is NOT "sdrplay" even though the early RSP1 is a
//     Mirics device: one is driven through the vendor service, the other over
//     the bare MSi2500.
//   - deemphasisIndex clamped to [0, 2]  (the three-entry 50 us / 75 us / off
//                                         combo; an out-of-range index would
//                                         read past that table)
//   - nrStrength  clamped to [0, 1]      (module contract)
//   - agcMode clamped to [0, 4], agcFixedGainDb to [-20, 40], nbThresholdDb to [6, 30] (the blocks' own ranges)
//   - notchFreqHz clamped to [10, 20000] (audible span inside the 48 kHz
//                                         sink's Nyquist; the Notch clamps
//                                         again internally, but a NaN or a
//                                         negative from a hand-edited file
//                                         should never reach a slider)
//   - notchQ      clamped to [0.1, 1000] (the Notch's own useful range)
//   - pluginCatalogueUrl: an EMPTY value resets to PluginRepo::defaultIndexUrl().
//     Anything else is kept verbatim — deliberately, because this field is the
//     enterprise escape hatch (point the browser at your own catalogue) and the
//     component that consumes it already refuses everything it must refuse: a
//     non-https URL never reaches the transport (PluginRepo rule 1), and every
//     download URL inside the fetched index is re-checked there too. Validating
//     the string here as well would only add a second, weaker copy of a rule
//     that has exactly one enforcement point today.
//   - pluginSites: each entry must pass PluginRepo::normaliseSiteUrl (https with
//     a usable host, or a local path); entries that do not, duplicates, the
//     official address and the override above are dropped, and the list is capped
//     at kMaxPluginSites, order kept. A non-array is an empty list.
//   - pluginLastUpdateCheck: a negative value resets to 0 ("never"). A time
//     before the epoch is either a hand-edit or a clock that went backwards,
//     and "never checked" is the only honest reading of either.
//   - pluginTuneAllowed: a non-array resets to empty (no grants), which is the
//     same state a fresh install has. Empty and duplicate entries are dropped,
//     and the list is capped at kMaxTuneGrants — it is a list of plugin names
//     the user ticked, so a file claiming thousands is a hand-edit and the cap
//     stops it becoming a per-tune-request linear scan of arbitrary length.
//     A name that matches no installed plugin is KEPT: a grant must survive a
//     plugin being temporarily removed or renamed aside by the retirement
//     quarantine, or reinstalling would silently re-grant it.
//   - pluginsStopped: the SAME rules, applied by the same code, because it is
//     the same shape of list keyed on the same module file names. A stop the
//     file could not express (an empty name) or states twice (a duplicate) is
//     noise from a hand-edit, and a stopped plugin that is not installed right
//     now must stay stopped for when it comes back.
//     SINCE 0.99.73 THIS LIST IS READ ONCE AND NEVER WRITTEN AGAIN: the application
//     migrates each entry, by plugin id, into pluginRun as "stopped" at the first
//     start after the update, and saves an empty list from then on.
//   - pluginRun: an object of plugin id -> "auto" | "always" | "stopped". A
//     non-object resets to empty (every plugin AUTO, which is what a fresh install
//     has). An entry whose key is empty or longer than 128 bytes, or whose value is
//     not one of the three words, is dropped one entry at a time; the rest survive.
//     At most kMaxTuneGrants entries are kept (the first by key). An id that
//     matches no installed plugin is KEPT, like a stop: a decision about a plugin
//     must survive the plugin being removed for a while.
//   - pluginMuteOverride: the same rules again, from the same code. It lists
//     the plugins whose "mute audio while running" setting DIFFERS from the
//     default their capabilities imply, so a duplicate would be a preference
//     that flipped twice and an empty name a preference for nothing.
//   - keyBindings: the same rules once more, from the same code. Each entry is
//     an "actionId=chord" line for a key the user rebound; an empty line names
//     no action and a line repeated verbatim is one rebind stated twice. What
//     a line MEANS is decided in gui/key_bindings.hpp, not here: an id this
//     build does not know, a missing '=' or a chord it cannot read are each
//     dropped there, one line at a time, so one bad line never costs the user
//     the good ones beside it.
//   - messagesSeen (0.99.79): a non-array resets to empty (nothing marked Seen,
//     which is what a fresh install has). Empty and repeated ids are dropped, and
//     the list is capped at kMaxMessagesSeen KEEPING THE LAST ones - it is oldest
//     first, so unlike the lists above (whose cap keeps the first) the oldest go.
//

// Save semantics: ATOMIC. The JSON is written to a temp file in the target's
// directory, then renamed over the target, so a crash, full disk, or locked
// target leaves either the complete old config or the complete new one on
// disk — never a truncated hybrid. Parent directories are created on demand.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "core/schedule.hpp"
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

// For PluginRepo::defaultIndexUrl(), which IS the default value of
// pluginCatalogueUrl below. Spelling the default as a call rather than as a
// copied string literal is deliberate: the catalogue origin is a security
// -relevant constant, and two copies of it that can drift is exactly how a
// build ends up quietly pointing at the wrong host.
#include "core/airspy_settings.hpp"
#include "core/freq_converter.hpp"
#include "core/patch_presets.hpp"
#include "core/plugin_repo_data.hpp"
#include "core/user_presets.hpp"

namespace cascade::core {

// ONE SAVED RADIO OF THE MULTI-RADIO ENGINE (engine stage 5; docs/multi-radio-records/engine-stages-5-6.md). The top-level keys of AppConfig are RADIO 1
// and stay where they always were; `AppConfig::radios` holds radios 2 to 8, one object each, with the settings a user would expect a radio to come back
// with. Every value is clamped when the file is read (sanitiseSavedRadios); a field the file does not carry keeps the default below, which is "leave what
// the radio opens with" for a number that is 0.
//
//   number          2..kMaxSavedRadios; 0 = the lowest free number (an entry with none, or one that repeats a number)
//   sourceKind      "siggen" (a TEST RADIO on the signal generator) or a scanned device's driver: "soapy", "rtlsdr", "hackrf", "airspy", "airspyhf", "sdrplay",
//                   "mirisdr", "rx888", "aor", "hydrasdr". Anything else (a file, a sound card, the Pluto and rtl_tcp panels) cannot be a second radio: "siggen"
//   args            the device's arguments as the driver was opened with them (empty for the generator)
//   sampleRateHz    0 = the driver's default
//   antenna         the RX port ("" = the driver's default)
//   toneHz          a test radio's tone, Hz from its centre (0 = 25 kHz times its number)
//   centerHz        the AIR frequency at the centre (0 = leave the radio where it opens)
//   mode            a demodulator name ("" = leave); bandwidthHz 0 = the mode's; vfoOffsetHz
//   the rest        squelch, volume, mute, de-emphasis, stereo, noise reduction, AGC, noise blanker, notch, the audio route (0 both, 1 left, 2 right, 3 none)
//   running         the radio was running when it was saved (restored running)
// Gains are NOT here: they are per DEVICE (autoGainByRadio, manualGainByRadio, airspy, ppm, biasTee, converters) and come back when that device opens.
// One slot of the manual notch bank (dsp/notch_bank.hpp): 0..9, a frequency 20..21600 Hz, a -3 dB width 1..2000 Hz, on or off. Written only for a slot that is on or was moved.
struct ManualNotchSetting {
    int slot = 0;
    double hz = 1000.0;
    double widthHz = 50.0;
    bool on = false;
    bool operator==(const ManualNotchSetting&) const = default;
};
// Made safe: slots outside 0..9, a slot already taken and a non-finite number are dropped; the numbers are clamped.
std::vector<ManualNotchSetting> sanitiseNotchBank(std::vector<ManualNotchSetting> in);

inline constexpr int kMaxSavedRadios = 7;   // radios 2..8; the engine's kMaxReceivers is 8 (radio 1 is the top-level keys)
struct SavedRadio {
    int number = 0;
    std::string sourceKind = "siggen";
    std::string args;
    double sampleRateHz = 0.0;
    std::string antenna;
    double toneHz = 0.0;
    double centerHz = 0.0;
    std::string mode;
    double bandwidthHz = 0.0;
    double vfoOffsetHz = 0.0;
    double squelchDb = -50.0;
    bool squelchAuto = false;
    double volume = 0.5;
    bool muted = false;
    int deemphasisIndex = 0;
    bool stereoEnabled = true;
    bool nrEnabled = false;
    double nrStrength = 0.5;
    int agcMode = 0;
    double agcFixedGainDb = 0.0;
    bool nbEnabled = false;
    double nbThresholdDb = 15.0;
    // Tone squelch (engine wiring lane 1): 0 Off, 1 CTCSS, 2 DCS; the tone in Hz (0 any, else one of the 50); the DCS code written as digits (0 any, else one of
    // the 83); its polarity (0 any, 1 normal, 2 inverted); the tone remover. A file without the keys loads as Off. A value that is not one of the table's is
    // dropped to "any" by the loader (dsp/tone_squelch.hpp).
    int toneSquelchKind = 0;
    double toneSquelchHz = 0.0;
    int toneSquelchCode = 0;
    int toneSquelchPolarity = 0;
    bool toneRemove = false;
    int meterUnits = 0;   // S-meter display units, 0 dBFS / 1 S / 2 dBm (engine wiring lane 1)
    int nrMethod = 0;     // noise-reduction method, 0 standard / 1 spectral / 2 line enhancer (engine wiring lane 1)
    double cwPitchHz = 700.0;   // the CW sidetone pitch, 300..1200 Hz (engine wiring lane 1)
    std::vector<double> eqDb;   // the equaliser: empty (flat) or eight gains, dB -12..+12 (engine wiring lane 1)
    int audioHighPassHz = 0;    // 0 / 100 / 300
    int audioLowPassHz = 0;     // 0 / 2400 / 3000 / 6000
    bool noiseSquelchOn = false;           // the FM noise squelch (engine wiring lane 1)
    double noiseSquelchThresholdDb = -30.0;   // -90..0
    double noiseSquelchTailMs = 100.0;        // 0..2000
    int spectrumFftSize = 1024;           // the spectrum's FFT size, a power of two 1024..131072 (engine serial lane A)
    int spectrumWindow = 3;               // 0 rectangular / 1 Hann / 2 Hamming / 3 Blackman-Harris / 4 flat-top
    double spectrumFrameRateHz = 0.0;     // 0 automatic, else 1..120
    int iqCorrect = 0;     // the I/Q correction bits: 1 DC removal, 2 balance, 4 swap I/Q (engine serial lane A)
    bool afcOn = false;               // automatic frequency control (engine serial lane A)
    double afcPullInHz = 2500.0;      // 50..20000
    bool cwPeakOn = false;            // the CW peak filter (engine serial lane A)
    double cwPeakWidthHz = 100.0;     // 30..500
    double cwPeakBoostDb = 12.0;      // 0..24
    int stereoPlaceMode = 0;          // 0 off / 1 pan / 2 pseudo-stereo / 3 binaural (engine serial lane A)
    double stereoPlaceValue = 0.0;    // the pan -1..1, the amount 0..1 or the azimuth -90..90
    int vfoActive = 0;               // VFO A / B: the active letter (engine serial lane A)
    double vfoOtherHz = 0.0;         // the other letter's frequency, Hz (0 = never set)
    int vfoOtherMode = 0;            // its mode, 1-based FOXAPI_DEMOD_* (0 = never set)
    double vfoOtherBwHz = 0.0;       // its bandwidth, Hz
    int recordIqFormat = 0;          // baseband I/Q takes: 0 float32 / 1 int16 (engine serial lane A)
    int recordAudioFormat = 0;       // audio takes: 0 int16 / 1 int24 / 2 float32
    bool ctun = false;               // centre tuning (engine serial lane A)
    int filterShape = 0;           // the channel filter shape: 0 default / 1 sharp / 2 medium / 3 soft (engine serial lane A)
    std::vector<ManualNotchSetting> notchBank;   // the manual notch bank: only the slots that are on or were set (engine wiring lane 1)
    bool notchEnabled = false;
    double notchFreqHz = 1000.0;
    double notchQ = 30.0;
    bool autoNotch = false;
    int audioRoute = 0;
    bool running = false;
    bool operator==(const SavedRadio&) const = default;
};

// The entries as a file may have them, made safe: not an array of objects is empty; at most kMaxSavedRadios kept (the first ones); every number clamped; a
// number outside 2..8 or already taken becomes 0 (lowest free). Duplicate DEVICES are kept here - the engine's ledger refuses the second at restore, by name.
std::vector<SavedRadio> sanitiseSavedRadios(std::vector<SavedRadio> in);

struct AppConfig {
    int schemaVersion = 1;
    // "siggen"|"file"|"soapy"|"rtlsdr"|"hackrf"|"airspy"|"airspyhf"|
    // "sdrplay"|"mirisdr"|"rx888"|"pluto"|"soundcard"|"aor"|"hydrasdr"|"rtltcp"
    std::string sourceKind = "siggen";
    // RX antenna port for a Soapy device, e.g. "TX/RX" or "RX2" on a B200.
    // Empty means "whatever the driver defaults to", which is what every
    // pre-existing config will say. It is persisted because the port is a
    // property of how the radio is CABLED, not of a session: a user who has
    // an antenna on TX/RX must not have to reselect it every launch, and
    // picking the wrong one produces a working-looking receiver that hears
    // essentially nothing.
    std::string soapyAntenna;
    std::string soapyArgs;                  // kwargs of the last soapy device
    // LOOK FOR NETWORK USRPs (2026-09-25), OFF BY DEFAULT. The device scan
    // asks UHD for USRPs only when one could be here: an Ettus/NI USRP on the
    // USB bus, or a saved source that is one (core/device_scan_plan.hpp,
    // soapyDriversWithNoHardware). A USRP on the network - N2xx, X3xx, N3xx,
    // E3xx - or on PCIe is on no USB bus, so it is only looked for when this
    // is on. Field report F204602B5329B268: UHD's probe killed the scan's
    // child on a machine whose only radio was an SDRplay.
    bool lookForNetworkUsrps = false;
    // "Do not offer to close plugins when the computer is short" (lane TB1, 0.99.120; core/plugin_pressure.hpp). Off by default, so the offer IS made.
    // The program never closes a plugin by itself when the computer is short of processor time: it says so and offers, and this is the one switch.
    bool pluginPressureOfferOff = false;
    // "DON'T SHOW THIS AGAIN" on the RADIO SETUP page (2026-10-06,
    // core/radio_setup.hpp). The page opens by itself, once a launch, for a
    // person whose machine shows no radio the program can use; this is the
    // tick that stops it. OFF by default, so every config written before this
    // build - every install that has never seen the page - gets it. It stops
    // only the page raising itself: the key in the Source section still opens
    // it, and the check still runs and logs.
    bool radioSetupDontShow = false;
    // ARGS OF THE LAST NATIVE DEVICE, and a SEPARATE FIELD from soapyArgs on
    // purpose rather than one shared slot with sourceKind deciding which
    // grammar it holds.
    //
    // They are different grammars fed to different openers: soapyArgs is a
    // SoapySDR kwargs markup string ("driver=rtlsdr, serial=00000001") that
    // goes to SoapySource::open, nativeArgs is "serial=00000001" or "index=0"
    // that goes to a native driver's own open() - and for the Pluto, which is
    // not on the USB bus at all, "uri=ip:192.168.2.1". More importantly the
    // application needs BOTH AT ONCE: the prefer-native rule
    // (gui::preferNativeFor) reads the saved SOAPY args to learn which driver
    // and which serial a config meant, opens the native driver instead, and
    // must still have those Soapy args to fall back to when the native driver
    // refuses the tuner (one it cannot identify, or an E4000 it leaves to SoapySDR). One shared field
    // would be overwritten by whichever family opened last, and the fallback
    // would have nothing left to fall back to.
    std::string nativeArgs;
    // THE BIAS TEE, ONE BOOL FOR ALL OF THEM, and the only setting in this
    // file that puts POWER on a connector rather than changing what is heard.
    //
    // It is persisted because a mast-head amplifier does not stop needing its
    // 4.5 V because the application was closed, and a user who has to re-tick
    // it on every launch is a user who will one day not notice it is off and
    // spend an evening wondering why the band is dead. It defaults to false,
    // which is what every config written before 0.92.0 loads as and the only
    // safe answer for a receiver that may be plugged into something that does
    // not expect power.
    //
    // PER RADIO, FOR EVERY FAMILY (repair round 1 of the deck's bias tee key,
    // 2026-09-25): radio key (core::biasTeeRadioKey - "<kind>|serial=<serial>",
    // or "<kind>|<args>" for a radio with no serial) -> what the user last
    // switched it to and the radio accepted. Stored as the object "biasTee".
    // An "on" is only ever written for a serial-named radio, and is put back
    // only on that radio at its own open; an "off" may be kept for any radio
    // (it keeps an RTL-SDR whose EEPROM forces the bias tee on, off). The rules:
    // core/bias_tee.hpp (biasTeeRemember, biasTeeAfterOpen). EMPTY BY DEFAULT.
    //
    // WHAT IT REPLACED, AND WHAT A LOAD DOES WITH IT. "nativeBiasT" was ONE
    // bool that every HackRF, Airspy, Airspy HF+, SDRplay, Mirics and RX888
    // opened with, so an "on" given for one radio's mast-head amplifier
    // powered the next radio of any of those families. It is NOT carried
    // over: a load reads past it and the next save drops it, which errs
    // towards no power (a user who wants it on switches it on once more, and
    // from then on it is that radio's own). "rtlBiasTArgs"/"rtlBiasT" - the
    // RTL-SDR's memory of ONE dongle, already per radio - IS carried over into
    // this map, under the same rules (an "on" only for a serial-named dongle).
    std::map<std::string, bool> biasTee;
    // THE UP- OR DOWN-CONVERTER IN FRONT OF EACH RADIO (0.99.36), remembered
    // per radio like the RTL-SDR's bias tee: radio key (core::converterRadioKey
    // - "siggen", "file", or "<kind>|<args>") -> mode, local oscillator and
    // whether it inverts. Stored as the list "converters", each entry
    // {"radio", "mode": "off"|"up"|"down", "loHz", "inverted"}. EMPTY BY
    // DEFAULT, so every radio starts with no converter; a mode the file spells
    // any other way reads as "off", an LO outside core::converterLoValid turns
    // that entry off, entries with no radio are dropped and the list is capped
    // at core::kMaxConverterRadios (core::sanitiseConverters).
    std::map<std::string, ConverterSetting> converters;
    // THE CRYSTAL CORRECTION (0.99.56, core/ppm_correction.hpp): ONE switch
    // for the application ("ppmCorrection", default false - off is exactly the
    // behaviour before it existed) and a value PER RADIO, because a crystal's
    // error belongs to one radio: radio key (core::ppmRadioKey - "<driver>|
    // serial=<serial>", or "<kind>|<args>" for a radio with no serial) -> ppm,
    // positive when the crystal runs fast. Stored as the object "ppm". EMPTY BY
    // DEFAULT; on load a value that is not a number is skipped, the rest are
    // clamped to +/-200 and rounded to 0.1, a 0 is dropped (it is what a
    // missing entry means) and the map is capped (core::sanitisePpmValues).
    bool ppmCorrection = false;
    std::map<std::string, double> ppm;
    // EACH AIRSPY R2 / MINI's GAIN MODE, GAINS AND DECIMATION (0.99.41),
    // remembered per radio under the bias tee's key ("airspy|serial=<serial>")
    // - see core/airspy_settings.hpp. Stored as the object "airspy", each
    // value {"mode": "linear"|"sensitive"|"free", "linearity", "sensitivity",
    // "lna", "mixer", "vga", "lnaAgc", "mixerAgc", "decimation"}. EMPTY BY
    // DEFAULT, so an Airspy opens as its driver opens it (Free mode, 8/8/8,
    // no decimation) until the user changes something on it; every value is
    // clamped on load (core::sanitiseAirspySettings).
    std::map<std::string, AirspySetting> airspy;
    // EACH RADIO'S AUTOMATIC GAIN SWITCH (0.99.73), remembered per radio under
    // the bias tee's key (core::biasTeeRadioKey - "<driver>|serial=<serial>", or
    // "<driver>|<args>" for a radio with no serial) -> whether the Source
    // section's "Auto gain" box was ticked when the user last changed it and the
    // radio accepted the change. Stored as the object "autoGainByRadio". The
    // owner's words: "remember last state of auto gain ... so it always does
    // that". Before this every radio but the Airspy was forced back to manual
    // gain at every open, so a radio left on auto gain came back on manual gain
    // after every restart. An "off" is remembered as well as an "on" (a radio
    // set back to manual stays manual); nothing is removed at open, so the map
    // keeps the radios that are not plugged in. Unlike the bias tee there is no
    // serial gate on an "on": auto gain puts nothing on a connector, and a radio
    // known only by position that comes back ticked is visibly ticked. The
    // Airspys are not in it (their AGC switches are part of the gain mode
    // AppConfig::airspy already holds). EMPTY BY DEFAULT, which is today's
    // behaviour: every radio opens on manual gain. Element-wise tolerant on
    // load: an entry that is not a bool, or whose key is not "<kind>|<args>", is
    // skipped, and the map is capped at core::kBiasTeeMemoryCap.
    std::map<std::string, bool> autoGainByRadio;
    // EACH RADIO'S MANUAL GAIN (0.99.75), remembered per radio under the same key as
    // the two memories above (core::biasTeeRadioKey) -> the stages the user has set
    // and what the radio held after it took each one, as (stage name, dB) pairs
    // SORTED BY STAGE NAME (so a file round-trips to the same vector: a JSON object
    // comes back in key order). Stored as the object "manualGainByRadio":
    // { "<key>": { "<stage>": dB, ... } }. The owner runs a B200 at 76 dB, and every
    // open pushed a mid-dial 30 dB into each stage of a Soapy radio (adoptDeviceMirrors:
    // kSoapyGainDefaultDb) and nothing remembered the number the hand had chosen, so
    // every start began 46 dB down.
    //
    // WRITTEN when the USER changes a stage and the radio accepts it - the Source
    // section's sliders, the top bar's GAIN dial, the scope face's GAIN knob and a
    // browser's gain control - with the radio's READBACK (it quantises), and never by
    // the open's own 30 dB push, never by the restore itself and never while auto gain
    // is on (a radio gaining itself reports its own choice, not the user's). PUT BACK
    // at open, on an ordinary open and not a recovery reopen, after the push and the
    // mirror readback and before the remembered auto gain is re-applied, for the stages
    // the radio still reports, clamped to each stage's own range; the mirror is then
    // read back so the dial shows what the radio took. Not for an Airspy: its gains
    // are part of its gain mode, which AppConfig::airspy already remembers.
    //
    // EMPTY BY DEFAULT, which is today's behaviour. Element-wise tolerant on load: a
    // radio whose value is not an object or whose key is not "<kind>|<args>" is
    // skipped, a stage whose value is not a finite number is skipped (and a stage
    // with no name), the first kMaxManualGainStages stages of a radio are kept, and at
    // most core::kBiasTeeMemoryCap radios. A radio left with no stage is dropped.
    static constexpr std::size_t kMaxManualGainStages = 16;
    std::map<std::string, std::vector<std::pair<std::string, double>>> manualGainByRadio;
    // WHERE THE PLUTO IS, and it is a field of its own because it is the one
    // radio FoxSDR cannot find by looking.
    //
    // Every other source is DISCOVERED - a USB walk, a vendor service, a
    // module's own list - so its args are written only once something real
    // has been found and opened, and nativeArgs is that. A network cannot be
    // walked, so the Pluto's address is TYPED, and what the user typed has to
    // survive a launch whether or not the board answered: an address that is
    // wrong by one digit, or right but with the board unplugged, must come
    // back in the box on the next start so it can be corrected rather than
    // retyped from nothing. nativeArgs still carries "uri=<this>" once a
    // Pluto actually opens, exactly as it carries a serial for the others, so
    // the restore and the remembered-radio rule need no special case.
    //
    // The default is the address the board's own USB Ethernet gadget serves
    // out of the box, which is what an ADALM-Pluto on a cable answers at.
    std::string plutoUri = "ip:192.168.2.1";
    // WHERE THE RTL_TCP SERVER IS, "host" or "host:port" (an IPv6 literal in
    // brackets when it carries a port) - the Pluto's field in every respect:
    // typed rather than discovered, kept whether or not the server answered so
    // a wrong address comes back to be corrected, and carried as
    // "rtltcp=<this>" in nativeArgs once a server really opens. The default is
    // the server's own, on this machine at its default port. An empty value on
    // load falls back to it.
    std::string rtlTcpAddr = "127.0.0.1:1234";
    std::string iqFilePath;
    // THE SOUND CARD SOURCE's settings (sourceKind "soundcard"), kept whether
    // or not it is the source in use - the same rule as iqFilePath and
    // plutoUri: what the user set up comes back in the Source section next
    // time, and a card that was unplugged for one session is still named
    // when it is plugged back in. The card is named by device NAME and host
    // API, never by index (source/soundcard_source.hpp says why). Validation
    // on load: format other than "real"/"iq" -> "real"; channel clamped to
    // 0/1; a rate outside [8 kHz, 768 kHz] or not finite -> 48 kHz; a centre
    // that is not finite -> 0.
    struct SoundCard {
        std::string device;
        std::string hostApi;
        double rateHz = 48000.0;
        std::string format = "real";  // "real" (one channel, 0..rate/2) | "iq" (stereo)
        int channel = 0;              // real: 0 = left, 1 = right
        bool swapIq = false;          // iq: right is I
        double centreHz = 0.0;        // iq: what the external receiver is tuned to
        bool operator==(const SoundCard&) const = default;   // (core/config_halves.cpp compares every field it owns)
    };
    SoundCard soundCard;
    double centerHz = 100000000.0;
    std::string mode = "WFM";
    double bandwidthHz = 150000.0;
    // THE PASSBAND SET BY HAND, PER MODE (lane E18, testers on 0.99.117: a mode change wiped a passband they had set): mode name (core/receiver_tables.hpp
    // kModeNames) -> Hz. The engine writes an entry when a hand sets the width (the slider, the list, a drag, an FM width, CAT) and gives it back when that mode is
    // entered again; a preset's, a bookmark's and a recalled tune's widths are not written. The key `modePassbandHz` is written only when there is an entry, so a
    // user who never set one gains no key; an older build ignores it (and drops it if it saves). A name that is no mode and a width that is no width are dropped.
    std::map<std::string, double> modePassbandHz;
    float squelchDb = -120.0f;
    // AUTOMATIC SQUELCH (0.99.74, the top bar's SQUELCH knob and its AUTO key): while true
    // the threshold is not the user's but follows the measured noise floor - 8 dB above it
    // (core/noise_floor_tracker.hpp) - and squelchDb above records where it last stood, so a
    // restart begins from it until the first measurement. Off by default, and switched off by
    // a hand on the knob, the Radio section's slider, the squelch keys or the web control.
    // ONE FLAG FOR BOTH SQUELCHES: while the Airband monitor listens the same dial and key act
    // on the monitor's own squelch (not saved) and AUTO is the monitor's "Above the noise"
    // rule, median channel level plus 8 dB, re-applied while it is lit; the Airband section's
    // slider and key switch it off too.
    bool squelchAuto = false;
    float volume = 0.5f;
    // THE AUDIO BUFFER (0.99.73, the Sinks rail): how much sound is held back
    // before it plays. 0 is AUTOMATIC - 120 ms, deepened by itself through 240,
    // 480 and 960 ms when this computer falls behind (sink::nextAudioLead) and,
    // since 0.99.83, eased back one rung per quarter hour of quiet minutes
    // (sink::audioLeadAfterQuietMinutes); 120, 240, 480 or 960 is a FIXED buffer
    // that never steps. Anything else on load becomes 0.
    int audioBufferMs = 0;
    // THE OUTPUT THE PERSON CHOSE (0.99.122): its name and which Windows interface listed it ("mme" or "wasapi"), never its number, which changes.
    // Both empty - also what a file without them says - is "no choice": the Windows default, followed. A saved output that is not there stays saved.
    // The name stays in this file: it goes into no log line and no report.
    std::string audioOutputName;
    std::string audioOutputInterface;
    // THE DEPTH AUTOMATIC HAD REACHED (0.99.73, a follow-up to the item above): written when a
    // minute's starved callbacks deepened the buffer - and lowered again, since 0.99.83, when a
    // quiet quarter hour stepped the buffer back down (at the 120 ms floor it is 0 once more) - so
    // that the next launch starts there instead
    // of paying the same three bad minutes again on a computer that is slow every time. Read only
    // while audioBufferMs is 0 (a fixed setting ignores it), and only ever to START deeper:
    // never below the 120 ms default, never above 960. Choosing AUTOMATIC by hand, from a fixed
    // value, forgets it - that is the person asking for a fresh start. Same legal set as
    // audioBufferMs; 0 means "AUTOMATIC has never had to deepen".
    int audioBufferAutoMs = 0;
    float dbMin = -110.0f, dbMax = 0.0f;
    // WHICH WINDOW THE SPECTRUM AND THE WATERFALL ARE DRAWN THROUGH (0.99.76; see
    // core/display_range.hpp): "auto" - the program's own, -110 to 0 dB on the receiver and a
    // window fitted to the signal on a patch Spectrum part - or "manual", where dbMin and dbMax
    // above are the user's floor and ceiling on all of them. dbMin/dbMax are KEPT under "auto" as
    // the pair Manual returns to, so choosing Automatic and Manual again loses nothing.
    //
    // A DIALOGUE WITH EVERY OLD FILE: before this key the pair was the window (the Display
    // section's Min dB and Max dB), so a file with no mode and a pair other than -110/0 loads as
    // "manual" - a range somebody set is theirs. An unknown word is read the same way; the loader
    // normalises to one of the two spellings.
    std::string waterfallRangeMode = "auto";
    float splitRatio = 0.4f;
    double vfoOffsetHz = 300000.0;
    double sampleRateHz = 2000000.0;

    // --- P7 feature settings --------------------------------------------------
    // Defaults are the app's own defaults, chosen so an existing installation
    // sounds and looks exactly as it did before these fields existed: every
    // audio processor OFF (noise reduction, notch, auto-notch), de-emphasis
    // on the global 50 us default. The two that default ON are the ones whose
    // "off" state would be a missing feature rather than a preserved
    // behaviour: broadcast stereo decoding (inert outside WFM, and inert
    // inside it until a real 19 kHz pilot locks) and the band-plan overlay
    // (inert unless band plan files are actually installed).
    bool stereoEnabled = true;
    int deemphasisIndex = 0;  // 0 = 50 us, 1 = 75 us, 2 = off (kDeemphUs order)
    bool nrEnabled = false;
    float nrStrength = 0.5f;
    // AGC choice and noise blanker (multi-radio lane C; docs/multi-radio-records/agc-nb-wiring.md). agcMode is FOXAPI_AGC_* (0 Auto, 1 Fast,
    // 2 Medium, 3 Slow, 4 Off); agcFixedGainDb is the gain Off applies; the threshold is dB above the average magnitude. A file without the keys
    // loads as Auto, 0 dB, blanker off, 15 dB: the audio as it always was.
    int agcMode = 0;
    float agcFixedGainDb = 0.0f;
    bool nbEnabled = false;
    float nbThresholdDb = 15.0f;
    int toneSquelchKind = 0;
    double toneSquelchHz = 0.0;
    int toneSquelchCode = 0;
    int toneSquelchPolarity = 0;
    bool toneRemove = false;
    int meterUnits = 0;   // S-meter display units, 0 dBFS / 1 S / 2 dBm (engine wiring lane 1)
    int nrMethod = 0;     // noise-reduction method, 0 standard / 1 spectral / 2 line enhancer (engine wiring lane 1)
    double cwPitchHz = 700.0;   // the CW sidetone pitch, 300..1200 Hz (engine wiring lane 1)
    std::vector<double> eqDb;   // the equaliser: empty (flat) or eight gains, dB -12..+12 (engine wiring lane 1)
    int audioHighPassHz = 0;    // 0 / 100 / 300
    int audioLowPassHz = 0;     // 0 / 2400 / 3000 / 6000
    bool noiseSquelchOn = false;           // the FM noise squelch (engine wiring lane 1)
    double noiseSquelchThresholdDb = -30.0;   // -90..0
    double noiseSquelchTailMs = 100.0;        // 0..2000
    int spectrumFftSize = 1024;           // the spectrum's FFT size, a power of two 1024..131072 (engine serial lane A)
    int spectrumWindow = 3;               // 0 rectangular / 1 Hann / 2 Hamming / 3 Blackman-Harris / 4 flat-top
    double spectrumFrameRateHz = 0.0;     // 0 automatic, else 1..120
    int iqCorrect = 0;     // the I/Q correction bits: 1 DC removal, 2 balance, 4 swap I/Q (engine serial lane A)
    bool afcOn = false;               // automatic frequency control (engine serial lane A)
    double afcPullInHz = 2500.0;      // 50..20000
    bool cwPeakOn = false;            // the CW peak filter (engine serial lane A)
    double cwPeakWidthHz = 100.0;     // 30..500
    double cwPeakBoostDb = 12.0;      // 0..24
    int stereoPlaceMode = 0;          // 0 off / 1 pan / 2 pseudo-stereo / 3 binaural (engine serial lane A)
    double stereoPlaceValue = 0.0;    // the pan -1..1, the amount 0..1 or the azimuth -90..90
    int vfoActive = 0;               // VFO A / B: the active letter (engine serial lane A)
    double vfoOtherHz = 0.0;         // the other letter's frequency, Hz (0 = never set)
    int vfoOtherMode = 0;            // its mode, 1-based FOXAPI_DEMOD_* (0 = never set)
    double vfoOtherBwHz = 0.0;       // its bandwidth, Hz
    int recordIqFormat = 0;          // baseband I/Q takes: 0 float32 / 1 int16 (engine serial lane A)
    int recordAudioFormat = 0;       // audio takes: 0 int16 / 1 int24 / 2 float32
    bool ctun = false;               // centre tuning (engine serial lane A)
    int filterShape = 0;           // the channel filter shape: 0 default / 1 sharp / 2 medium / 3 soft (engine serial lane A)
    std::vector<ManualNotchSetting> notchBank;   // the manual notch bank: only the slots that are on or were set (engine wiring lane 1)
    bool notchEnabled = false;
    double notchFreqHz = 1000.0;
    double notchQ = 30.0;
    bool autoNotch = false;
    bool bandPlanOverlay = true;
    // FOLLOW THE BAND PLAN'S MODE WHEN RETUNING (a beta tester, 2026-11-09; the
    // typed-frequency rule of 0.99.83 widened to every band switch): a retune
    // that lands in a DIFFERENT band of the plan - typed, clicked on the
    // spectrum, a bookmark, the web remote - adopts that band's conventional
    // demodulator (core/band_mode.hpp: LSB below 10 MHz, USB above, AM for
    // broadcast...), while a mode changed by hand afterwards stays until the
    // next switch and a retune within the same band never touches it. The
    // ENGINE applies it (Engine::applyCommand), so every client follows the
    // one rule; the Radio section of both windows carries the checkbox. On by
    // default, as the typed rule always was.
    bool bandPlanFollowMode = true;
    // Which band plan is active: the `id` of a plan in resources/bandplans,
    // loaded together with the chain of plans it refines.
    //
    // Defaults to "world" — the allocations that are identical in all three
    // ITU regions — because the alternative defaults are all wrong somewhere.
    // Merging every installed plan (what an empty string still means, and what
    // the code did before there were plans for more than one region) overlays
    // Region 1 on Region 2, which disagree about 40 m, mediumwave and the FM
    // broadcast edges; and defaulting to any one region is simply incorrect
    // for most of the planet. "world" is the only choice that is never wrong,
    // and the picker is one click from the right regional plan.
    // THE PATCH, as core/patch_io.hpp writes it: a small line-based
    // document stored as one string. It lives in the config rather than
    // in a file of its own so it inherits the config's crash-safe write
    // (temp file, flush, rename) and its off-thread save, both of which
    // exist because of a real hang report and neither of which is worth
    // reimplementing for a second document.
    std::string patch;
    // THE PATCH PAGE'S NAMED PRESETS: whole patches saved under a name, each
    // text exactly what patch_io writes - see core/patch_presets.hpp for the
    // rules. Sanitized on load by sanitisePatchPresets, entry by entry: a
    // malformed entry, a bad name, an oversized text or one parse() does not
    // read is dropped with a line in the log, and the rest survive.
    // patchPresetPrevious is the reserved "(previous patch)" slot - the patch
    // the last preset load replaced - under the same text rules.
    std::vector<PatchPreset> patchPresets;
    std::string patchPresetPrevious;
    // MY TEMPLATES (the patch page's Quick Start, QS1): single workflows the
    // user saved to the gallery - a name and a patch document of one radio and
    // that workflow's parts, under the presets' own rules (patch_presets.hpp).
    std::vector<PatchPreset> patchTemplates;
    // WHICH FACE THE MAIN WINDOW SHOWS (0.99.40, the owner: "display the patch
    // panel as the main"): "patch" - the patch canvas fills the area the
    // spectrum and waterfall use - or "receiver", the spectrum and waterfall.
    // "patch" is the default, so a fresh install opens on the patch view.
    //
    // RESTORED, and it is the one exception to startupState() below: the
    // owner asked for the patch as the main view, and the main view is not a
    // window that opens itself - it is which of the window's two faces is
    // showing, and the last one chosen comes back. Showing it starts nothing:
    // a patch still only runs from its own START key. The loader keeps only
    // the two names; anything else opens on "patch".
    std::string mainView = "patch";
    // THE FUNCTION SELECT RAIL FOLDED TO A STRIP (0.99.49 beta feedback, a
    // small laptop): the "<<" key in the rail's title row folds it, ">>" on
    // the strip opens it. A layout preference, not a window, so startupState
    // keeps it like mainView.
    bool railCollapsed = false;
    // THE STATUS COLUMN FOLDED TO A STRIP (0.99.74 beta feedback): "Just like
    // you added the << and >> to expand and collapse the Function Select panel
    // on the left side, can you do this for the right side Status panel?" The
    // ">>" key in the column's title row folds it, "<<" on the strip opens it.
    // Like railCollapsed, a layout preference and not a window, so startupState
    // keeps it.
    bool statusCollapsed = false;
    // THE DISPLAY SECTION OPEN (0.99.74, a tester: "When I open FoxSDR and go
    // to the VIEW tab, the DISPLAY menu is always expanded. Can you have this
    // default to closed or remember the last status"). False - folded - on a
    // fresh install and for a config from before 0.99.74, and whatever the
    // user last left it as after that: opening or folding the section's header
    // in the SYSTEM bank changes it. A layout preference like railCollapsed,
    // not a window, so startupState keeps it. The section's other open/closed
    // states are still per session; this is the one the tester asked for.
    bool displayOpen = false;
    std::string bandPlanSelection = "world";

    // Ribbon size and segment-colour palette for the overlay above (issue #1:
    // "Band plan I think needs to be a bit bigger on the top, would be nice
    // to see a few options for size and maybe colour"). Both default to
    // today's only behaviour, so an existing install looks exactly as it did
    // until the user opens the picker in the Display section.
    //
    // "small" | "medium" | "large" — see gui::bandRibbonGeometry for the
    // actual figures each one draws.
    std::string bandPlanSize = "small";
    // "classic" | "vivid" | "mono" — see gui::bandPlanPaletteColor.
    std::string bandPlanPalette = "classic";
    // WHICH FACE THE FREQUENCY COUNTER WEARS: "nixie" (the plate as it has
    // been drawn since 0.88.0), "neon" or "plain". GitHub issue #1 asked to
    // "swap the frequency display for easier to read display? Maybe a neon
    // effect or something that stands out", so the two new faces letter a
    // much larger, higher-contrast figure in the same ten cells.
    //
    // DEFAULTS TO THE EXISTING PLATE, and an unknown value loads as that
    // default rather than as nothing: this file is user-editable, and a typo
    // must leave the deck looking like itself. The vocabulary itself lives
    // with the painter, in core/tune_control.hpp (tunerStyleFromName) - a
    // config string is the NAME of a style, and what the name means belongs
    // where the cells are painted.
    std::string tunerDisplayStyle = "nixie";

    // WHICH FACE EACH BENCH METER WEARS, picked by right-clicking the meter
    // itself (an Italian user on 0.99.42: "is it possible to customise the
    // VU meter, choosing between 3 or 4 different VU meters?"): "classic"
    // (the arc-and-needle face drawn since 0.87.0), "needle" (a moving-coil
    // VU with a filled red zone), "led" (a segmented bar) or "peak" (a
    // PPM-style bar). The two meters - SAMPLE RATE and VOLUME - keep
    // separate settings, on the tunerDisplayStyle rule above: DEFAULTS TO
    // THE EXISTING FACE, and an unknown value loads as that default rather
    // than as nothing, because the file is user-editable and a typo must
    // leave the deck looking like itself. The vocabulary lives with the
    // painter, in gui/meter_styles_math.hpp (meterStyleFromName).
    std::string meterStyleVolume = "classic";
    std::string meterStyleRate = "classic";

    // E39: THE SOURCE PANEL'S ADVISORY, FOLDED. A tester at 0.99.117 found the advisory card in SIGNAL > Source took a lot of room. The person folds it to one line with
    // the same > / V mark as every other fold; this holds the SIGNATURE (a 16-digit hex hash of its tone and text) of the advisory they folded, "" = not folded. A different
    // advisory, or one that turns more serious, has a different signature and so shows in full again - a warning never seen is never hidden. Interface half.
    std::string sourceAdvisoryFolded;

    // --- the interface theme (2026-09-25) ------------------------------------
    // WHICH OF THE SIX LOOKS the application wears: "today" (the bench as it
    // has been), "classic-xl", "night", "glass", "daylight" or "field" - the
    // foxsdr-ui/1 preset names, and the vocabulary gui::theme::themeFromKey
    // reads. Defaults to "today" and an unknown value loads as "today", on the
    // tunerDisplayStyle rule: the file is user-editable and a typo must leave
    // the application looking like itself.
    std::string uiTheme = "today";
    // THE COUNTER'S OWN SETTINGS, which a theme sets when it is picked and the
    // user may change afterwards (the counter's right-click menu, or Display):
    // the figures at 1x or 2x (clamped to 1..2 on load), whether the UP/DN
    // tuner switches stand under them, and how large every OTHER live figure
    // is drawn (foxsdr-ui/1 sizes.readings, clamped to 1.0..3.0).
    int counterScale = 1;
    bool counterSwitches = true;
    float readingsScale = 1.0f;

    // --- the interface SIZE (2026-09-28, gui/ui_scale.hpp) -------------------
    // "auto" (the default: follows the monitor's own Windows/X11/Wayland
    // display scaling, continuously) or one of "100"/"125"/"150"/"175"/"200"/
    // "250" - a fixed percent, chosen in Display or by Ctrl+=/Ctrl+-/Ctrl+0,
    // that overrides what the monitor reports. A tester on a 4K panel: "the
    // fonts are too small, I tried other settings in the View tab but
    // couldn't make it bigger" - this is that setting. Unknown text (an older
    // build's value, a hand edit) loads as "auto" on the tunerDisplayStyle
    // rule, never as a refusal to start.
    std::string interfaceScale = "auto";

    // --- Language and country (core/i18n.hpp, core/countries.hpp) -----------
    // The interface language as the user chose it: "auto" follows the
    // operating system's language when the build carries a catalogue for it,
    // "en" is English, anything else a catalogue code ("pt-BR", "de").
    // Stored AS CHOSEN, not as resolved - "auto" must stay "auto" so that a
    // later catalogue for the user's own language is picked up without them
    // asking - and validated where it is applied, like bandPlanSelection:
    // i18n::resolve answers English for a code this build does not carry.
    std::string language = "auto";
    // ISO 3166-1 alpha-2 code of the country the user says they are in, or ""
    // for not chosen. Choosing one sets bandPlanSelection to that country's
    // plan at the moment of choosing; it is not re-applied at start-up, so a
    // plan picked by hand in Display afterwards stays picked. Never sent
    // anywhere: the usage report's payload is listed field by field in
    // PRIVACY.md and this is not one of them.
    std::string country;

    // --- Map trails -----------------------------------------------------------
    // TWO SWITCHES, because the request behind them was ambiguous and both
    // readings deserve an answer. A beta tester asked for the flight trail to
    // be coloured by altitude the way the aircraft already is, and added that
    // "some people may not want this, so make it a toggle" - which leaves
    // "does not want the colouring" and "does not want the trails" both live
    // readings of one sentence. One switch would have picked for them.
    //
    //   mapTrails               draw the path layer at all. Off hides every
    //                           line a plugin publishes - a flight trail, a
    //                           predicted ground track, a footprint circle -
    //                           because a control that hid two of the three
    //                           kinds of line on the map would be one nobody
    //                           could predict.
    //   mapTrailAltitudeColours colour ALONG a trail, each segment taking the
    //                           band colour of the altitude the host observed
    //                           there. Off leaves the trails drawn in their
    //                           owner's single colour, exactly as they were
    //                           before this existed.
    //
    // BOTH DEFAULT ON, which is the same rule the two display aids above
    // follow: their "off" state would be a missing feature rather than a
    // preserved behaviour, and an install that has never heard of these keys
    // should get the feature that was asked for.
    bool mapTrails = true;
    bool mapTrailAltitudeColours = true;

    // --- Bookmark spectrum markers (0.99.54) -----------------------------------
    // Two switches in the Bookmarks section, the same "was never saved"
    // fault the two trail switches above once had:
    //
    //   bookmarkMarkers     draw bookmarks on the spectrum at all ("On the
    //                       spectrum"). Was a plain member with no config
    //                       field before this - it reset to on at every
    //                       launch no matter what the user last chose.
    //   bookmarkStackNames  a name that clashes with one already placed
    //                       tries the row below instead of being hidden, up
    //                       to three rows ("Stack close names" - an Italian
    //                       user asked to read both of two close bookmarks'
    //                       names). Off is the one-row behaviour this had
    //                       before stacking existed.
    //
    // BOTH DEFAULT ON: the feature both switches gate was already the
    // shipped behaviour (markers on, one row) or was asked for (stacking),
    // so an install that has never heard of either key gets what it already
    // had, or what was requested, never a silently narrower spectrum.
    bool bookmarkMarkers = true;
    bool bookmarkStackNames = true;

    // THE SPECTRUM'S TRACE MODE (a user's request, 2026-09-30; see
    // core/trace_hold.hpp): "normal", "peak" or "average" - the bold held
    // trace drawn over the live one - and the average's length in ms. One
    // setting for every spectrum (the receiver's and each patch Spectrum
    // part). An unknown mode loads as normal; the length is clamped to
    // 50..10000 ms on load.
    std::string spectrumTraceMode = "normal";
    int spectrumAverageMs = 1000;

    // THE 3D VIEWS OF THE SLINT WINDOW (docs/engine-stage4.md 6.64): which pages show their 3D view instead of the 2D one (the 2D view is the default), each one's
    // camera (azimuth, elevation, zoom) and its small choices, as one text, `name:key=value,...;name:...` (src/slint/view3d_prefs.hpp reads and writes it, leniently: a
    // malformed entry is skipped and every value is clamped). The ImGui window neither reads nor writes it; it keeps what it finds.
    std::string view3d;

    // WHAT THE SLINT WINDOW REMEMBERS OF ITS SPECTRUM AND WATERFALL CHOICES (a tester, 0.99.117: lost at every restart): the trace mode, the colour map, the waterfall's speed,
    // its time stamps, the trace's shape, the peak labels, the Tune step and the band zoom, as one text (src/slint/screenlook_logic.hpp reads and writes it, leniently). A key of
    // its own, not an entry in view3d, which is dropped whole past 2,048 bytes. The ImGui window neither reads nor writes it; it keeps what it finds. (The RANGE Automatic /
    // Manual switch is waterfallRangeMode, above, which both windows share; the ImGui window's own trace setting is spectrumTraceMode, which has no word for two of the Slint
    // window's five modes.)
    std::string screenLook;

    // THE PLUGIN MENUS (0.99.119, core/plugin_menus.hpp): which the person chose in the new window - "" never chosen, "simple", "expert". A new profile gets its default
    // written by the first restore (engine_service.cpp); a profile from before keeps "" and follows kPluginMenusForExistingProfile. The ImGui window has no such choice: it
    // keeps what it finds.
    std::string pluginMenus;

    // WHAT THE SIMPLE VIEW REMEMBERS ON THIS PC (0.99.122, slint simple_view_logic.hpp): the activities used lately, the plugins it started itself and where the radio was before it retuned
    // it, as one text the window reads leniently. Nothing of it is sent anywhere. The ImGui window keeps what it finds.
    std::string simpleMemory;

    // THE LOOK the person chose in the first-run setup (0.99.121, core/setup_flow.hpp): "" never chosen, "simple", "standard", "classic". The program that opens reads it
    // (setup::launchTargetFor): Classic is cascade.exe, the other two are foxsdr-slint.exe, where the Simple view switch also reads it. The ImGui window keeps what it finds.
    std::string uiLook;

    // HOW a trail is drawn, not whether: 0 = line, 1 = ribbon. An integer with
    // named values rather than a bool, because a third style costs one entry
    // here instead of a second flag that can contradict the first - two bools
    // can express "line and ribbon at once", which is not a thing.
    //
    // Line is the default deliberately. A ribbon is what the tester asked to
    // have available, but it covers noticeably more of the map underneath, and
    // changing how every existing user's map looks is not something to do to
    // them without being asked. It is one control away.
    int mapTrailStyle = 0;

    // HOW BIG AN AIRCRAFT IS DRAWN on the map and the radar scope, in pixels
    // across (Display > "Aircraft icons", 0.99.25). 48 is the owner's standard;
    // 16 to 96 is the range gui::clampAircraftIconPx allows, and the loader
    // clamps to the same numbers (test_config checks the two agree - core
    // cannot include the gui header that owns them).
    int aircraftIconPx = 48;
    // Trail width in pixels on the maps and the radar scope (Display > "Trail
    // width", 0.99.26). 4 as standard; the loader clamps to 1..96 and the
    // views cap it at the icon's wingspan (gui::clampTrailWidthPx).
    int mapTrailWidthPx = 4;

    // THE MAP PAGE'S "On screen only" SWITCH (0.99.74): list only the aircraft
    // inside the map as it is currently drawn, instead of every aircraft the
    // receiver has heard. A tester (2026-10-12) asked for it so that, "zoomed in
    // on my local little airport", the list shows only that area - and at an air
    // show, where he had been turning the radio gain down to shrink the
    // reception area and shed the commercial traffic.
    //
    // OFF BY DEFAULT: the list has always shown every live aircraft, and an
    // install that has never heard of this key keeps it. It is a PREFERENCE
    // about what the list shows, not a "whether" a window is open, so
    // startupState() leaves it alone, and it is app-wide like the trail switches
    // above rather than per page.
    bool mapListOnScreenOnly = false;

    // THE MAP PAGE'S TARGET LIST COLUMNS (0.99.118): which columns the list
    // shows and in what order, chosen in the list's Columns menu (both
    // windows read and write this one key). The text is
    // core/track_list_columns.hpp's: comma-separated column names left to
    // right, a leading '-' for a column that is hidden ("callsign,id,
    // altitude,-speed,..."). EMPTY MEANS THE DEFAULT (Callsign, ID, Note) -
    // what an install that predates the key has, and what "Reset to default"
    // saves. The loader sanitises it through parseLayout/formatLayout: an
    // unknown name is kept (a newer build wrote it), a missing one comes back
    // with its default tick, junk is dropped, and Callsign and ID are always
    // shown. App-wide, like the switch above, and left alone by startupState.
    std::string mapListColumns;

    // --- The ADS-B radar scope ------------------------------------------------
    // A plan-position indicator - the receiver at the centre, range rings and
    // bearing ticks around it, aircraft plotted at their true range and
    // bearing, and a detail panel for the one selected. It is a MODE of the
    // main window rather than a panel in it: while it is on, the spectrum, the
    // waterfall and the settings rail are not drawn at all.
    //
    // scopeMode  IS SAVED AND NOT RESTORED. Until 0.79.1 it was restored, on
    //            the argument that a user who left the application showing a
    //            scope was using it as a scope. The user's own instruction
    //            settled it the other way ("whenever the software starts it
    //            only shows the main screen, regardless of what was running
    //            when it was closed"): every launch opens on the bench, and
    //            the scope is a key press away. The field is still written,
    //            so a config file says what was showing at the last exit, but
    //            startupState() clears it before the window reads it.
    //
    // scopeRangeNm  the scale in nautical miles, and it is one of a fixed
    //            LADDER of values (10, 25, 50, 100, 200, 400, 800, 1600 - see
    //            gui/scope_view.hpp, which owns that list). CLAMPED ON LOAD to
    //            the nearest of them, because everything the view draws is
    //            derived from this number: four ring radii, four ring labels
    //            and the corner readout. A hand-edited 173 would reach the
    //            renderer as a scale with rings nobody chose, so the sanitizer
    //            snaps it - to the NEAREST rather than back to the default,
    //            which keeps what the edit was reaching for instead of
    //            discarding a number that was almost right. 200 NM is the
    //            default: a good ADS-B site hears 200-250 NM, so it opens
    //            showing everything the receiver can realistically reach.
    bool scopeMode = false;
    int scopeRangeNm = 200;

    // --- The DEMOD SCOPE page (0.94.0) ----------------------------------------
    // The oscilloscope in the TOOLS bank: the demodulated audio, its spectrum,
    // and the channel I/Q, on a ten-by-eight graticule.
    //
    // demodScopeOpen  IS SAVED AND NOT RESTORED, exactly like scopeMode above
    //                 and for the same instruction: every launch opens on the
    //                 bench and nothing puts a window on screen but its own
    //                 key. startupState() clears it, so the field records what
    //                 was showing at the last exit and changes nothing about
    //                 the next launch.
    //
    // The other three are WHERE and HOW rather than WHETHER, so they do
    // survive - a user who works at 5 ms/DIV on the vector display should not
    // have to set both again every morning. All three are CLAMPED ON LOAD by
    // the ladders in gui/demod_scope.hpp, so a hand-edited 99 opens on the
    // coarsest step rather than indexing off the end of a constant array.
    bool demodScopeOpen = false;
    int demodScopeSignal = 0;     // ScopeSignal: 0 audio, 1 spectrum, 2 I/Q, 3 vector
    int demodScopeTimebase = 3;   // index into kScopeTimebaseMs; 3 is 10 ms/DIV
    int demodScopeGain = 5;       // index into kScopeGainPerDiv; 5 is 100 mV/DIV
    bool demodScopeAutoGain = true;
    // NORM / AVG / PERSIST (gui::ScopeDisplay, 0.99.26); clamped on load.
    int demodScopeDisplay = 0;

    // --- THE TRANSMITTER (0.95.0) --------------------------------------------
    //
    // WHAT IS SAVED IS HOW, NEVER WHETHER. The mode, the power, the input, the
    // split and the tone are settings somebody chose and should not have to
    // choose again every morning. THE KEY IS NOT SAVED AND CANNOT BE: there is
    // no field here for the PTT or for the latch, there is no code that reads
    // one, and that is the point - a transmitter that came back up keyed
    // because a file said it was keyed when the application last closed would
    // be radiating before anybody had looked at the screen. core/transmitter.hpp
    // states the same rule from the other side, and tests/test_config.cpp pins
    // that a file carrying such a field changes nothing.
    //
    // transmitOpen IS SAVED AND NOT RESTORED, exactly like demodScopeOpen and
    // scopeMode above: startupState() clears it, so the field records what was
    // showing at the last exit and changes nothing about the next launch.
    //
    // transmitPowerDb IS AN ATTENUATION IN THE BOARD'S OWN NEGATIVE DECIBELS,
    // where 0 is FULL OUTPUT. It is deliberately NOT clamped to a range here:
    // this file has no idea which board will be opened, and the two candidate
    // clamps are both wrong (a stock AD9363's -89.75 floor would be a lie on a
    // board with a different one, and an unclamped 40 is full power). The
    // driver clamps it instead, through source::clampTxGainDb, which answers
    // SILENCE for anything it cannot honour. What IS done here is the default:
    // a fresh install starts at the quiet end and has to be turned up.
    bool transmitOpen = false;
    int transmitMode = 0;      // dsp::TxMode: 0 CW, 1 AM, 2 NFM, 3 USB, 4 LSB
    int transmitInput = 1;     // core::TxInput: 0 MIC, 1 TONE - and 1 is the default
    double transmitPowerDb = -89.75;
    bool transmitSplit = false;
    double transmitSplitHz = 145.5e6;
    double transmitToneHz = 1000.0;
    bool transmitMonitor = false;
    std::string transmitArgs;

    // railBank   which of the FUNCTION SELECT rail's five banks was showing -
    //            SIGNAL PATH, DECODE, TOOLS, EXTEND, SYSTEM, as 0..4 in that
    //            order (core/view_settings.hpp owns the list). Restored so the
    //            rail opens where it was left. It is the ONLY part of the
    //            rail's state that survives a launch - bar the fold
    //            (railCollapsed) and the Display section's own open state
    //            (displayOpen), each saved by hand because ImGui's is not - and
    //            the comment here
    //            used to say it worked "exactly as a section's own
    //            open/closed state does" - which was never true: the layout is
    //            code-driven and ImGui's own ini file is disabled outright
    //            (ImGui::GetIO().IniFilename = nullptr, gui/app_window.cpp),
    //            so a section that was open when the application closed opens
    //            at its coded default next time. CLAMPED ON LOAD to a bank
    //            that exists,
    //            so a hand-edited 7 opens on the last bank rather than on
    //            nothing. 0 is the default: the signal path is where a new
    //            installation has to start.
    int railBank = 0;

    // --- Keyboard shortcuts ----------------------------------------------------
    // The rebound keys, one "actionId=chord" line each - "mute=Ctrl+Shift+M",
    // "quickTune=None". gui/key_bindings.hpp owns the ids, the chord grammar
    // and both conversions; this field is only the storage, so the config
    // store never needs to know what an action or a modifier is.
    //
    // ONLY WHAT DIFFERS FROM THE DEFAULTS IS WRITTEN, which is why this list is
    // empty on a fresh install and stays empty for a user who never rebinds
    // anything. The reasoning is pluginMuteOverride's, above: a file that
    // recorded every binding would freeze the defaults the day it was written,
    // so a later build that improved one would improve it for nobody who had
    // ever run the old one.
    //
    // Sanitized on load by the same rule as the four name lists below - empties
    // and duplicate LINES dropped, length capped. A duplicate line for one
    // action is handled a second time, and more precisely, inside
    // keyBindingsFromConfig: two lines naming the same action with different
    // chords are not textual duplicates, and the first is taken.
    std::vector<std::string> keyBindings;

    // --- Map window geometry --------------------------------------------------
    // The map is its own operating system window, and ImGui's own .ini
    // persistence is switched off in this application (IniFilename = nullptr,
    // so no stray file appears beside the executable). That left the map
    // opening at a fixed size on every launch no matter what the user had
    // dragged it to the session before, which is the whole of the "it should
    // be resizable" report: it always WAS resizable, the size just never
    // survived.
    //
    // ZERO WIDTH MEANS "NOTHING SAVED", and is the default. It is not a legal
    // window size, so it needs no companion flag, and it is what makes a first
    // run - and a run after the geometry below is rejected - fall back to the
    // size derived from the monitor's work area rather than to a constant that
    // was chosen for somebody else's screen. The POSITION is only honoured
    // when a size was saved with it: the two were written by the same gesture
    // and are one decision, and 0,0 is a perfectly legal position that could
    // not otherwise be told apart from "unset".
    //
    // Sanitized on load as a rectangle, not as four numbers: if ANY of them is
    // outside its documented range the whole geometry is discarded. A
    // half-rejected rectangle is a rectangle nobody chose, which is the same
    // rule dbMin/dbMax already follow.
    //   width/height  kMapWindowMinPx .. kMapWindowMaxPx, or 0 for unset
    //   x/y           -kMapWindowMaxPx .. kMapWindowMaxPx (a second monitor
    //                 may legitimately sit at a negative coordinate)
    //
    // LEGACY, READ-ONLY. Since the map became one page per plugin (mapPages
    // below), these four are still READ so a rectangle saved by an older
    // build seeds the first pages' default placement — but they are never
    // written back. A config saved by this build carries mapPages only.
    int mapWindowWidth = 0;
    int mapWindowHeight = 0;
    int mapWindowX = 0;
    int mapWindowY = 0;

    // --- Per-plugin map pages -------------------------------------------------
    // One entry per plugin map page: which plugin, where its window sits, and
    // whether it was open at the last exit (recorded; since 0.79.1 not
    // restored - see startupState below). The map used to be ONE window fed every plugin's
    // targets at once, which is why switching from Satellites to ADS-B still
    // showed "the satellite map"; each track-capable plugin now gets a page of
    // its own, and each page's rectangle has to survive a restart for exactly
    // the reason the single window's did.
    //
    // The rectangle follows the legacy fields' rules verbatim — zero width
    // means "nothing saved", and an out-of-range component discards the whole
    // rectangle (but only THIS entry's; the entry itself survives with its
    // open flag, falling back to default placement). An entry with an empty
    // plugin name is dropped, duplicates keep the first, and the list is
    // capped — the same hygiene the plugin-name lists get, for the same
    // hand-edit reasons.
    struct MapPage {
        std::string plugin;  // the plugin's display name, as HostTrack::plugin
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
        bool open = false;
        bool operator==(const MapPage&) const = default;
    };
    std::vector<MapPage> mapPages;

    // --- The receiver's own position ------------------------------------------
    // Where the antenna is, in degrees. It is the origin of every
    // receiver-relative number the map produces: the range rings, the range and
    // bearing in the hover readout, the DISTANCE and BEARING columns of the
    // track table, and the coverage map's whole coordinate system.
    //
    // WHY IT IS PERSISTED, AND WHY THAT IS NOT COSMETIC. It used to live in two
    // static locals beside the "Set RX here" button, which meant it was lost on
    // every restart - so a distance column reading from it would have measured
    // from 0N 0E, in the Gulf of Guinea, and reported a few thousand kilometres
    // for an aircraft overhead. An antenna does not move between launches; the
    // number that says where it is should not either.
    //
    // A SEPARATE "IS SET" FLAG, unlike the map geometry above, which uses zero
    // width as its "nothing saved" sentinel. There is no such spare value here:
    // 0.0, 0.0 is a real place on the equator, and a receiver on Null Island
    // must not be told it has no position. The flag is the only honest way to
    // tell "unset" from "set to the origin".
    //
    // NOTHING GUESSES IT. Inferring the receiver's position from a decoded
    // target would be confidently wrong the moment the first aircraft appears,
    // and the coverage map built on that guess would be a picture of the wrong
    // antenna. Unset stays unset until the user says otherwise, and every
    // consumer says "no RX position" rather than showing a number.
    //
    // Sanitized on load as ONE position, the same rule the rectangle above
    // follows: a latitude outside -90..90, a longitude outside -180..180, or a
    // non-finite either - all reachable by hand-editing the file - discards the
    // whole position rather than clamping half of it to a place nobody chose.
    // Coordinates present without the flag are discarded too: a position nobody
    // set is not a position.
    bool rxPositionSet = false;
    double rxLatDeg = 0.0;
    double rxLonDeg = 0.0;

    // THE GPS THE POSITION CAN BE READ FROM (0.86.0), a beta tester's request:
    // "if you have a GPS receiver you can pull the location straight from
    // there instead of typing it in." The port name and the baud the user
    // chose in the combo are remembered so the second read is one click; the
    // position the read produced is not stored here but in the three fields
    // above, through the same door a typed position goes through, so nothing
    // downstream can tell the two apart.
    //
    // An EMPTY port means "none chosen", never a default port: a default of
    // COM1 would be a real device on many machines - a motherboard header, a
    // modem, somebody's Arduino - and opening it uninvited is how a GPS read
    // would start resetting the wrong hardware. The baud defaults to 9600,
    // which is what nearly every receiver ships at.
    //
    // Sanitised on load by the port layer's own rules (core/serial_port.hpp:
    // printable ASCII, trimmed, at most kMaxSerialPortNameChars) and by its
    // own baud list, so a name the port layer would refuse and a rate the
    // port cannot be set to are repaired here rather than discovered on the
    // first press of "Read position from GPS". The developer hook
    // FOXSDR_GPS_PORT never writes these; they carry only the GUI's choice.
    std::string gpsPort;
    int gpsBaud = 9600;

    // --- Plugin browser settings (P9) -----------------------------------------
    // Where the in-app plugin browser looks for its catalogue. Persisted so a
    // user — or an enterprise deploying cascade — can point the browser at
    // their own index.json instead of the published one, without a rebuild.
    //
    // Two forms are accepted by the browser:
    //   - an https:// URL, fetched over the network (PluginRepo::fetchIndex,
    //     with every rule in plugin_repo.hpp applied);
    //   - a plain filesystem path (no "://" scheme), read directly and parsed
    //     with PluginRepo::parseIndex — no network involved at all. This is
    //     what makes a catalogue on a corporate share usable, and it is also
    //     the only way the catalogue UI's success path can be exercised
    //     offline. It grants no new powers: every DOWNLOAD url inside such an
    //     index must still be https, because install() checks it.
    // A URL with any other scheme (http://, ftp://, file://) reaches
    // fetchIndex and is refused there, which is where that decision belongs.
    std::string pluginCatalogueUrl = defaultPluginIndexUrl();

    // PLUGIN SITES (0.99.74): the addresses of other people's index.json that the
    // store lists beside the catalogue above, each marked as coming from
    // somewhere else (docs/THIRD-PARTY-SITES.md; the rules are the PLUGIN SITES
    // block of plugin_repo.hpp). pluginCatalogueUrl is untouched by this: it stays
    // the OVERRIDE of the official source, and these are additional sources.
    //
    // Added only by the user, in the store's SITES panel, after the box saying the
    // site is not reviewed by FoxSDR is ticked; nothing ever adds one by itself.
    // Each is read when the store is, never at startup.
    //
    // Sanitised on load (sanitisePluginSites): each trimmed and checked by the one
    // validator, PluginRepo::normaliseSiteUrl (an https:// address with a usable
    // host, or a local path with no "://" exactly as the official field allows, so
    // a test can use files); one that is not is dropped, as are duplicates, the
    // official address itself (and the override above), and anything past
    // kMaxPluginSites. Order is kept: it is the order the sites are read in, and
    // the earlier site wins an id both list.
    static constexpr std::size_t kMaxPluginSites = 8;
    std::vector<std::string> pluginSites;

    // Whether the plugin store window was open at the last exit. Recorded,
    // and since 0.79.1 NOT restored - the application starts on the bench
    // alone (see startupState below). Nothing in this product touches the
    // catalogue origin until the user OPENS that window (its first open in a
    // session reads the catalogue, 0.99.16) or presses CHECK NOW in it. That
    // is the promise the store's privacy note makes, and restoring this flag
    // would turn the first-open read into a startup fetch - so it stays
    // recorded and unrestored.
    bool pluginBrowserOpen = false;

    // --- The fitted modules window --------------------------------------------
    // Whether the FITTED MODULES window was open at the last exit, and where
    // it sat. The rectangle IS restored - the window comes back where the user
    // put it. The open flag is recorded and, since 0.79.1, NOT restored: the
    // application starts on the bench alone (startupState below), and the
    // window is one rail key away. It was made to persist in the first place
    // so that it and the plugin store, two sibling windows opened by sibling
    // keys, behaved the same way; they still do - neither reopens by itself.
    //
    // The rectangle follows the map pages' rules verbatim — zero width means
    // "nothing saved", the position is only honoured when a size was saved
    // with it, and an out-of-range component discards the whole rectangle
    // (the open flag survives the discard, because "where the window sat" and
    // "whether it was open" are separate records and only one of them went
    // bad).
    bool fittedModulesOpen = false;
    int fittedModulesX = 0;
    int fittedModulesY = 0;
    int fittedModulesWidth = 0;
    int fittedModulesHeight = 0;

    // Where the PLUGIN STORE window sat at the last exit (0.99.72): its rectangle,
    // restored the way the fitted modules window's is. Its open flag is
    // pluginBrowserOpen above, likewise recorded and not restored. The rule is
    // the fitted rectangle's verbatim: zero width means "nothing saved", the
    // position is only honoured when a size was saved with it, and an
    // out-of-range component discards the whole rectangle.
    int pluginStoreX = 0;
    int pluginStoreY = 0;
    int pluginStoreWidth = 0;
    int pluginStoreHeight = 0;

    // --- Plugin version policy (P10) ------------------------------------------
    // When a plugin catalogue was last successfully seen, in seconds since the
    // Unix epoch; 0 means never. It exists so the UI can say how old the
    // cached retirement policy is ("last checked 3 weeks ago") next to a
    // blocked plugin, which is the difference between an explanation and a
    // mystery.
    //
    // NOTE WHAT IS NOT HERE: there is no pluginAutoUpdate flag, because there
    // is no auto-update. Nothing in this product fetches a catalogue, still
    // less a native DLL, without the user asking. The staleness problem is
    // solved locally instead - PluginRepo caches the catalogue's
    // minSupportedVersion floor and refuses to load anything below it, with or
    // without a network - so keeping users off stale plugins never requires a
    // background download. A "check for updates on launch" setting would be a
    // background network call in a product that promises none, and in the
    // UK/EU an IP address arriving at our server on every launch is personal
    // data being collected by default. This field records when the user last
    // chose to look; it never causes a look.
    //
    // Sanitized on load: a negative value (hand-edit, or a clock that went
    // backwards) resets to 0, i.e. "never", which is the honest reading.
    std::int64_t pluginLastUpdateCheck = 0;

    // --- Plugin tune permission -----------------------------------------------
    // Names of the plugins the user has allowed to move the receiver. Empty by
    // default, and empty is the secure state: PluginUi answers every
    // request_tune with CASCADE_TUNE_DENIED unless the plugin's name is in this
    // list.
    //
    // WHY IT IS PERSISTED AT ALL. A satellite tracker that corrects for Doppler
    // is useless without it, and the grant is a decision about a piece of
    // software the user installed, not about this session — asking again every
    // launch would train them to tick it without reading it, which is the
    // failure mode consent dialogs are famous for. It is stored by NAME rather
    // than by file hash deliberately: a grant that evaporated on every plugin
    // update would be the same nag by another route.
    //
    // Nothing here can grant anything on its own. A name in this list only
    // matters if a plugin by that name is installed AND declares the host-
    // client capability AND actually calls request_tune; the tune itself still
    // goes through PluginUi's range checks and the receiver's own refusal.
    std::vector<std::string> pluginTuneAllowed;

    // --- Plugins the user has STOPPED -----------------------------------------
    // Module FILE NAMES — the same identity pluginTuneAllowed uses, and for the
    // same reason: a display name is the plugin's own to choose, so keying on
    // it would let a plugin inherit another's state by renaming itself.
    //
    // A stopped plugin is still installed, still loaded, and still has a row on
    // the panel; it simply has no runtime instances, so it decodes nothing,
    // puts nothing on the map, opens no window and cannot move the receiver.
    //
    // WHY IT IS PERSISTED. Stopping a plugin is what a user does about a
    // decoder that is noisy, expensive, or wrong for the band they are on, and
    // a stop that lasted only until the next launch — or, worse, only until the
    // next rescan or source change — would be indistinguishable from a bug.
    // Empty by default: nothing is stopped until somebody stops it.
    //
    // Sanitized on load exactly like pluginTuneAllowed (see the header note):
    // a non-array resets to empty, empties and duplicates are dropped, and the
    // list is capped. A name that matches no installed plugin is KEPT, so a
    // stop survives the plugin being quarantined by the retirement policy or
    // temporarily removed.
    // WINDOWS THE USER HAS CLOSED, remembered across launches - OBSOLETE
    // SINCE 0.79.1, read and written for compatibility and never applied.
    // Every plugin window now starts closed and opens only from its row on
    // the rail (core::PluginWindows), so there is nothing for this list to
    // hold back; this build writes it empty. The history, for the record:
    //
    // A plugin-declared panel and a decoded-image window used to open on
    // every launch and a close only held for the session, so a user who does
    // not want their satellite tracker's list on screen had to shut it again
    // every single time they started the application - reported exactly that
    // way. The entries are ImGui window identities ("Satellites###panel_
    // Satellites"); an identity that no longer exists is simply never
    // matched, which is what makes an uninstalled plugin's leftovers
    // harmless. Capped like every other list here so a corrupt or hostile
    // file cannot grow the config without bound.
    std::vector<std::string> closedWindows;

    // READ FOR MIGRATION ONLY (0.99.73): the file-name list above, which lost a
    // stop whenever the plugin updated (the file name carries the version). The
    // application turns each entry into pluginRun[<id>] = "stopped" when it
    // starts, and saves this list empty.
    std::vector<std::string> pluginsStopped;

    // --- How each plugin runs (0.99.73) ----------------------------------------
    // Plugin id (the module file name without its extension and its version,
    // core::pluginRunId) -> "auto", "always" or "stopped" (core::PluginRun).
    // AUTO runs the plugin while something wants it (a window, a map, the radar
    // scope, a patch, ...) and puts it to sleep 30 seconds after the last want;
    // ALWAYS is "keep running" - what every plugin used to do; STOPPED is the old
    // stop. An id with no entry is AUTO, and the application writes no entry for
    // AUTO. Keyed on the id, not on the file name, so an update keeps the choice.
    std::map<std::string, std::string> pluginRun;

    // --- Which radio each plugin runs on (multi-radio engine, stage 6) ------------------------------------------------------------------------------
    // Plugin id (pluginRunId, version-stripped) -> the radio's number, 1..8. A plugin with no entry runs on radio 1, and the application writes no entry for
    // radio 1 (the engine erases it), so a one-radio user's file is unchanged. An entry whose id is empty or longer than 128 bytes, or whose number is not
    // 1..8, is dropped one at a time. A number for a radio that is not open at start-up is read as radio 1 (the engine says so in the log).
    std::map<std::string, int> pluginRadio;

    // --- Radios 2 to 8 (multi-radio engine, stage 5) ----------------------------------------------------------------------------------------------------
    // The top-level keys are radio 1; see SavedRadio. Empty (and not even written) for a user with one radio, so a one-radio file is byte-for-byte the file
    // 0.99.104 wrote, plus nothing. An older build reads the file, ignores this key, and writes the file back without it: radios 2 to 8 are forgotten
    // there, radio 1 is not.
    std::vector<SavedRadio> radios;

    // --- S-meter calibration (engine wiring lane 1): device key -> that device's CalTable as core::smeter::CalTable::toText() writes it (one band per line). One string per
    // device, REFUSED WHOLESALE (that device only) when any line is bad; at most 32 devices, 8 KiB a text. Written only when there is one, so a file without calibration is the file
    // it was. An older reader ignores the key and writes the file back without it.
    std::map<std::string, std::string> smeterCal;

    // --- Plugins whose MUTE setting is not the default -------------------------
    // Module FILE NAMES again, and a list of OVERRIDES rather than of settings:
    // an entry means "this plugin's 'mute audio while running' is the opposite
    // of what its capabilities imply".
    //
    // WHY OVERRIDES AND NOT VALUES. The default is derived from the plugin's
    // declared capabilities (muteDefaultForCaps: on for an I/Q decoder, off for
    // everything else), and it has to be, because a plugin the user has never
    // opened the row of must still behave correctly the first time they press
    // its preset. Storing the effective value instead would freeze whatever
    // default was in force the day the file was written, so a later build that
    // improved the rule would improve it for nobody who had ever run the old
    // one. Storing the difference means the rule stays live and only a
    // deliberate choice is remembered.
    //
    // The known cost, stated rather than discovered: if a plugin's declared
    // capabilities CHANGE across an update - an audio decoder that starts
    // consuming I/Q - an override recorded against the old default flips
    // meaning. That is the honest behaviour for "the opposite of the default"
    // and it is one click on a visible checkbox to correct, whereas the frozen
    // alternative is wrong forever and invisible.
    //
    // Sanitized on load exactly like the two lists above.
    std::vector<std::string> pluginMuteOverride;

    // --- Host API level 1 (0.99.31): the SETTINGS grant -----------------------
    // Module FILE NAMES the user has allowed to change the receiver's settings
    // - mode, bandwidth, squelch, gains, sample rate, volume, mute, start and
    // stop (plugin_abi.h, PERMISSION). A NEW list rather than a widening of
    // pluginTuneAllowed, deliberately: a user who granted a satellite tracker
    // "receiver control" to follow Doppler granted tuning and nothing else, and
    // an existing setting must not quietly come to mean more than it did.
    // Empty by default - the secure state - and sanitized on load exactly like
    // pluginTuneAllowed, by the same function.
    std::vector<std::string> pluginSettingsAllowed;

    // --- Host API level 2 (0.99.74): the TRANSMIT grant --------------------------
    // Module FILE NAMES the user has allowed to hand the host audio to transmit
    // (plugin_abi.h, CASCADE_CAP_TX_AUDIO). The third grant list, kept separate from
    // the other two for the reason they are separate from each other: a grant that
    // meant "follow Doppler" must never come to mean more. Empty by default and
    // sanitized on load by the same function as pluginTuneAllowed.
    //
    // THE GRANT IS SAVED AND THE ARMING WINDOW IS NOT, and that asymmetry is the
    // design. The grant is a decision about a piece of software; the window is the
    // operator saying "now, for the next five, fifteen or sixty minutes", and a
    // window that survived a restart would be a transmitter that came back able to be
    // keyed by whatever the plugin did first. There is no field for it here, no code
    // that reads one, and tests/test_config.cpp loads a file that carries one anyway
    // and checks that it changes nothing - the same proof the PTT and the latch have.
    std::vector<std::string> pluginTransmitAllowed;

    // --- Host API level 1 (0.99.31): each plugin's own settings ---------------
    // What plugins stored through CascadeHostApi::settings_set, kept here so
    // the application's one crash-safe, off-thread config write carries them:
    // plugin NAME (the descriptor's, which survives an upgrade; the file name
    // does not) -> key -> value. The host never interprets a value. Sanitized
    // on load by core::sanitisePluginSettings - the same bounds the API applies
    // to a live write (key alphabet, value length, keys per plugin, plugins).
    std::map<std::string, std::map<std::string, std::string>> pluginSettings;
    // WHICH NAMES EACH CATALOGUE ID'S SETTINGS HAVE BEEN FILED UNDER (0.99.118, core/plugin_settings_follow.hpp): id -> names, oldest
    // first. What lets a renamed plugin find its settings. `pluginSettings` above stays keyed by name, so an earlier build reads it as
    // it always did (and ignores this key).
    std::map<std::string, std::vector<std::string>> pluginSettingsNames;

    // --- The user's own presets, per decoder (0.99.4) --------------------------
    // Frequencies the user saved against one plugin with the "Save" key beside
    // that plugin's presets - see core/user_presets.hpp for why they exist and
    // why they are keyed by the version-stripped module id rather than the
    // file name the three lists above use. Sanitized on load by
    // sanitiseUserPresets: element-wise, so one bad entry is dropped and the
    // rest survive, and capped per plugin and overall.
    std::vector<UserPreset> userPresets;

    // --- Web server mode (P11) ------------------------------------------------
    // Browser access to the receiver. OFF by default, and the default binding
    // is this machine only, so enabling the feature cannot by itself expose
    // anything to a network.
    bool webEnabled = false;

    // The address the server binds. "127.0.0.1" (this machine only) and
    // "0.0.0.0" (every interface) are the two the UI offers; a specific
    // interface address is accepted for anyone who wants one.
    //
    // KEPT VERBATIM apart from the empty-string rule below, deliberately, for
    // the same reason pluginCatalogueUrl is: the value has exactly one
    // enforcement point — net/web_policy.hpp's evaluateBind — which refuses a
    // hostname, a malformed quad, an octet with a leading zero, and any
    // off-machine binding with no usable password. A second, weaker copy of
    // those rules here is how the two end up disagreeing.
    //
    // An EMPTY value resets to the default. This one exception matters: the
    // policy reads "" as "every interface", so an emptied field would silently
    // mean the OPPOSITE of the safe default, and a config file must not be
    // able to widen the binding by losing a value.
    std::string webBindAddress = "127.0.0.1";

    // Listening port. Sanitized on load (unlike the address) because it feeds a
    // numeric UI control, the same treatment volume and notchQ get.
    int webPort = 8073;

    // --- CAT control (rigctld-compatible) ---------------------------------
    // Lets logging and digital-mode software drive the receiver. OFF by
    // default, and loopback-only unless deliberately widened, for a blunter
    // reason than the web server's: this protocol has NO authentication of any
    // kind, so anything that can reach the port can retune the radio.
    bool catEnabled = false;
    bool catBindAll = false;
    // 4532 is the port rigctld uses, so clients need no configuring.
    int catPort = 4532;
    std::string catAllow;   // catBindAll only: the client addresses that may connect (net/peer_allow.hpp); a bind beyond this computer without a list does not start

    // --- TCI server (net/tci_server.hpp) and audio over the network (net/udp_audio.hpp) ---------------------------------
    // Both OFF by default. The TCI server listens on the loopback interface unless tciBindAll says otherwise (the protocol has no authentication,
    // so a wider bind is a deliberate act) and is RECEIVE-ONLY whatever the settings say. The default port is the one TCI programs commonly
    // use (the TCI 2.1 PDF names none). Audio over the network sends one radio's finished audio (raw 48 kHz 16-bit mono) to one UDP address.
    bool tciEnabled = false;
    bool tciBindAll = false;
    int tciPort = 50001;
    std::string tciAllow;                     // tciBindAll only: the client addresses that may connect (net/peer_allow.hpp); a bind beyond this computer without a list does not start
    bool udpAudioEnabled = false;
    std::string udpAudioHost = "127.0.0.1";   // an emptied value resets to this, never to something wider
    int udpAudioPort = 7355;
    int udpAudioRadio = 1;                    // 1..8
    int udpAudioPacketFrames = 480;           // 480 (10 ms) or 960 (20 ms)

    // --- Timed recordings (core/schedule.hpp): the entries, as the engine's clock holds them. Saved with the settings; an older reader ignores
    // the key. At most sched::kMaxEntries; damaged entries are dropped when the file is read.
    std::vector<sched::Entry> schedule;

    // Account name for the browser login. An empty value resets to the default.
    std::string webUsername = "admin";

    // Serialized PBKDF2 password record — see net/web_auth.hpp. Empty means no
    // password is set, which the policy allows only for a this-machine-only
    // binding. THE PLAINTEXT PASSWORD IS NEVER STORED, here or anywhere else;
    // there is deliberately no field it could live in. Kept verbatim, because
    // PasswordRecord::parse is its one enforcement point and an unreadable
    // record must refuse the bind rather than be quietly treated as "no
    // password".
    std::string webPasswordRecord;

    // --- HTTPS for the web page and the shared-receiver listeners (engine lane E1; owner decisions 17 and 18). All OFF / empty by default, all engine-owned.
    // HTTPS uses Windows' own Schannel (net/web_tls.hpp): the certificate is the one the program makes for itself (webTlsCertThumbprint empty) or one the user
    // names by the 40 hex digits of its thumbprint (found read-only in the Personal store, software key only).
    bool webTlsEnabled = false;
    std::string webTlsCertThumbprint;
    // LISTENERS: everyone shares ONE tuned receiver and ONE person tunes. A listener signs in with a name of their own choosing and one shared password and may look and
    // listen; the owner's account tunes. webListenerPasswordRecord is a PBKDF2 record like the owner's (never plaintext) and, like it, is kept in the per-user protected
    // store (core/secret_vault.hpp). webListenersMayTune is the one switch that hands the tuning to the listeners as well.
    bool webListenersEnabled = false;
    std::string webListenerPasswordRecord;
    int webMaxListeners = 4;               // 1 .. 32
    int webListenerIdleSeconds = 900;      // 0 = no limit; at most one day
    int webListenerSessionSeconds = 28800; // 0 = no limit; at most twelve hours
    bool webListenersMayTune = false;
    bool webChatEnabled = false;

    // --- Update check --------------------------------------------------------
    //
    // ON by default. It asks foxsdr.com once per launch whether a newer build
    // exists and what it fixed; nothing is downloaded or installed without a
    // click.
    //
    // The reason it defaults on is concrete rather than a preference: 0.55.0
    // fixed a fault that stopped every earlier build detecting any radio, and
    // of the 49 people who had taken one, 46 never returned to the site. There
    // was no way to tell them. A check that is off by default would have
    // reached exactly as many of them.
    //
    // It sends the running version and nothing else - no install id, no
    // identifier, no cookie kept. It is NOT the usage report (telemetry.hpp)
    // and the two share nothing.
    bool updateCheckEnabled = true;

    // WHICH RELEASES THE CHECK OFFERS (0.99.88): "stable", the default - the
    // release the project recommends to everyone, which foxsdr.com may hold back
    // while a new one proves itself - or "beta", every release the day it is
    // published. Anything else in the file reads as "stable". It travels as the
    // check's channel parameter (core::updateChannelParam: "" or "beta"); the
    // check still sends the running version and nothing else.
    std::string updateChannel = "stable";

    // The ids of the team messages (core/updater.hpp, TeamMessage) whose "Seen" key was
    // pressed, oldest first (0.99.79). "They click Seen and it doesn't show up again" is
    // this list: a message whose id is in it is not drawn.
    //
    // LOCAL ONLY, NEVER SENT: it rides in this file and nowhere else - the update check
    // still sends the running version and nothing more, so the site cannot tell which
    // messages anyone has read.
    //
    // PRUNED TO WHAT THE LAST SUCCESSFUL CHECK STILL CARRIED (AppWindow::pollUpdateAsync),
    // so the list cannot grow for ever and a message the owner withdraws and later sends
    // again is shown again - a withdrawn message is gone, not "read". At most
    // kMaxMessagesSeen are kept, the newest, because the server shows ten at most.
    std::vector<std::string> messagesSeen;
    static constexpr std::size_t kMaxMessagesSeen = 50;

    // --- Anonymous usage reporting (see PRIVACY.md) -------------------------
    //
    // ON by default; the user turns it off (product decision, 2026-08-18).
    //
    // NOTE FOR ANYONE CHANGING THIS BACK: PECR regulation 6 requires consent
    // before storing an identifier on someone's device for analytics, and a
    // default of true is not consent. The owner has accepted that risk
    // knowingly. If that position ever changes, this is the single line to
    // flip, and PRIVACY.md, README.md and the website all describe the
    // default in words that would need to change with it.
    //
    // WHAT OFF SWITCHES OFF (owner, 2026-11-24, which REVERSED decision 12 of the answers of
    // 2026-11-15 and 2026-11-16; docs/radio-reports-contract.md section 10): from 0.99.115 with
    // Usage reporting OFF NOTHING about the radios or their use is sent: the usage record, the
    // radio journal, the first-session record, the beat AND the failure report of a radio that
    // does not open; a failure report already queued is deleted when the switch goes off.
    // (0.99.109 to 0.99.114 still sent an anonymous failure report, with no install id.) The
    // wording a person reads for this is PRIVACY.md and the in-app Usage text.
    bool telemetryEnabled = true;
    // THE STORED CHOICE COULD NOT BE READ (0.99.118). True only beside telemetryEnabled false: that "off" is NOT something the person chose, it is what is
    // written while their choice cannot be read (the settings file was rejected, or it was missing and no dated copy of it could be read). Nothing is sent.
    // A click on the Usage switch clears it. An older version ignores the key and reads the "off", so a roll-back sends nothing either.
    bool telemetryChoiceUnread = false;

    // Random 32-hex-character install id, created when reporting is switched
    // ON and DELETED when it is switched off, so a later opt-in cannot be
    // linked to an earlier one. Validated on load by
    // core::validInstallId — a hand-edited config that put something
    // meaningful here (a name, an email) is discarded rather than
    // transmitted.
    std::string telemetryInstallId;

    // Launches and unclean exits since installation. Counters only.
    std::uint64_t telemetryLaunches = 0;
    std::uint64_t telemetryCrashes = 0;

    // HOW THOSE UNCLEAN EXITS ENDED (0.99.69, core/exit_cause.hpp): four more
    // lifetime counters beside `telemetryCrashes`, never reset, and moved together
    // with it - from the first start of 0.99.69 on, every unclean exit adds one to
    // `telemetryCrashes` and one to exactly one of these, so their sum is the number
    // of unclean exits counted since then. Not back-filled: `telemetryCrashes` minus
    // the sum is how many came before the classes existed. A missing key reads 0.
    std::uint64_t telemetryExitsDied = 0;
    std::uint64_t telemetryExitsKilled = 0;
    std::uint64_t telemetryExitsEnded = 0;
    std::uint64_t telemetryExitsUnknown = 0;

    // When the session that last wrote this file BEGAN, seconds since the epoch
    // (0.99.69). It is the lower edge of "the reports that belong to the session
    // that has just ended" (core/exit_cause.hpp): reports pile up in one folder for
    // weeks, and without a start there is no telling the previous session's ending
    // from an older one's. Local only, never sent. 0 when no session has written it
    // - a file an earlier build saved - and then an unclean exit is `unknown`.
    std::uint64_t telemetrySessionStarted = 0;

    // When this install id was created (UTC day, "2026-09-29") and the
    // version that created it. Written once, with the id, and deleted with
    // it - so they mean "first run with reporting on". Empty on installs that
    // predate the fields (0.99.47): never back-filled with a guess. Validated
    // on load like the id itself (core::validFirstRunDate/validFirstVersion).
    std::string telemetryFirstRun;
    std::string telemetryFirstVersion;

    // False while the application is running, true once it has shut down
    // cleanly. A start-up that finds this ALREADY false knows the previous
    // session ended in a crash — which is the only way to count crashes
    // without shipping a crash handler that uploads memory.
    bool telemetryCleanExit = true;

    // The finished session's report, JSON, waiting to be sent at the next
    // start-up. Held here rather than transmitted at exit because a network
    // call on the shutdown path can hang the application while the user is
    // trying to close it. Cleared once sent.
    std::string telemetryPending;

    // --- Beta tester usage (see PRIVACY.md, core/tester_usage.hpp) ----------
    //
    // OFF until a tester pastes their own tester-portal code. Independent of
    // telemetryEnabled above - a tester who never opts into the anonymous
    // report can still opt into this one, and the two switches control
    // completely different transmissions to completely different purposes.
    //
    // The token is the tester's own management credential (the site mints it
    // with the same shape core::validInstallId checks, 32 lowercase hex
    // characters) - validated the same way telemetryInstallId is: a
    // hand-edited value that is not exactly that shape is discarded on load
    // rather than sent anywhere.
    std::string testerToken;

    // Set when the site last answered a report with 401 - the code is no
    // longer valid. Sending stops, but the code itself is KEPT so the tester
    // can see what they typed and fix it; entering ANY new text into the
    // field clears this (gui/app_window.cpp's drawTesterUsageSection).
    bool testerTokenInvalid = false;

    // THE CURRENT SESSION'S REPORT, overwritten on every save exactly like
    // telemetryPending above - it always reflects the session as it stands
    // right now, so whatever is on disk when the process ends (cleanly or
    // not) is the best available account of it. Read at the NEXT start-up as
    // "the previous session's finished report" and folded into
    // testerUsagePending below.
    std::string testerUsageCurrent;

    // FINISHED-SESSION REPORTS THAT FAILED TO SEND, oldest first, JSON text
    // exactly as TesterUsageReport::toJson() produced it - the retry queue a
    // 429 or a network error leaves behind. Bounded to
    // core::TesterUsageQueue::kMax (3): a report added past the cap drops the
    // OLDEST, because the most recent sessions are the ones most worth the
    // site still hearing about.
    std::vector<std::string> testerUsagePending;

    // --- Beta tester APP TOKEN / portal link (see core/tester_link.hpp) -----
    //
    // A SECOND, DISTINCT credential from testerToken above: 40 lowercase hex
    // characters (core::validAppToken), never 32, so the two can never be
    // confused. Minted for this ONE install via the portal's "Link FoxSDR"
    // button (foxsdr://beta?t=<token>) or the hidden --link-tester paste box,
    // and stored here ONLY after the tester has seen their own name and
    // pressed Link (gui/app_window.cpp's drawTesterLinkPrompt) - never
    // written silently. Non-empty is what makes SYSTEM > Beta tester visible
    // at all when testerToken above is empty (see AppWindow::
    // testerSectionVisible), and is preferred over testerToken wherever both
    // are somehow present (AppWindow::activeTesterToken).
    std::string testerAppToken;

    // The tester's own display name, as the site's /api/beta/app-token/me
    // (or the migration exchange's own response) last returned it - shown in
    // "Linked to NAME" and in a replace-confirmation prompt. Never sent
    // anywhere; purely a label this app was told once.
    std::string testerAppTokenName;

    // --- Local fault capture (see PRIVACY.md and docs/DIAGNOSTICS.md) -------
    //
    // ON by default, and that needs no consent argument the usage report does:
    // NOTHING IS UPLOADED. A crash report, a hang report and the rotating log
    // are written under %LOCALAPPDATA%\FoxSDR and stay there until the user
    // chooses to send one. Off means off - no directory, no file.
    bool diagnosticsEnabled = true;

    // A full minidump beside the text report. OFF by default and never
    // automatic: a minidump is process memory, which on this application can
    // include file paths and captured I/Q. Written LOCALLY when switched on,
    // and offered for manual sending; it is never uploaded by the application.
    bool diagnosticsMinidump = false;

    // --- Sending a captured report (see PRIVACY.md, core/crash_upload.hpp) --
    //
    // The client-side rate limit and duplicate memory, persisted because a
    // crash loop IS a sequence of runs: a limit that lived only in memory would
    // reset on every restart and limit nothing. None of this is transmitted -
    // it is the state that decides whether anything is.
    //
    // `crashUploadRecent` holds "<signature> <epoch seconds>" entries, bounded
    // and validated on load (core::decodePolicyState); `crashUploadBlockedUntil`
    // is set when the server answers 429 and is the honouring of it.
    std::vector<std::string> crashUploadRecent;
    std::uint64_t crashUploadWindowStart = 0;
    std::uint32_t crashUploadWindowCount = 0;
    std::uint64_t crashUploadBlockedUntil = 0;

    // Cap for the three plugin-name lists above (pluginTuneAllowed,
    // pluginsStopped, pluginMuteOverride); see the load-semantics note in the
    // header comment. One constant, because all three hold the same kind of
    // thing (module file names) and a second bound could only ever be a
    // second number to keep in step.
    static constexpr std::size_t kMaxTuneGrants = 256;

    // A pending report is a few hundred bytes; anything beyond this is a
    // corrupt or tampered config and is dropped rather than posted.
    static constexpr std::size_t kMaxPendingReportBytes = 8192;

    // Bounds for the map window geometry above. The minimum is a window that
    // can still show its own title bar and toolbar; below that the map is not
    // a map. The maximum is generous enough for any wall of monitors anyone
    // will plausibly own and small enough that a hand-edited or corrupt value
    // cannot ask the window manager for a rectangle it has to fight.
    static constexpr int kMapWindowMinPx = 320;
    static constexpr int kMapWindowMaxPx = 16384;

    // Cap for mapPages. Far more pages than plugins anyone installs, and small
    // enough that a hand-edited file cannot make the GUI iterate an unbounded
    // list every frame.
    static constexpr std::size_t kMaxMapPages = 64;
};

// THE STATE THE APPLICATION STARTS IN: the bench, and nothing else.
//
// A saved config records what was showing when the application last closed -
// the radar scope, the demod scope, the plugin store, the fitted modules
// window, each plugin's map page. Until 0.79.1 the window reopened all of it,
// on the argument that a
// user who left a window open wanted it back. The user's own instruction
// settled it the other way: "whenever the software starts it only shows the
// main screen, regardless of what was running when it was closed." So this
// is what the window reads at start-up instead of the file as saved: the same
// config with every "open" cleared and the scope off. Everything that says
// WHERE a window sits survives - a page opened by hand comes back to the
// place it was left - and everything that says WHETHER it was open does not.
//
// ONE EXCEPTION, by the owner's later word (0.99.40: "display the patch panel
// as the main"): mainView is kept. It is not a window - it is which of the
// main window's two faces shows, the patch canvas or the spectrum - and a
// fresh install opens on the patch face, with the last one chosen coming back
// after that. Every other page still opens only from its own key, and showing
// the patch face starts nothing: the patch runs only from its own START key.
//
// A pure function over the config, rather than a rule buried in the window,
// so a test can hand it a config with everything open and check that nothing
// comes out open and nothing else changed. EngineService::restore is its one
// caller (AppWindow::applyConfig was, until shell retirement R7: the host restores now); the fields themselves are still saved, so the file remains a record
// of the last session for anyone reading it.
AppConfig startupState(AppConfig cfg);

class ConfigStore {
public:
    // %APPDATA%/foxsdr/config.json on Windows (falls back to the
    // current directory if APPDATA is unset — an unset APPDATA means a
    // deliberately stripped environment, and "." at least stays writable);
    // $XDG_CONFIG_HOME or ~/.config equivalent elsewhere. The directory is
    // not created here — save() creates it when there is something to write.
    static std::string defaultPath();

    // WHAT load() MET ON THE WAY TO `out` (0.99.118: an update must never arrive as a fresh install). Optional; load() fills it afresh.
    struct LoadReport {
        // The file could not be LOOKED AT: the existence check failed with something other than "not found". The load has FAILED (false), nothing
        // is known about the file, and nothing may be written over it.
        bool cannotLook = false;
        // The file was missing and this dated copy beside it (the full path) is what `out` holds. "" = nothing was recovered. load() writes
        // nothing: restoreFromCopy() puts the copy back under the live name.
        std::string recoveredFrom;
        // Dated copies that were passed over on the way because they could not be read as settings.
        int unreadableCopies = 0;
        // THE FILE IS NOT THERE AND NO COPY OF IT EVER WAS (true is returned, `out` is the defaults). A "true" from load() alone does not say this: a first run
        // loads too (0.99.119 - the new window's first-run screens waited for a failed load and never came).
        bool firstRun = false;
    };

    // Semantics documented in the header comment above. `out` is always
    // fully assigned: defaults first, then whatever the file legitimately
    // overrides — so a false return still leaves a usable config.
    //
    // A MISSING FILE WITH A DATED COPY BESIDE IT IS NOT A FIRST RUN: the newest copy that reads is loaded (true, report->recoveredFrom), falling to
    // the next newest, and to defaults when none reads. Only a missing file with no copy at all is a first run.
    static bool load(const std::string& path, AppConfig& out, std::string& error, LoadReport* report = nullptr);

    // Puts the dated copy `copy` back as `path`, only when nothing is under `path` (false otherwise, and on a failed copy; `error` says why). The
    // copy itself stays. The live file appears whole or not at all.
    static bool restoreFromCopy(const std::string& path, const std::string& copy, std::string& error);

    // THE WAY OUT WHEN A SAVED VALUE STOPS THE PROGRAM FROM STARTING (review core-1 finding 2). A missing settings file now brings the newest dated copy back,
    // so deleting config.json by hand is no longer a fresh start; a person who cannot reach any screen creates an empty file named start-fresh beside
    // config.json instead. At the next start (before anything is loaded) that file is removed and the settings file and every dated copy are MOVED, not
    // deleted, into a folder "fresh-start-<YYYYMMDD-HHMMSS>" (UTC) beside them: the start is then a first run. Nothing else in the folder is touched.
    struct FreshStart {
        bool markerFound = false;   // the start-fresh file was there
        int moved = 0;              // files set aside (the settings file and the dated copies)
        bool failed = false;        // something could not be moved: the marker is left, and what could not move stays where it was
        std::string folder;         // the folder's name (no path)
    };
    static std::string freshStartMarker(const std::string& path);
    static FreshStart takeFreshStartMarker(const std::string& path);

    // THE START THAT SHOULD NAME ITSELF (0.99.118). When there is NO settings file at `path` but FoxSDR has plainly run here before - dated copies of it,
    // plugin files in `pluginDir`, log files in `logDir` - this says which were found, with counts and no path: "dated settings copies: 2, plugin files:
    // 12, log files from earlier runs: 3". "" when the file is there (or cannot be looked at), or when none of the three is. It reads names only, writes
    // nothing and SENDS NOTHING: it is for one log line. Asked BEFORE this run opens its own log.
    static std::string describeLeftovers(const std::string& path, const std::string& pluginDir, const std::string& logDir);

    // TEST SEAMS, null in every shipped build. The save step hook is called by writeFile() after the dated copy is made and before the live file is
    // replaced; the look fault hook makes load()'s existence check of a path it returns true for fail as "permission denied". Pass nullptr to remove.
    using SaveStepHook = void (*)(const std::string& livePath);
    static void setSaveStepHookForTest(SaveStepHook hook);
    using LookFaultHook = bool (*)(const std::string& path);
    static void setLookFaultForTest(LookFaultHook hook);

    // load() minus the file: the same rules over a document already in hand (shell retirement R5: a half of the configuration crosses
    // the table as the text serialize() makes, and is read back by this). `label` names the document in the messages; load() passes
    // the path, so its sentences are unchanged. `out` is always fully assigned, as load()'s is.
    static bool parse(const std::string& text, const std::string& label, AppConfig& out, std::string& error);

    // Atomic write (temp file + rename over target, see header comment).
    // On failure returns false with `error` set and the previous target
    // content — if any — intact; the temp file is cleaned up.
    static bool save(const std::string& path, const AppConfig& cfg, std::string& error);

    // THE TWO HALVES save() COMPOSES, SPLIT OUT FOR gui::ConfigWriter (0.97.2).
    //
    // Field report "hang ntdll.dll @ cascade::core::ConfigStore::save"
    // (0.96.3): the GUI thread's periodic debounced save (AppWindow::
    // maybeSaveConfig, called once a frame) went through the ucrtbase buffered
    // file write and stopped there - a slow or cloud-synced %APPDATA%, an
    // antivirus holding the file, and every one of them things the
    // application has to survive rather than merely hope never happens. The
    // fix follows this product's established shape for blocking work on the
    // GUI thread (core/audio_open.hpp): the write moves to a worker, and the
    // worker needs the JSON text and the byte-write done as two separate
    // steps so the CHEAP one (building the JSON) can stay on the GUI thread -
    // where it belongs, because the config being saved is CURRENT state read
    // off live objects - while the EXPENSIVE one (the actual file I/O) runs
    // off it entirely.
    //
    // serialize() is everything save() does before it touches the
    // filesystem: build the JSON text, in the exact on-disk shape save() has
    // always produced. Pure and fast - it is still called synchronously by
    // save() itself and by every existing caller of that function, which is
    // why this split changes nothing about save()'s own behaviour or the
    // bytes it writes.
    static std::string serialize(const AppConfig& cfg);

    // writeFile() is everything save() does AFTER the JSON exists: the
    // atomic temp-file-then-rename this class has always used (see the
    // header comment above), with no AppConfig in sight. THIS is the
    // blocking part - the one a slow disk or a locked target can stall on -
    // and it is the seam gui::ConfigWriter's worker calls: the same
    // atomicity guarantee, on a thread that is not the GUI thread's.
    static bool writeFile(const std::string& path, const std::string& text, std::string& error);

    // THE DATED COPIES (docs/engine-stage4.md 6.48): writeFile() keeps the version it replaces as "<path>.<YYYYMMDD-HHMMSS>.bak"
    // beside the file and prunes to the newest kBackupsKept, so a user can put a last good settings file back by hand - and load()
    // uses the newest one when the file itself is missing. No copy when the text is unchanged or the file is not there yet; a copy that
    // fails never refuses the save. The live file is COPIED, never moved away: there is no moment with no settings file. A save that
    // turns a data switch off turns it off in every copy too.
    static constexpr std::size_t kBackupsKept = 5;
    static std::string backupName(const std::string& path, std::time_t when);
    // The copies writeFile() made for `path`, oldest first (by their stamp); a file of another shape is not listed.
    static std::vector<std::string> backupsOf(const std::string& path);

private:
    // The dated copy it made ("" = none), so a failed replace can remove it; `oldText` is the text about to be replaced when it differs.
    static std::string backupBeforeReplace(const std::filesystem::path& target, const std::string& newText, std::string& oldText);
    static void pruneBackups(const std::string& path, const std::string& justMade);
    static void switchOffInBackups(const std::string& path, const std::string& oldText, const std::string& newText);
};

}  // namespace cascade::core
