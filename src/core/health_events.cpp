// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include "core/health_events.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <tuple>

#include <nlohmann/json.hpp>

#include "core/event_trail.hpp"
#include "core/frame_timing.hpp"
#include "core/i18n.hpp"
#include "core/rtl_open_case.hpp"
#include "core/rtl_tuner_case.hpp"
#include "core/issue_report.hpp"
#include "core/telemetry.hpp"

namespace cascade::core::health {

namespace {

// WHAT THE PROGRAM RECOVERED FROM: the words and, for each, whether it is counted
// once a session (it can repeat by itself) or once an occurrence. The order is the
// enum's and the written order.
struct RecoveredInfo {
    const char* word;
    bool oncePerSession;
};
constexpr RecoveredInfo kRecovered[kRecoveredCount] = {
    {"audio", true},        // the watchdog retries every second
    {"reopen", true},       // at most once a minute, by itself
    {"srcthread", false},   // each is a leaked thread: how many is the point
    {"vendorcall", false},  // likewise
    {"ringdrop", true},     // a ring that overflows overflows again
    {"dspexc", false},      // the receiver stops; a restart is a new occurrence
    {"cfgsave", true},      // the debounce retries it by itself
    {"enumchild", true},    // every rescan can meet it again
    {"pluginapi", true},    // a plugin that throws once throws every frame
    {"webroute", true},     // a client that polls a failing route
    {"patchload", false},   // start-up, once by nature
    {"sdrenum", true},      // the service stays wedged
    {"sdrlost", true},      // the session stays lost
    {"audiolead", true},    // the lead steps up at most three times, and "this session had it" is the fact
    {"viewport", true},     // separate windows stay off for the session: "this session had it" is the fact
    // The 2026-10-28 survey's words (0.99.100). Once a session where the fault repeats by
    // itself or condemns something for the session; once an occurrence where each is a
    // separate event the person met.
    {"readerleak", true},    // the radio is condemned for the session
    {"closeleak", true},     // a wedged host API wedges every close
    {"linkstranded", true},  // the link stays stranded
    {"streamrestart", true}, // a pipe that halts halts again
    {"tunerretry", true},    // a marginal bus stays marginal
    {"latecall", true},      // a slow driver stays slow
    {"scanlimit", true},     // every rescan can run out of time again
    {"usbstuck", true},      // the wedged node stays wedged
    {"ratesdefault", false}, // per open: each is a radio the person opened
    {"gainrefused", false},  // per open
    {"ppmrefused", false},   // per open or change
    {"iqfilegone", true},    // start-up, once by nature
    {"cataloguebad", true},  // start-up, once by nature
    {"catstop", false},      // per stop
    {"filekept", true},      // start-up, once by nature
    {"takeheader", false},   // per take: each is a recording the person made
    {"sentinelgone", true},  // the watcher is gone for the session
    {"displaywatch", true},  // start-up, once by nature
    {"devlatch", true},      // the service can raise it again on every start; "this session had it" is the fact
    {"softgl", true},        // a state of the whole run, counted once
    {"pluginfault", false},       // each absorbed fault switches that plugin off, so the next is another plugin's or another session's
    {"pluginquarantine", false},  // likewise: one per plugin switched off
    {"pluginwedge", false},       // each is a call that never returned (or an unload that timed out inside one)
    {"pluginoveruse", true},      // a plugin that is slow is slow every frame: "this session had one" is the fact
    {"threadwedge", false}, // each is a worker reported late by the watchdog's poll; a thread must recover before it can be counted again
    {"companioncrash", false},   // engine fixes 7: each report carries its own count (the plugin batches, at most one a minute per kind); the issue report is once a session
    {"companionstall", false},
    {"companionbreak", false},
    {"companiongaveup", false},
    {"streamback", true},      // a pipe that halts halts again; "this session had one" is the fact
    {"streamfail", true},      // the radio is closed; one is the story
    {"usbreopen", true},       // a bus that drops a radio drops it again
    {"usbreopenfail", true},
    {"pluginload", true},      // never counted: the word of the named issue report (reportPluginWouldNotLoad)
};

// The frame timer's own names for the scopes, but for `user-wait`.
const std::vector<std::string>& scopeWordList() {
    static const std::vector<std::string> w = [] {
        std::vector<std::string> v;
        for (int i = 0; i < kFrameScopeCount; ++i) {
            if (i != static_cast<int>(FrameScope::UserWait)) { v.push_back(kFrameScopeNames[i]); }
        }
        return v;
    }();
    return w;
}

// The widths of the tiers: 250ms, 1s, 5s.
const std::vector<std::string>& tierWordList() {
    static const std::vector<std::string> w = [] {
        std::vector<std::string> v;
        for (int t = 0; t < kSlowFrameTiers; ++t) {
            const std::int64_t ns = kSlowFrameTierNs[t];
            v.push_back(ns % 1'000'000'000LL == 0 ? std::to_string(ns / 1'000'000'000LL) + "s"
                                                  : std::to_string(ns / 1'000'000LL) + "ms");
        }
        return v;
    }();
    return w;
}

// HOW FAR A SESSION GOT: the words and the written order (the enum's).
constexpr const char* kMilestones[kMilestoneCount] = {
    "launched", "window", "enumerated", "streaming", "audio", "webspectrum", "working",
};

const std::vector<std::string>& milestoneWordList() {
    static const std::vector<std::string> w = [] {
        std::vector<std::string> v;
        for (const char* m : kMilestones) { v.push_back(m); }
        return v;
    }();
    return w;
}

const std::vector<std::string>& recoveredWordList() {
    static const std::vector<std::string> w = [] {
        std::vector<std::string> v;
        for (const RecoveredInfo& r : kRecovered) { v.push_back(r.word); }
        return v;
    }();
    return w;
}

// ---------------------------------------------------------------------------
// The tables. THESE ARE THE VOCABULARY: a word that is not here cannot be made
// into a token, written to the ledger, sent, or stored by the Worker (whose
// copy is checked against these by tests/test_health_events.cpp).
// ---------------------------------------------------------------------------

using Words = std::vector<std::string>;

const Words& driverWords() {
    static const Words w = {"rtlsdr", "hackrf", "airspy", "airspyhf", "sdrplay", "mirisdr",
                            "rx888",  "pluto",  "aor",    "hydrasdr", "rtltcp",   "soapy",
                            "soundcard", "other"};
    return w;
}
const Words& radioReasonWords() {
    static const Words w = {"busy", "driver", "bind", "absent", "timeout", "vendor", "rate", "control", "other"};
    return w;
}
const Words& apiWords() {
    static const Words w = {"mme", "dsound", "wasapi", "wdmks", "asio", "alsa",
                            "jack", "oss",   "coreaudio", "none", "other"};
    return w;
}
const Words& soundReasonWords() {
    static const Words w = {"nodevice", "busy", "format", "host", "other"};
    return w;
}
const Words& installWords() {
    static const Words w = {"net", "hash", "write", "other"};
    return w;
}
const Words& loadWords() {
    static const Words w = {"abi", "retired", "load"};
    return w;
}
// Which steps of an update happened (UpdateStep, the enum's order).
const Words& updStepWordList() {
    static const Words w = {"shown", "download", "verified", "install", "notnow", "off"};
    return w;
}
// The radio-setup check's finding kinds (core/radio_setup.hpp kindName()) and the
// families it names (its kFamily* constants), "none" for a finding about no radio.
const Words& setupKindWords() {
    static const Words w = {"usable", "wrong-driver", "vendor-missing",
                            "not-visible", "no-device", "not-checked"};
    return w;
}
const Words& setupFamilyWords() {
    static const Words w = {"rtlsdr", "airspy", "airspyhf", "hackrf",
                            "sdrplay", "usrp", "lime", "none"};
    return w;
}

}  // namespace

const std::vector<VocabularyEntry>& vocabulary() {
    // The written order of tokens in a record is this order, then the order of
    // each qualifier list.
    static const std::vector<VocabularyEntry> v = {
        // field-early-warning: FIRST in the written order, so that in the rare record that
        // cannot hold everything the stages a session reached are the last thing lost, and
        // every token after them is where it always was relative to the others. Counted once
        // a session each; `launched` is the session count of the record (see Milestone).
        {"reached", {milestoneWordList()}, true},
        {"scan_none", {}, true},
        {"radio_open", {driverWords()}, false},
        {"radio_data", {driverWords()}, false},
        {"radio_fail", {driverWords(), radioReasonWords()}, false},
        {"sound_ok", {apiWords()}, true},
        {"sound_fail", {apiWords(), soundReasonWords()}, true},
        {"upd_check", {}, false},
        {"upd_dl", {}, false},
        {"upd_verify", {}, false},
        {"upd_run", {}, false},
        {"plug_cat", {}, false},
        {"plug_inst", {installWords()}, false},
        {"plug_load", {loadWords()}, true},
        {"rec_fail", {}, false},
        // 0.99.107: before `slow` and `recovered`, which stay last so a full record
        // loses them first. Once a session for each finding.
        {"setup", {setupKindWords(), setupFamilyWords()}, true},
        // 0.99.118: which steps of an update happened, once a session each. After `setup` and before the two families below, for the same reason.
        {"upd_step", {updStepWordList()}, true},
        // 0.99.65: LAST in the written order, so a record an older
        // Worker reads has every earlier token where it always was.
        {"slow", {scopeWordList(), tierWordList()}, false},
        {"recovered", {recoveredWordList()}, false},
    };
    return v;
}

namespace {

// A token taken apart: where its event and each qualifier sit in the tables.
enum class Family : std::uint8_t { Base, Slow, Recovered };

struct Parsed {
    int event = -1;
    int q1 = -1;
    int q2 = -1;
    bool once = false;
    bool radioFail = false;
    Family family = Family::Base;
};

int indexOf(const Words& w, std::string_view s) {
    for (std::size_t i = 0; i < w.size(); ++i) {
        if (w[i] == s) { return static_cast<int>(i); }
    }
    return -1;
}

bool parseToken(std::string_view token, Parsed& out) {
    out = Parsed{};
    if (token.empty() || token.size() > 40) { return false; }
    // name[.q1[.q2]]
    std::string_view parts[3];
    std::size_t n = 0;
    std::size_t at = 0;
    while (true) {
        const std::size_t dot = token.find('.', at);
        if (n >= 3) { return false; }
        parts[n++] = token.substr(at, dot == std::string_view::npos ? std::string_view::npos : dot - at);
        if (dot == std::string_view::npos) { break; }
        at = dot + 1;
    }
    const std::vector<VocabularyEntry>& v = vocabulary();
    for (std::size_t e = 0; e < v.size(); ++e) {
        if (v[e].name != parts[0]) { continue; }
        if (v[e].qualifiers.size() + 1 != n) { return false; }
        out.event = static_cast<int>(e);
        out.once = v[e].oncePerSession;
        out.radioFail = v[e].name == "radio_fail";
        out.family = v[e].name == "slow"        ? Family::Slow
                     : v[e].name == "recovered" ? Family::Recovered
                                                : Family::Base;
        if (n >= 2) {
            out.q1 = indexOf(v[e].qualifiers[0], parts[1]);
            if (out.q1 < 0) { return false; }
        }
        if (n >= 3) {
            out.q2 = indexOf(v[e].qualifiers[1], parts[2]);
            if (out.q2 < 0) { return false; }
        }
        // Whether a recovery is once a session is the word's, not the family's.
        if (out.family == Family::Recovered) {
            out.once = kRecovered[static_cast<std::size_t>(out.q1)].oncePerSession;
        }
        return true;
    }
    return false;
}

std::tuple<int, int, int> orderKey(const Parsed& p) { return {p.event, p.q1, p.q2}; }

std::string build(const char* name, const std::string& q1 = std::string(),
                  const std::string& q2 = std::string()) {
    std::string s = name;
    if (!q1.empty()) { s += "." + q1; }
    if (!q2.empty()) { s += "." + q2; }
    return s;
}

std::string lowerCopy(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
    }
    return out;
}

std::filesystem::path utf8Path(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

}  // namespace

std::vector<std::string> allTokens() {
    std::vector<std::string> out;
    for (const VocabularyEntry& e : vocabulary()) {
        if (e.qualifiers.empty()) {
            out.push_back(e.name);
        } else if (e.qualifiers.size() == 1) {
            for (const std::string& a : e.qualifiers[0]) { out.push_back(e.name + "." + a); }
        } else {
            for (const std::string& a : e.qualifiers[0]) {
                for (const std::string& b : e.qualifiers[1]) { out.push_back(e.name + "." + a + "." + b); }
            }
        }
    }
    return out;
}

bool validToken(std::string_view token) {
    Parsed p;
    return parseToken(token, p);
}

// ---------------------------------------------------------------------------
// Reduction to the vocabulary
// ---------------------------------------------------------------------------

std::string driverWord(std::string_view driverKind) {
    const std::string k = lowerCopy(driverKind);
    return indexOf(driverWords(), k) >= 0 ? k : std::string("other");
}

AudioApi audioApiFromName(std::string_view hostApiName) {
    const std::string n = lowerCopy(hostApiName);
    auto has = [&n](const char* s) { return n.find(s) != std::string::npos; };
    if (n.empty()) { return AudioApi::None; }
    if (has("wasapi")) { return AudioApi::Wasapi; }
    if (has("directsound")) { return AudioApi::DirectSound; }
    if (has("wdm")) { return AudioApi::Wdmks; }
    if (has("asio")) { return AudioApi::Asio; }
    if (has("mme")) { return AudioApi::Mme; }
    if (has("alsa")) { return AudioApi::Alsa; }
    if (has("jack")) { return AudioApi::Jack; }
    if (has("oss")) { return AudioApi::Oss; }
    if (has("core audio") || has("coreaudio")) { return AudioApi::CoreAudio; }
    return AudioApi::Other;
}

const char* audioApiWord(AudioApi api) {
    switch (api) {
        case AudioApi::Mme: return "mme";
        case AudioApi::DirectSound: return "dsound";
        case AudioApi::Wasapi: return "wasapi";
        case AudioApi::Wdmks: return "wdmks";
        case AudioApi::Asio: return "asio";
        case AudioApi::Alsa: return "alsa";
        case AudioApi::Jack: return "jack";
        case AudioApi::Oss: return "oss";
        case AudioApi::CoreAudio: return "coreaudio";
        case AudioApi::None: return "none";
        case AudioApi::Other: break;
    }
    return "other";
}

const char* radioReasonWord(RadioReason r) {
    switch (r) {
        case RadioReason::Busy: return "busy";
        case RadioReason::Driver: return "driver";
        case RadioReason::Bind: return "bind";
        case RadioReason::Absent: return "absent";
        case RadioReason::Timeout: return "timeout";
        case RadioReason::Vendor: return "vendor";
        case RadioReason::Rate: return "rate";
        case RadioReason::Control: return "control";
        case RadioReason::Other: break;
    }
    return "other";
}

const char* soundReasonWord(SoundReason r) {
    switch (r) {
        case SoundReason::NoDevice: return "nodevice";
        case SoundReason::Busy: return "busy";
        case SoundReason::Format: return "format";
        case SoundReason::Host: return "host";
        case SoundReason::Other: break;
    }
    return "other";
}

namespace {

// THE SENTENCES THE DRIVERS TRANSLATE. Most driver errors are English text, but
// a few go through tr() (the SDRplay API advice, AOR's cable and driver
// advice), and a Spanish or Japanese window would hand the classifier those in
// Spanish or Japanese. Each is matched in the language in force as well as in
// English: the error was produced in this process, in this language. The keys
// are the drivers' own strings, held to them by tests/test_health_events.cpp
// (each must be a key in the translation catalogues).
struct TranslatedSentence {
    const char* english;
    RadioReason why;
};
const TranslatedSentence kTranslated[] = {
    {"SDRplay radios need the SDRplay API from sdrplay.com, version 3.x - install it and "
     "restart FoxSDR.",
     RadioReason::Driver},
    {"The AOR receiver's I/Q interface (USB 08D0:A001) is plugged in but is not bound to "
     "WinUSB - AOR's own driver (AorAlpha) and WinUSB cannot both own it. Run Zadig, select the "
     "AOR I/Q interface, choose WinUSB and click Replace Driver, then try again.",
     RadioReason::Bind},
    {"No AOR I/Q interface (USB 08D0:A001) was found. Check that the receiver's I/Q USB cable "
     "is connected and the receiver is switched on.",
     RadioReason::Absent},
    // THE RTL-SDR OPEN'S THREE "NO RADIO" SENTENCES (core/rtl_open_case.hpp): on the wrong Windows driver (bind), not plugged in (absent), could not tell (other).
    // Matched by sentence, in English and in the language in force, so no keyword in a translation can move a class.
    {cascade::core::rtlopen::kWrongDriverEnglish, RadioReason::Bind},
    {cascade::core::rtlopen::kNotPluggedEnglish, RadioReason::Absent},
    {cascade::core::rtlopen::kCannotTellEnglish, RadioReason::Other},
    {cascade::core::rtlopen::kThatOneNotPluggedEnglish, RadioReason::Absent},   // (and the fourth: radios are listed, the one asked for is not)
    // THE RTL-SDR'S UNSUPPORTED-TUNER SENTENCES (core/rtl_tuner_case.hpp): "other", the class the one sentence they replace was always filed under. They name
    // programs to run, so a keyword test (or a translation of one) must not move them to another class.
    {cascade::core::rtltuner::kNotIdentifiedEnglish, RadioReason::Other},
    {cascade::core::rtltuner::kE4000LeftToFallbackEnglish, RadioReason::Other},
};

}  // namespace

RadioReason classifyRadioOpen(std::string_view driverKind, std::string_view error) {
    for (const TranslatedSentence& t : kTranslated) {
        if (error.find(t.english) != std::string_view::npos) { return t.why; }
        const std::string local = cascade::i18n::tr(t.english);
        if (!local.empty() && error.find(local) != std::string_view::npos) { return t.why; }
    }
    // (lane HL1) The HPSDR "nothing answered" sentences NAME another program as a likely cause; nothing said the radio is held, so they are counted as they were.
    if (error.find("no HPSDR radio answered") != std::string_view::npos) { return RadioReason::Other; }
    const std::string e = lowerCopy(error);
    auto has = [&e](const char* s) { return e.find(s) != std::string::npos; };

    // THE ORDER IS THE PRECEDENCE, and it is deliberate: the more specific the
    // remedy a class implies, the earlier it is tried.
    //
    // A service or API that is missing or not running - the SDRplay service's own
    // sentence, a build with no USB support.
    if (has("service") || has("not installed") || has("could not be loaded") ||
        has("failed to load") || has("cannot load") || has("support needs") ||
        has("no module") || has("no such driver") || has("api is not")) {
        return RadioReason::Driver;
    }
    if (has("timed out") || has("timeout") || has("did not answer") || has("not answering") ||
        has("no answer") || has("did not respond") || has("never answered") ||
        // the RTL-SDR tuner's own I2C sentence (tuner_r82xx.cpp: "the tuner stopped answering on
        // the I2C bus"); "stopped answering WHILE ..." is the transports' control-transfer
        // sentence and is a control failure below
        has("stopped answering on") ||
        // Windows' ERROR_SEM_TIMEOUT (121, winerror.h): a transfer the device never completed
        has("(windows error 121)")) {
        return RadioReason::Timeout;
    }
    // Held by somebody else: the transports' shared sentence (usb_device.hpp
    // kInUseError), the RSPduo's, libusb's "claim interface", the sound APIs'.
    if (has("in use") || has("busy") || has("claim") || has("another program") ||
        has("another application") || has("sharing violation") || has("exclusive") ||
        // Windows' ERROR_SHARING_VIOLATION (32): "opening the radio failed (Windows error 32)"
        has("(windows error 32)")) {
        return RadioReason::Busy;
    }
    // A USB TRANSFER THAT FAILED while the radio was being opened (winusb_device.cpp
    // lastErrorText: "a bulk read failed (Windows error N)", "WinUsb_ResetPipe failed ...",
    // "queueing a bulk read ...", an isochronous read). The names of the WinUsb_ calls hold
    // "winusb", which the bind test below would take for "not bound to WinUSB": these
    // are a radio that answered the driver and then stopped, so they are filed with the
    // control transfers (nearest class: the contract has no word for a stream transfer,
    // CONTRACT ISSUE 15 of docs/multi-radio-records/mustfix-b.md).
    if (has("a bulk read") || has("a bulk write") || has("a single bulk") || has("queueing a bulk") ||
        has("waiting for a bulk") || has("isochronous") || has("winusb_resetpipe") ||
        has("winusb_setpipepolicy") || has("winusb_registerisochbuffer") || has("winusb_readisochpipe")) {
        return RadioReason::Control;
    }
    // Present but not reachable: not bound to WinUSB (Zadig), no permission on
    // the device node (udev).
    if (has("winusb") || has("usbfs") || has("permission") || has("access denied") ||
        has("zadig") || has("udev") || has("not authorized") ||
        // Windows' ERROR_ACCESS_DENIED (5): "opening the radio failed (Windows error 5)"
        has("(windows error 5)")) {
        return RadioReason::Bind;
    }
    if (has("sample rate") || has("samplerate")) { return RadioReason::Rate; }
    // A USB control transfer the radio refused or never completed while it was
    // being set up: the transports' "stopped answering while <step>: a control
    // transfer failed (Windows error N)" sentence (the Airspy HF+ report of
    // 2026-11-15 was counted as "other").
    if (has("control transfer") || has("stopped answering while")) {
        return RadioReason::Control;
    }
    // Not there (any more): unplugged since the scan, the serial is not on the
    // bus, nothing at the Pluto's address.
    if (has("not connected") || has("not present") || has("no longer present") ||
        has("is present") || has("there is no") || has("no sdrplay device") ||
        has("nothing at") || has("no match") || has("not found") || has("no such") ||
        has("not in the list") || has("was not found") || has("not plugged") ||
        // a saved radio kind whose settings name no device (engine.cpp restore: "the saved settings name this kind of radio but not which one"): no radio to open, nearest class absent
        has("but not which one") ||
        // the drivers' own "no <radio> with serial <n> is connected" (airspy, airspyhf, hackrf, mirisdr, rx888, aor: said "other" until now)
        (has("no ") && has(" with serial ")) ||
        // Windows' ERROR_DEVICE_NOT_CONNECTED (1167) and ERROR_NO_SUCH_DEVICE (433)
        has("(windows error 1167)") || has("(windows error 433)")) {
        return RadioReason::Absent;
    }
    // THE RTL-SDR'S OWN SET-UP SENTENCES (rtlsdr_source.cpp, tuner_r82xx.cpp): the demodulator
    // or the tuner would not take a register write or a setting during the open (what the 35
    // installs filed as "other" on 2026-11-15 said), and a Windows error that means the
    // device itself failed (ERROR_GEN_FAILURE 31, ERROR_IO_DEVICE 1117, winerror.h): the
    // radio refused set-up, which is what `control` says.
    if (has("the tuner would not") || has("the tuner's pll") || has("the demodulator would not") ||
        has("the demodulator's i2c") || has("i2c") || has("the radio's bulk endpoint would not") ||
        has("would not reset its endpoint") || has("(windows error 31)") ||
        has("(windows error 1117)")) {
        return RadioReason::Control;
    }
    // What a vendor stack said that nothing above recognised: SoapySDR's own
    // exceptions, the SDRplay API's error codes, libusb's.
    const std::string kind = lowerCopy(driverKind);
    if (kind == "soapy" || has("libusb") || has("failed:") || has("uhd") || has("vendor")) {
        return RadioReason::Vendor;
    }
    return RadioReason::Other;
}

// THE CLASS A FAILURE REPORT SAYS (docs/radio-reports-contract.md 2.1; must-fix lane E, issues 15 and 16): the nine classes of the usage record's health
// tokens, plus two the report adds so that the owner can tell three different things apart that the closed health vocabulary files as `control`: a USB bulk
// or isochronous TRANSFER (or a pipe reset) that failed while the radio was being opened, and the RTL-SDR's tuner or demodulator that would not initialise
// (PLL did not lock, I2C, register write). The health vocabulary does not change (the Worker drops a word it does not know): the token is still `control`.
const char* radioReportClassWord(std::string_view driverKind, std::string_view error) {
    const RadioReason r = classifyRadioOpen(driverKind, error);
    if (r != RadioReason::Control) { return radioReasonWord(r); }
    const std::string e = lowerCopy(error);
    auto has = [&e](const char* s) { return e.find(s) != std::string::npos; };
    // the same sentences classifyRadioOpen files as Control above ("a bulk read failed (Windows error N)", the WinUsb_ calls, isochronous reads)
    if (has("a bulk read") || has("a bulk write") || has("a single bulk") || has("queueing a bulk") || has("waiting for a bulk") || has("isochronous") ||
        has("winusb_resetpipe") || has("winusb_setpipepolicy") || has("winusb_registerisochbuffer") || has("winusb_readisochpipe")) {
        return "transfer";
    }
    // the RTL-SDR's own set-up sentences (rtlsdr_source.cpp, tuner_r82xx.cpp)
    if (has("the tuner would not") || has("the tuner's pll") || has("the demodulator would not") || has("the demodulator's i2c") || has("i2c")) {
        return "tuner";
    }
    return "control";
}

std::string radioFailWhy(std::string_view driverKind, std::string_view error) {
    return radioReasonWord(classifyRadioOpen(driverKind, error));
}

std::string tokenReached(Milestone m) {
    const std::size_t i = static_cast<std::size_t>(m);
    return i < kMilestoneCount ? build("reached", kMilestones[i]) : std::string();
}
std::string tokenScanNone() { return "scan_none"; }
std::string tokenRadioOpen(std::string_view k) { return build("radio_open", driverWord(k)); }
std::string tokenRadioData(std::string_view k) { return build("radio_data", driverWord(k)); }
std::string tokenRadioFail(std::string_view k, RadioReason why) {
    return build("radio_fail", driverWord(k), radioReasonWord(why));
}
std::string tokenSoundOk(AudioApi api) { return build("sound_ok", audioApiWord(api)); }
std::string tokenSoundFail(AudioApi api, SoundReason why) {
    return build("sound_fail", audioApiWord(api), soundReasonWord(why));
}
std::string tokenUpdateCheck() { return "upd_check"; }
std::string tokenUpdateDownload() { return "upd_dl"; }
std::string tokenUpdateVerify() { return "upd_verify"; }
std::string tokenUpdateRun() { return "upd_run"; }
const std::vector<std::string>& updateStepWords() { return updStepWordList(); }
std::string tokenUpdateStep(UpdateStep s) {
    const std::size_t i = static_cast<std::size_t>(s);
    return i < kUpdateStepCount ? build("upd_step", updStepWordList()[i]) : std::string();
}
std::string tokenPluginCatalogue() { return "plug_cat"; }
std::string tokenPluginInstall(InstallClass c) {
    return build("plug_inst", installWords()[static_cast<std::size_t>(c)]);
}
std::string tokenPluginLoad(LoadClass c) {
    return build("plug_load", loadWords()[static_cast<std::size_t>(c)]);
}
std::string tokenRecordFail() { return "rec_fail"; }
std::string tokenSetup(SetupKind kind, std::string_view family) {
    const std::string f = lowerCopy(family);
    return build("setup", setupKindWords()[static_cast<std::size_t>(kind)],
                 indexOf(setupFamilyWords(), f) >= 0 ? f : std::string("none"));
}

// ---------------------------------------------------------------------------
// Counts and their encoding
// ---------------------------------------------------------------------------

namespace {

bool isSlowOrRecovered(const std::string& token) {
    return token.rfind("slow.", 0) == 0 || token.rfind("recovered.", 0) == 0;
}

// Adds `n` to `token`'s count in `into`, keeping every bound OF A LEDGER: a new
// failure token is refused once kMaxBaseTokens failure tokens are held, or once
// kMaxRadioFailTokens of them are radio failures; a count stops at kMaxCount.
// `slow` and `recovered` tokens are never refused for how many are held - there
// are only 54 and 13 of them, the vocabulary bounds them - because the cap that
// applies to them is the RECORD's (selectForRecord keeps the worst), and a ledger
// that dropped the rest on arrival could not know which were the worst.
// True when anything was added.
bool addCapped(Counts& into, const std::string& token, std::uint64_t n) {
    Parsed p;
    if (n == 0 || !parseToken(token, p)) { return false; }
    auto it = into.find(token);
    if (it == into.end()) {
        if (p.family == Family::Base) {
            std::size_t base = 0;
            std::size_t fails = 0;
            for (const auto& kv : into) {
                if (isSlowOrRecovered(kv.first)) { continue; }
                ++base;
                if (kv.first.rfind("radio_fail.", 0) == 0) { ++fails; }
            }
            if (base >= kMaxBaseTokens) { return false; }
            if (p.radioFail && fails >= kMaxRadioFailTokens) { return false; }
        }
        it = into.emplace(token, 0u).first;
    }
    const std::uint64_t sum = static_cast<std::uint64_t>(it->second) + n;
    it->second = static_cast<std::uint32_t>(std::min<std::uint64_t>(sum, kMaxCount));
    return true;
}

std::vector<std::pair<std::string, std::uint32_t>> inWrittenOrder(const Counts& counts) {
    std::vector<std::pair<std::tuple<int, int, int>, std::pair<std::string, std::uint32_t>>> keyed;
    for (const auto& kv : counts) {
        Parsed p;
        if (kv.second == 0 || !parseToken(kv.first, p)) { continue; }
        keyed.push_back({orderKey(p), {kv.first, std::min(kv.second, kMaxCount)}});
    }
    std::sort(keyed.begin(), keyed.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::pair<std::string, std::uint32_t>> out;
    for (auto& k : keyed) { out.push_back(std::move(k.second)); }
    return out;
}

}  // namespace

Counts selectForRecord(const Counts& counts) {
    struct Item {
        std::string token;
        std::uint32_t n;
        Parsed p;
    };
    std::vector<Item> base, slow, recovered;
    for (const auto& kv : counts) {
        Parsed p;
        if (kv.second == 0 || !parseToken(kv.first, p)) { continue; }
        Item it{kv.first, std::min(kv.second, kMaxCount), p};
        (p.family == Family::Slow ? slow : p.family == Family::Recovered ? recovered : base)
            .push_back(std::move(it));
    }
    auto writtenFirst = [](const Item& a, const Item& b) { return orderKey(a.p) < orderKey(b.p); };

    // The failure families: the earlier in the written order, within their caps.
    std::sort(base.begin(), base.end(), writtenFirst);
    std::vector<Item> chosen;
    std::size_t fails = 0;
    for (Item& it : base) {
        if (chosen.size() >= kMaxBaseTokens) { break; }
        if (it.p.radioFail) {
            if (fails >= kMaxRadioFailTokens) { continue; }
            ++fails;
        }
        chosen.push_back(std::move(it));
    }
    // `slow`, over its cap: the worst - the higher tier, then the higher count, then
    // the earlier in the written order.
    if (slow.size() > kMaxSlowTokens) {
        std::sort(slow.begin(), slow.end(), [&](const Item& a, const Item& b) {
            if (a.p.q2 != b.p.q2) { return a.p.q2 > b.p.q2; }
            if (a.n != b.n) { return a.n > b.n; }
            return writtenFirst(a, b);
        });
        slow.resize(kMaxSlowTokens);
    }
    // `recovered`, over its cap: the higher count, then the earlier in the written order.
    if (recovered.size() > kMaxRecoveredTokens) {
        std::sort(recovered.begin(), recovered.end(), [&](const Item& a, const Item& b) {
            if (a.n != b.n) { return a.n > b.n; }
            return writtenFirst(a, b);
        });
        recovered.resize(kMaxRecoveredTokens);
    }
    for (Item& it : slow) { chosen.push_back(std::move(it)); }
    for (Item& it : recovered) { chosen.push_back(std::move(it)); }
    std::sort(chosen.begin(), chosen.end(), writtenFirst);

    // The text: tokens are added in the written order until the next would not fit.
    Counts out;
    std::size_t bytes = 0;
    for (const Item& it : chosen) {
        const std::size_t piece = it.token.size() + 1 + std::to_string(it.n).size();
        const std::size_t add = piece + (out.empty() ? 0 : 1);
        if (bytes + add > kMaxEncodedBytes) { break; }
        bytes += add;
        out[it.token] = it.n;
    }
    return out;
}

std::string encode(const Counts& counts) {
    std::string out;
    for (const auto& kv : inWrittenOrder(selectForRecord(counts))) {
        if (!out.empty()) { out += ','; }
        out += kv.first + "=" + std::to_string(kv.second);
    }
    return out;
}

bool decode(std::string_view text, Counts& out) {
    out.clear();
    if (text.empty()) { return true; }
    if (text.size() > kMaxEncodedBytes) { return false; }
    std::size_t at = 0;
    // Each family has its own cap: the failures, `slow`, `recovered`.
    std::size_t pairs[3] = {0, 0, 0};
    const std::size_t caps[3] = {kMaxBaseTokens, kMaxSlowTokens, kMaxRecoveredTokens};
    while (at <= text.size()) {
        const std::size_t comma = text.find(',', at);
        const std::string_view piece =
            text.substr(at, comma == std::string_view::npos ? std::string_view::npos : comma - at);
        const std::size_t eq = piece.find('=');
        if (eq == std::string_view::npos) { out.clear(); return false; }
        const std::string token(piece.substr(0, eq));
        const std::string_view digits = piece.substr(eq + 1);
        Parsed p;
        if (!parseToken(token, p) || digits.empty() || digits.size() > 3) { out.clear(); return false; }
        std::uint32_t n = 0;
        for (char c : digits) {
            if (c < '0' || c > '9') { out.clear(); return false; }
            n = n * 10 + static_cast<std::uint32_t>(c - '0');
        }
        const std::size_t f = static_cast<std::size_t>(p.family);
        if (n < 1 || n > kMaxCount || out.count(token) != 0 || ++pairs[f] > caps[f]) {
            out.clear();
            return false;
        }
        out[token] = n;
        if (comma == std::string_view::npos) { break; }
        at = comma + 1;
    }
    return true;
}

std::string sanitise(std::string_view text) {
    Counts kept;
    std::size_t at = 0;
    // Bounded input: a megabyte of rubbish is not walked.
    if (text.size() > 4096) { text = text.substr(0, 4096); }
    while (at <= text.size()) {
        const std::size_t comma = text.find(',', at);
        const std::string_view piece =
            text.substr(at, comma == std::string_view::npos ? std::string_view::npos : comma - at);
        const std::size_t eq = piece.find('=');
        if (eq != std::string_view::npos) {
            const std::string token(piece.substr(0, eq));
            const std::string_view digits = piece.substr(eq + 1);
            if (!digits.empty() && digits.size() <= 4 &&
                std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
                std::uint64_t n = 0;
                for (char c : digits) { n = n * 10 + static_cast<std::uint64_t>(c - '0'); }
                addCapped(kept, token, n);
            }
        }
        if (comma == std::string_view::npos) { break; }
        at = comma + 1;
    }
    return encode(kept);
}

std::uint64_t sumOf(const Counts& counts, std::string_view eventName) {
    std::uint64_t total = 0;
    for (const auto& kv : counts) {
        const std::string_view t = kv.first;
        if (t == eventName ||
            (t.size() > eventName.size() && t.compare(0, eventName.size(), eventName) == 0 &&
             t[eventName.size()] == '.')) {
            total += kv.second;
        }
    }
    return total;
}

// ---------------------------------------------------------------------------
// The ledger
// ---------------------------------------------------------------------------

struct HealthLedger::Shared {
    mutable std::mutex m;                 // guards everything below but `io`
    mutable std::condition_variable cv;   // the writer going idle
    std::mutex io;                        // serialises writes and removals of the file
    std::string path;
    std::string installId;
    Counts counts;                        // earlier sessions' plus this one's
    Counts prior;                         // what the file held at arm(): earlier sessions only
    bool decided = false;
    bool armed = false;
    bool allowed = true;
    bool dirty = false;
    bool writing = false;
    std::uint64_t generation = 0;         // moves when the target changes
    std::set<std::string> once;           // events already counted this run
};

namespace {

using SharedPtr = std::shared_ptr<HealthLedger::Shared>;

}  // namespace

std::string HealthLedger::fileText(const std::string& installId, const Counts& counts) {
    std::string text = installId + "\n";
    for (const auto& kv : inWrittenOrder(counts)) {
        text += kv.first + "=" + std::to_string(kv.second) + "\n";
    }
    return text;
}

bool HealthLedger::parseFileText(const std::string& text, const std::string& installId,
                                 Counts& out) {
    out.clear();
    if (!validInstallId(installId)) { return false; }
    std::size_t at = 0;
    bool first = true;
    while (at < text.size()) {
        std::size_t nl = text.find('\n', at);
        if (nl == std::string::npos) { nl = text.size(); }
        std::string line = text.substr(at, nl - at);
        while (!line.empty() && line.back() == '\r') { line.pop_back(); }
        at = nl + 1;
        if (first) {
            if (line != installId) { out.clear(); return false; }
            first = false;
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) { continue; }
        const std::string token = line.substr(0, eq);
        const std::string digits = line.substr(eq + 1);
        if (digits.empty() || digits.size() > 9 ||
            !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            continue;
        }
        std::uint64_t n = 0;
        for (char c : digits) { n = n * 10 + static_cast<std::uint64_t>(c - '0'); }
        addCapped(out, token, std::min<std::uint64_t>(n, kMaxCount));
    }
    return !first;
}

std::string HealthLedger::pathIn(const std::string& configDir) {
    if (configDir.empty()) { return std::string(); }
    return configDir + "/" + kFileName;
}

void HealthLedger::removeFile(const std::string& path) {
    if (path.empty()) { return; }
    std::error_code ec;
    std::filesystem::remove(utf8Path(path), ec);
}

namespace {

// Writes `text` over `path` through a temporary file and a rename, so a process
// ended mid-write leaves the old file or the new one and never half of one.
void writeAtomically(const std::string& path, const std::string& text) {
    const std::filesystem::path file = utf8Path(path);
    std::filesystem::path tmp = file;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) { return; }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) {
            out.close();
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, file, ec);
    if (ec) { std::filesystem::remove(tmp, ec); }
}

}  // namespace

static std::atomic<void (*)()> g_writeHook{nullptr};

// The writer: one short-lived thread at a time, started by the first change and
// ending when nothing is left to write. It owns a share of the state, so the
// ledger may be gone before it finishes, and the caller never waits on a disk.
static void healthWriterLoop(SharedPtr s) {
    for (;;) {
        std::uint64_t gen = 0;
        std::string path;
        {
            std::lock_guard<std::mutex> lk(s->m);
            if (!s->dirty || !s->armed || s->path.empty()) {
                s->dirty = false;
                s->writing = false;
                s->cv.notify_all();
                return;
            }
            s->dirty = false;
            gen = s->generation;
            path = s->path;
        }
        std::lock_guard<std::mutex> io(s->io);
        std::string text;
        bool remove = false;
        {
            std::lock_guard<std::mutex> lk(s->m);
            // Switched off or retargeted while this waited: the new state has
            // scheduled its own write (or removal), and writing now could bring
            // back a file that was just deleted.
            if (!s->armed || s->generation != gen) { continue; }
            if (s->counts.empty()) {
                remove = true;
            } else {
                text = HealthLedger::fileText(s->installId, s->counts);
            }
        }
        // A test's slow disk: runs on THIS thread, with the ledger's lock released,
        // so it can only ever delay the file and never a caller of note().
        if (void (*hook)() = g_writeHook.load()) { hook(); }
        if (remove) {
            std::error_code ec;
            std::filesystem::remove(utf8Path(path), ec);
        } else {
            writeAtomically(path, text);
        }
    }
}

// Marks the state changed and makes sure a writer is running. `m` is held.
static void scheduleWriteLocked(const SharedPtr& s) {
    s->dirty = true;
    if (s->writing || !s->armed || s->path.empty()) { return; }
    s->writing = true;
    try {
        std::thread([s]() { healthWriterLoop(s); }).detach();
    } catch (...) {
        s->writing = false;  // no thread to be had: the next change tries again
    }
}

HealthLedger::HealthLedger() : s_(std::make_shared<Shared>()) {}

HealthLedger::~HealthLedger() = default;

void HealthLedger::arm(const std::string& path, const std::string& installId, bool loadExisting) {
    if (!validInstallId(installId)) {
        disarm();
        return;
    }
    Counts loaded;
    if (loadExisting && !path.empty()) {
        std::ifstream in(utf8Path(path), std::ios::binary);
        if (in) {
            // Bounded: 24 tokens of 40 bytes and an id is under 1.1 KB.
            char buf[4096];
            in.read(buf, sizeof buf);
            HealthLedger::parseFileText(std::string(buf, static_cast<std::size_t>(in.gcount())),
                                        installId, loaded);
        }
    }
    std::lock_guard<std::mutex> lk(s_->m);
    Counts mine;
    if (!s_->decided && s_->allowed) { mine = std::move(s_->counts); }
    s_->counts = loaded;
    s_->prior = loaded;
    bool added = false;
    for (const auto& kv : mine) { added = addCapped(s_->counts, kv.first, kv.second) || added; }
    s_->path = path;
    s_->installId = installId;
    s_->armed = true;
    s_->decided = true;
    ++s_->generation;
    if (added) { scheduleWriteLocked(s_); }
}

void HealthLedger::disarm() {
    std::string old;
    {
        std::lock_guard<std::mutex> lk(s_->m);
        old = s_->path;
        s_->counts.clear();
        s_->prior.clear();
        s_->once.clear();
        s_->path.clear();
        s_->installId.clear();
        s_->armed = false;
        s_->decided = true;
        s_->dirty = false;
        ++s_->generation;
    }
    if (!old.empty()) {
        // Off the caller's thread, for the reason the writer is: this is the
        // Settings switch on the GUI thread.
        SharedPtr s = s_;
        try {
            std::thread([s, old]() {
                std::lock_guard<std::mutex> io(s->io);
                removeFile(old);
            }).detach();
        } catch (...) {
            removeFile(old);
        }
    }
}

void HealthLedger::forget() {
    std::lock_guard<std::mutex> lk(s_->m);
    if (!s_->armed) { return; }
    s_->counts.clear();
    s_->prior.clear();
    s_->once.clear();
    ++s_->generation;
    scheduleWriteLocked(s_);   // the file now says nothing
}

void HealthLedger::setAllowed(bool allowed) {
    std::lock_guard<std::mutex> lk(s_->m);
    s_->allowed = allowed;
    // Not yet decided and now not allowed: what was held is dropped, not kept
    // for a decision that would refuse it.
    if (!allowed && !s_->decided) { s_->counts.clear(); }
}

bool HealthLedger::allowed() const {
    std::lock_guard<std::mutex> lk(s_->m);
    return s_->allowed;
}

bool HealthLedger::decided() const {
    std::lock_guard<std::mutex> lk(s_->m);
    return s_->decided;
}

bool HealthLedger::armed() const {
    std::lock_guard<std::mutex> lk(s_->m);
    return s_->armed;
}

void HealthLedger::note(const std::string& token) { note(token, 1); }

void HealthLedger::note(const std::string& token, std::uint32_t times) {
    Parsed p;
    if (times == 0 || !parseToken(token, p)) { return; }
    std::lock_guard<std::mutex> lk(s_->m);
    if (s_->decided && (!s_->armed || !s_->allowed)) { return; }
    if (!s_->decided && !s_->allowed) { return; }
    if (p.once) {
        if (!s_->once.insert(token).second) { return; }
        times = 1;
    }
    if (addCapped(s_->counts, token, times) && s_->armed) { scheduleWriteLocked(s_); }
}

Counts HealthLedger::counts() const {
    std::lock_guard<std::mutex> lk(s_->m);
    return s_->counts;
}

Counts HealthLedger::priorCounts() const {
    std::lock_guard<std::mutex> lk(s_->m);
    return s_->armed ? s_->prior : Counts();
}

std::string HealthLedger::encoded() const {
    std::lock_guard<std::mutex> lk(s_->m);
    return s_->armed ? encode(s_->counts) : std::string();
}

void HealthLedger::settle(const Counts& carried) {
    if (carried.empty()) { return; }
    std::lock_guard<std::mutex> lk(s_->m);
    if (!s_->armed) { return; }
    auto subtract = [](Counts& c, const std::string& token, std::uint32_t n) {
        auto it = c.find(token);
        if (it == c.end()) { return; }
        if (it->second <= n) { c.erase(it); } else { it->second -= n; }
    };
    for (const auto& kv : carried) {
        subtract(s_->counts, kv.first, kv.second);
        subtract(s_->prior, kv.first, kv.second);
    }
    scheduleWriteLocked(s_);
}

bool HealthLedger::flush(unsigned timeoutMs) const {
    std::unique_lock<std::mutex> lk(s_->m);
    return s_->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                           [this] { return !s_->dirty && !s_->writing; });
}

void HealthLedger::reset() {
    std::lock_guard<std::mutex> lk(s_->m);
    s_->counts.clear();
    s_->prior.clear();
    s_->once.clear();
    s_->path.clear();
    s_->installId.clear();
    s_->armed = false;
    s_->decided = false;
    s_->allowed = true;
    s_->dirty = false;
    ++s_->generation;
}

std::shared_ptr<HealthLedger> globalLedger() {
    // Never destroyed: see the header.
    static std::shared_ptr<HealthLedger>* const g =
        new std::shared_ptr<HealthLedger>(std::make_shared<HealthLedger>());
    return *g;
}

// ---------------------------------------------------------------------------
// Call-site helpers
// ---------------------------------------------------------------------------

void note(const std::string& token) { globalLedger()->note(token); }
void noteScanNone() { note(tokenScanNone()); }
void noteRadioOpen(std::string_view k) {
    // THE BREADCRUMB TRAIL (core/event_trail.hpp) notes every radio that opened, whether or not
    // usage reporting is on: it lives in memory and goes nowhere unless a fault report is filed
    // with Diagnostics on. The driver word is the vocabulary's own - never a name or a serial.
    trail::noteSource(true, driverWord(k));
    note(tokenRadioOpen(k));
    noteReached(Milestone::Streaming);
}
void noteRadioData(std::string_view k) { note(tokenRadioData(k)); }
void noteRadioFail(std::string_view k, std::string_view error) {
    note(tokenRadioFail(k, classifyRadioOpen(k, error)));
}
void noteSoundOk(std::string_view hostApiName) {
    note(tokenSoundOk(audioApiFromName(hostApiName)));
    noteReached(Milestone::Audio);
}
void noteSoundFail(AudioApi api, SoundReason why) { note(tokenSoundFail(api, why)); }
void noteUpdateCheckFailed() { note(tokenUpdateCheck()); }
void noteUpdateDownloadFailed() { note(tokenUpdateDownload()); }
void noteUpdateVerifyFailed() { note(tokenUpdateVerify()); }
void noteUpdateRunFailed() { note(tokenUpdateRun()); }
void noteUpdateStep(UpdateStep s) {
    const std::string token = tokenUpdateStep(s);
    if (!token.empty()) { note(token); }
}
void notePluginCatalogueFailed() { note(tokenPluginCatalogue()); }
void notePluginInstallFailed(InstallClass c) { note(tokenPluginInstall(c)); }
void notePluginLoadRefused(LoadClass c) { note(tokenPluginLoad(c)); }
void noteRecordFailed() { note(tokenRecordFail()); }
void noteSetupFinding(std::string_view kindWord, std::string_view family) {
    const int k = indexOf(setupKindWords(), lowerCopy(kindWord));
    if (k < 0) { return; }
    note(tokenSetup(static_cast<SetupKind>(k), family));
}

// ---------------------------------------------------------------------------
// Slow frames, and what the program recovered from (0.99.65)
// ---------------------------------------------------------------------------

const std::vector<std::string>& slowScopeWords() { return scopeWordList(); }
const std::vector<std::string>& slowTierWords() { return tierWordList(); }
const std::vector<std::string>& recoveredWords() { return recoveredWordList(); }
const std::vector<std::string>& milestoneWords() { return milestoneWordList(); }
const char* milestoneWord(Milestone m) {
    const std::size_t i = static_cast<std::size_t>(m);
    return i < kMilestoneCount ? kMilestones[i] : "";
}

namespace {
// Which milestones this PROCESS has reached: one bit each, read lock-free by the frame loop.
std::atomic<std::uint32_t> g_reachedMask{0};
}  // namespace

void noteReached(Milestone m) {
    const std::size_t i = static_cast<std::size_t>(m);
    if (i >= kMilestoneCount) { return; }
    g_reachedMask.fetch_or(1u << i, std::memory_order_relaxed);
    // Counted once a session by the ledger itself (the vocabulary says so). A ledger that is
    // off, not yet decided against, or not allowed ignores it as it ignores every event.
    note(tokenReached(m));
}

bool reached(Milestone m) {
    const std::size_t i = static_cast<std::size_t>(m);
    return i < kMilestoneCount && (g_reachedMask.load(std::memory_order_relaxed) & (1u << i)) != 0;
}

void replayReached() {
    const std::uint32_t bits = g_reachedMask.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kMilestoneCount; ++i) {
        if ((bits & (1u << i)) != 0) { note(tokenReached(static_cast<Milestone>(i))); }
    }
}

void resetReachedForTest() { g_reachedMask.store(0u, std::memory_order_relaxed); }

bool WorkingClock::second(bool radioOpen, bool samplesFlowing, bool outputReached) {
    if (working_) { return false; }
    if (radioOpen && samplesFlowing && flowing_ < kWorkingSampleSeconds) { ++flowing_; }
    if (flowing_ >= kWorkingSampleSeconds && outputReached) {
        working_ = true;
        return true;
    }
    return false;
}

std::string tokenSlowFrame(int frameScope, int tier) {
    if (frameScope < 0 || frameScope >= kFrameScopeCount ||
        frameScope == static_cast<int>(FrameScope::UserWait) || tier < 0 || tier >= kSlowFrameTiers) {
        return std::string();
    }
    return build("slow", kFrameScopeNames[frameScope], tierWordList()[static_cast<std::size_t>(tier)]);
}

const char* recoveredWord(Recovered r) {
    const std::size_t i = static_cast<std::size_t>(r);
    return i < kRecoveredCount ? kRecovered[i].word : "";
}
std::string tokenRecovered(Recovered r) {
    const std::string w = recoveredWord(r);
    return w.empty() ? std::string() : build("recovered", w);
}
bool recoveredOncePerSession(Recovered r) {
    const std::size_t i = static_cast<std::size_t>(r);
    return i < kRecoveredCount && kRecovered[i].oncePerSession;
}

void HealthLedger::setWriteHookForTest(void (*hook)()) { g_writeHook.store(hook); }

void noteSlowFrame(int frameScope, int tier) {
    const std::string token = tokenSlowFrame(frameScope, tier);
    if (!token.empty()) { note(token); }
}

void noteRecovered(Recovered r) {
    // ...AND REPORTED (0.99.100, core/issue_report.hpp): once a session per word, under
    // the Diagnostics switch rather than usage reporting, so the feed hears of a fault
    // the person met whether or not this count is ever sent.
    issue::fileIssueReportOffThread(r);
    const std::string token = tokenRecovered(r);
    if (!token.empty()) { note(token); }
}

void noteRecoveredCountOnly(Recovered r) {
    const std::string token = tokenRecovered(r);
    if (!token.empty()) { note(token); }
}

void reportPluginWouldNotLoad(const std::string& about) {
    (void)issue::fileNamedIssueReportOffThread(Recovered::PluginLoad, about);
}

namespace {
// The words raised and not yet counted: one bit each. Lock-free, so a thread that
// must not take a lock can still say "this happened".
// Sixty-four bits: the vocabulary passed thirty-two words in 0.99.100.
static_assert(kRecoveredCount <= 64, "raiseRecovered holds one bit per word");
std::atomic<std::uint64_t> g_raisedRecovered{0};
}  // namespace

void raiseRecovered(Recovered r) {
    const std::size_t i = static_cast<std::size_t>(r);
    if (i < kRecoveredCount) { g_raisedRecovered.fetch_or(1ull << i, std::memory_order_relaxed); }
}

std::uint64_t raisedRecoveredForTest() { return g_raisedRecovered.load(std::memory_order_relaxed); }
void clearRaisedRecoveredForTest() { g_raisedRecovered.store(0ull, std::memory_order_relaxed); }

void drainRecovered() {
    const std::uint64_t bits = g_raisedRecovered.exchange(0ull, std::memory_order_relaxed);
    if (bits == 0) { return; }
    for (std::size_t i = 0; i < kRecoveredCount; ++i) {
        if ((bits & (1ull << i)) == 0) { continue; }
        const Recovered r = static_cast<Recovered>(i);
        // A TUNER RETRY THAT WORKED IS NOT A FAULT (0.99.122): the command got through and the person saw nothing, so it is counted and no report is filed.
        // A retry that FAILS is not this word: the source reports it where it gives up.
        if (r == Recovered::TunerRetry) { noteRecoveredCountOnly(r); } else { noteRecovered(r); }
    }
}

void RecoveryWatch::baseline(const RecoveryReadings& r) {
    started_ = true;
    last_ = r;
}

void RecoveryWatch::poll(const RecoveryReadings& now) {
    if (!started_) {
        // The first look is the baseline: what the process had before it is not news.
        started_ = true;
        last_ = now;
        return;
    }
    auto moved = [](unsigned long long a, unsigned long long b) {
        return a > b ? static_cast<std::uint32_t>(std::min<unsigned long long>(a - b, kMaxCount)) : 0u;
    };
    auto g = globalLedger();
    if (const std::uint32_t n = moved(now.sourceThreadsAbandoned, last_.sourceThreadsAbandoned)) {
        g->note(tokenRecovered(Recovered::SrcThread), n);
        issue::fileIssueReportOffThread(Recovered::SrcThread);
    }
    if (const std::uint32_t n = moved(now.vendorCallsAbandoned, last_.vendorCallsAbandoned)) {
        g->note(tokenRecovered(Recovered::VendorCall), n);
        issue::fileIssueReportOffThread(Recovered::VendorCall);
    }
    if (const std::uint32_t n = moved(now.ringDroppedSamples, last_.ringDroppedSamples)) {
        // Counted here, every drop; the feed ROW is filed by the DSP minute
        // (AppWindow::closeDspMinute on master, Engine::closeDspMinute on the
        // engine-extraction branch) behind ringDropWorthAReport's share
        // floor - this poll sees samples, not the minute they are a share of.
        g->note(tokenRecovered(Recovered::RingDrop), n);
    }
    if (const std::uint32_t n = moved(now.dspThreadExceptions, last_.dspThreadExceptions)) {
        g->note(tokenRecovered(Recovered::DspExc), n);
        issue::fileIssueReportOffThread(Recovered::DspExc);
    }
    // THE BRANCH'S FIVE (the per-thread watchdog, the plugin containment) are polled counters like the four above, so each is
    // REPORTED as well as counted - master's rule (0.99.100, core/issue_report.hpp: filed wherever a word is counted, once a session).
    if (const std::uint32_t n = moved(now.threadWedges, last_.threadWedges)) {
        g->note(tokenRecovered(Recovered::ThreadWedge), n);
        issue::fileIssueReportOffThread(Recovered::ThreadWedge);
    }
    if (const std::uint32_t n = moved(now.pluginFaults, last_.pluginFaults)) {
        g->note(tokenRecovered(Recovered::PluginFault), n);
        issue::fileIssueReportOffThread(Recovered::PluginFault);
    }
    if (const std::uint32_t n = moved(now.pluginQuarantines, last_.pluginQuarantines)) {
        g->note(tokenRecovered(Recovered::PluginQuarantine), n);
        issue::fileIssueReportOffThread(Recovered::PluginQuarantine);
    }
    if (const std::uint32_t n = moved(now.pluginWedges, last_.pluginWedges)) {
        g->note(tokenRecovered(Recovered::PluginWedge), n);
        issue::fileIssueReportOffThread(Recovered::PluginWedge);
    }
    if (const std::uint32_t n = moved(now.pluginOveruses, last_.pluginOveruses)) {
        g->note(tokenRecovered(Recovered::PluginOveruse), n);
        issue::fileIssueReportOffThread(Recovered::PluginOveruse);
    }
    last_ = now;
}

std::string withHealth(const std::string& recordJson, const std::string& encoded) {
    nlohmann::json j = nlohmann::json::parse(recordJson, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) { return recordJson; }
    j["health"] = sanitise(encoded);
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

}  // namespace cascade::core::health
