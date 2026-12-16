// Tests for core/radio_events.hpp: what a driver says about a radio after it opened (a refused setting, a radio that went away, a stalled stream, a vendor
// fault). Everything runs against a stand-in server and a temporary queue folder; no radio, no network, no window. Every message is also handed to the Worker's own
// validator (node, where it is found).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <chrono>
#include <vector>

#include <nlohmann/json.hpp>

#include "airspyhf_fake_usb.hpp"
#include "core/health_events.hpp"
#include "source/airspyhf_source.hpp"
#include "core/radio_events.hpp"
#include "core/radio_report.hpp"
#include "core/radio_reporter.hpp"
#include "core/sys_resume_watch.hpp"
#include "test_check.hpp"

using namespace cascade::core::radioreport;
using nlohmann::json;
namespace fs = std::filesystem;

#ifndef CASCADE_SOURCE_ROOT
#error "CASCADE_SOURCE_ROOT is defined by tests/CMakeLists.txt"
#endif
#ifndef CASCADE_NODE_PATH
#define CASCADE_NODE_PATH ""
#endif

namespace {

constexpr std::int64_t kT0 = 1794830400;
const char* const kInstallId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";

struct Server {
    std::mutex mu;
    std::vector<std::string> bodies;
    Transport transport() {
        return [this](const std::string&, const std::string& body) {
            std::lock_guard<std::mutex> lk(mu);
            bodies.push_back(body);
            return PostResult{true, 204, 0, ""};
        };
    }
    std::vector<json> all() {
        std::lock_guard<std::mutex> lk(mu);
        std::vector<json> out;
        for (const std::string& b : bodies) { out.push_back(json::parse(b)); }
        return out;
    }
    void clear() { std::lock_guard<std::mutex> lk(mu); bodies.clear(); }
};

struct Rig {
    fs::path dir;
    std::atomic<std::int64_t> clock{kT0};
    std::atomic<std::int64_t> steady{10000000};   // the reporter's steady clock (milliseconds): the sleep and replug facts are measured on it
    Server server;
    explicit Rig(const char* tag) {
        dir = fs::temp_directory_path() / (std::string("rre-") + tag + "-" + randomHex(8));
        fs::create_directories(dir);
    }
    ~Rig() { global().shutdown(); std::error_code ec; fs::remove_all(dir, ec); }
    void start(bool usage = true, bool live = true, const char* version = "0.99.109") {
        Reporter::Options o;
        o.dir = (dir / "radio-reports").string();
        o.endpoint = "http://127.0.0.1:9/";
        o.nowEpoch = [this]() { return clock.load(); };
        o.steadyMs = [this]() { return steady.load(); };
        o.transport = server.transport();
        o.liveSend = live;
        if (usage) { o.identity.installId = kInstallId; }
        o.identity.version = version;
        o.identity.os = "Windows 10.0.22631";
        o.identity.arch = "x64";
        o.identity.launches = 3;
        global().configure(o);
    }
    void passMs(std::int64_t ms) { steady.fetch_add(ms); clock.fetch_add(ms / 1000); }
    void usage(bool on) {   // the Usage reporting switch, as the engine's consent click moves it
        Identity id = global().identity();
        id.installId = on ? kInstallId : "";
        global().setIdentity(id);
    }
    std::vector<json> flush() {
        server.clear();
        global().runBatchNow();
        return server.all();
    }
};

std::vector<json> ofKind(const std::vector<json>& all, const char* kind) {
    std::vector<json> out;
    for (const json& m : all) { if (m.value("kind", std::string()) == kind) { out.push_back(m); } }
    return out;
}

// cmd.exe (std::system on Windows) strips ONE outer pair of quotes from a line that starts with a quote; sh reads that pair as a single word and finds no
// such program. So the outer pair is Windows's alone.
static std::string systemLine(const std::string& inner) {
#if defined(_WIN32)
    return "\"" + inner + "\"";
#else
    return inner;
#endif
}

int validateWithWorker(const std::vector<json>& msgs) {
    // FOXSDR_DUMP_APP_MESSAGES=<file>: every message handed to the Worker's validator is also appended to that file, one JSON message a line. The website's
    // repository keeps the result as testdata/app-messages.jsonl and holds its own validators to it (must-fix lane E: what the application sends is what the site takes).
    if (const char* dump = std::getenv("FOXSDR_DUMP_APP_MESSAGES"); dump != nullptr && *dump != '\0') {
        std::ofstream df(dump, std::ios::binary | std::ios::app);
        for (const json& m : msgs) { df << m.dump(-1, ' ', false, json::error_handler_t::replace) << "\n"; }
    }
    const std::string node = CASCADE_NODE_PATH;
    if (node.empty() || msgs.empty()) { return -1; }
    const fs::path d = fs::temp_directory_path() / ("rre-validate-" + randomHex(8));
    fs::create_directories(d);
    const fs::path in = d / "in.jsonl";
    const fs::path out = d / "out.txt";
    {
        std::ofstream f(in, std::ios::binary);
        for (const json& m : msgs) { f << m.dump(-1, ' ', false, json::error_handler_t::replace) << "\n"; }
    }
    const std::string script = std::string(CASCADE_SOURCE_ROOT) + "/tests/radio_reports_validate.mjs";
    const std::string cmd = systemLine("\"" + node + "\" \"" + script + "\" \"" + in.string() + "\" > \"" + out.string() + "\"");
    const int rc = std::system(cmd.c_str());
    std::ifstream r(out);
    std::string line;
    int refused = 0;
    std::size_t n = 0;
    while (std::getline(r, line)) {
        ++n;
        if (line.rfind("OK ", 0) != 0) { ++refused; std::printf("WORKER VERDICT: %s\n", line.c_str()); }
    }
    std::error_code ec;
    fs::remove_all(d, ec);
    if (rc != 0 || n != msgs.size()) { std::printf("validator run failed: rc=%d lines=%zu messages=%zu\n", rc, n, msgs.size()); return 1000; }
    return refused;
}

using cascade::core::sys::PowerEvent;

void power(PowerEvent e) { global().notePowerEvent(e); }

// What a device scan files for a radio it listed (Engine::radioReportsScanLanded) and what the first-run check files for one with no usable driver (noteFound).
void listed(const RadioIdentity& rid, const char* binding = "usable") {
    Event ev;
    ev.kind = "radio_found";
    ev.radio = rid;
    ev.word = binding;
    ev.set("binding", binding).set("source", "scan");
    global().event(ev);
}

// A close the ENGINE files (Engine::journalCloseEvent), with its cause.
void engineClose(const RadioIdentity& rid, const char* cause, long long openSec) {
    Event ev;
    ev.kind = "radio_close";
    ev.radio = rid;
    ev.word = cause;
    ev.set("cause", cause).set("openSec", openSec);
    global().event(ev);
}

RadioIdentity radioNo(int n) { return identify("rtlsdr", "serial=E1" + std::to_string(100000 + n)); }

// How many queued MESSAGES' files the folder holds (state.json, the day's counters, is not one).
int messageFiles(const fs::path& dir) {
    int n = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("journal-", 0) == 0 || name.rfind("fail-", 0) == 0) { ++n; }
    }
    return n;
}

// The one close of a flush (an empty object when there is not exactly one).
json oneClose(const std::vector<json>& all) {
    const std::vector<json> c = ofKind(all, "radio_close");
    CHECK(c.size() == 1);
    return c.size() == 1 ? c[0] : json{{"body", json::object()}};
}

long long sleptOf(const json& m) { return m["body"].value("sleptSec", -1LL); }

const RadioIdentity kHf = identify("airspyhf", "serial=HF0001A2");
const RadioIdentity kRtl = identify("rtlsdr", "serial=00000001");
int g_source1 = 0;
int g_source2 = 0;
int g_source3 = 0;

}  // namespace

int main() {
    std::printf("test_radio_events\n");
    std::vector<json> everything;

    // ---- the word lists ---------------------------------------------------------------------------------------------------------------------------
    CHECK(std::string(controlWord(Control::Frequency)) == "frequency");
    CHECK(std::string(controlWord(Control::AutoGain)) == "gain");
    CHECK(std::string(controlWord(Control::BiasTee)) == "bias");
    CHECK(std::string(controlRefusedWord(Control::Frequency)) == "frequency");   // must-fix lane E, issue 9: the contract now has `frequency` and `other` (was: empty)
    CHECK(std::string(controlRefusedWord(Control::Other)) == "other");
    CHECK(std::string(controlRefusedWord(Control::Antenna)) == "antenna");
    // must-fix lane E, issues 15 and 16: the report's class says a USB transfer and an RTL-SDR tuner fault apart; the health token's class does not change
    namespace hl = cascade::core::health;
    CHECK(std::string(hl::radioReportClassWord("rtlsdr", "the radio stopped answering while it was being opened: a bulk read failed (Windows error 31)")) == "transfer");
    CHECK(std::string(hl::radioReportClassWord("rtlsdr", "WinUsb_ResetPipe failed (Windows error 31)")) == "transfer");
    CHECK(std::string(hl::radioReportClassWord("rtlsdr", "the tuner would not initialise: its PLL did not lock")) == "tuner");
    CHECK(std::string(hl::radioReportClassWord("rtlsdr", "the demodulator's I2C repeater would not open")) == "tuner");
    CHECK(std::string(hl::radioReportClassWord("airspyhf", "the radio stopped answering while restoring the crystal trim: a control transfer failed (Windows error 31)")) == "control");
    CHECK(std::string(hl::radioReportClassWord("rtlsdr", "the radio is in use by another program")) == "busy");   // every other class is the health class
    CHECK(std::string(hl::radioReportClassWord("rtlsdr", "nothing at that address")) == hl::radioReasonWord(hl::classifyRadioOpen("rtlsdr", "nothing at that address")));
    CHECK(hl::classifyRadioOpen("rtlsdr", "a bulk read failed (Windows error 31)") == hl::RadioReason::Control);   // the usage record's token is still `control`
    CHECK(hl::classifyRadioOpen("rtlsdr", "the tuner would not initialise") == hl::RadioReason::Control);
    CHECK(closeCauseFor(false, "the radio was unplugged") == "unplugged");
    CHECK(closeCauseFor(true, "Device removed while reading samples") == "unplugged");
    CHECK(closeCauseFor(true, "a control transfer failed (Windows error 31)") == "fault");
    CHECK(closeCauseFor(false, "a control transfer failed") .empty());
    CHECK(closeCauseFor(true, "the driver threw an exception") == "error");

    // ---- a refused setting ------------------------------------------------------------------------------------------------------------------------
    {
        Rig t("refuse");
        t.start();
        registerSource(&g_source1, kHf);
        noteControlRefused(&g_source1, "airspyhf", Control::Gain, "the radio would not take 40 dB at 145.500 MHz");
        noteControlRefused(&g_source1, "airspyhf", Control::Frequency, "the radio would not tune there");
        noteControlRefused(&g_source1, "airspyhf", Control::Ppm, "a value outside the radio's range", /*userRange=*/true);
        {
            ControlWhyScope why("auto");
            noteControlRefused(&g_source1, "airspyhf", Control::Antenna, "no such antenna");
        }
        const std::vector<json> msgs = ofKind(t.flush(), "radio_settings");
        CHECK(msgs.size() == 4);
        if (msgs.size() == 4) {
            for (const json& m : msgs) {
                CHECK(m["radioKey"] == kHf.key);
                CHECK(m["body"]["serial"] == "HF0001A2");
                CHECK(m["body"]["driver"] == "airspyhf");
            }
            CHECK(msgs[0]["body"]["why"] == "user");                          // no scope on this thread: a person's command
            CHECK(msgs[0]["body"]["refused"] == "gain");
            const std::string reason0 = msgs[0]["body"]["reason"];
            CHECK(reason0.rfind("refused: gain", 0) == 0);
            CHECK(reason0.find("145") == std::string::npos);                  // a frequency in the driver's sentence never leaves
            CHECK(msgs[1]["body"]["refused"] == "frequency");                  // the frequency has a contract word now (issue 9; it was absent)
            CHECK(msgs[1]["body"]["refusedClass"] == "radio" && msgs[0]["body"]["refusedClass"] == "radio");   // issue 10: the radio refused it
            CHECK(msgs[2]["body"]["refusedClass"] == "range");                    // ...and a value typed out of range is told apart by a field, not only a prefix
            CHECK(std::string(msgs[1]["body"]["reason"]).rfind("refused: frequency", 0) == 0);
            CHECK(msgs[2]["body"]["refused"] == "ppm");
            CHECK(std::string(msgs[2]["body"]["reason"]).rfind("out of range: ppm", 0) == 0);   // told apart from a fault of the radio
            CHECK(msgs[3]["body"]["why"] == "auto");
        }
        for (const json& m : msgs) { everything.push_back(m); }
        forgetRadio(kHf.key);
    }

    // ---- A3: a rate the radio took, changed live, is a radio_settings event with the landed rate and no refusal ------------------------------------------
    {
        Rig t("rateapplied");
        t.start();
        registerSource(&g_source1, kHf);
        noteRateApplied(&g_source1, "airspyhf", 384000.0);
        {
            ControlWhyScope why("auto");
            noteRateApplied(&g_source1, "airspyhf", 768000.0);
        }
        noteRateApplied(&g_source1, "airspyhf", 0.0);   // nothing to say
        const std::vector<json> msgs = ofKind(t.flush(), "radio_settings");
        CHECK(msgs.size() == 2);
        if (msgs.size() == 2) {
            CHECK(msgs[0]["body"]["why"] == "user" && msgs[0]["body"]["sampleRateSps"] == 384000);
            CHECK(msgs[1]["body"]["why"] == "auto" && msgs[1]["body"]["sampleRateSps"] == 768000);
            for (const json& m : msgs) { CHECK(!m["body"].contains("refused") && m["radioKey"] == kHf.key); }
        }
        for (const json& m : msgs) { everything.push_back(m); }
        forgetRadio(kHf.key);
    }

    // ---- a radio that went away -------------------------------------------------------------------------------------------------------------------
    {
        Rig t("dead");
        t.start();
        registerSource(&g_source1, kRtl);
        noteDeviceFault(&g_source1, "rtlsdr", "reading samples", "the device was unplugged (serial 00000001)");
        CHECK(takeCloseReported(kRtl.key));      // the engine will not say the same ending twice
        CHECK(!takeCloseReported(kRtl.key));     // and only once
        const std::vector<json> closes = ofKind(t.flush(), "radio_close");
        CHECK(closes.size() == 1);
        if (closes.size() == 1) {
            CHECK(closes[0]["body"]["cause"] == "unplugged");
            CHECK(closes[0]["body"].contains("openSec"));
            const std::string reason = closes[0]["body"]["reason"];
            CHECK(reason.find("00000001") == std::string::npos);   // the serial is its own field, never in the text
            CHECK(closes[0]["body"]["serial"] == "00000001");
        }
        for (const json& m : closes) { everything.push_back(m); }
        // a driver that gives up with no word of the radio being gone: a fault; an exception: an error
        t.start();
        noteDeviceFault(&g_source1, "rtlsdr", "restoring the crystal trim", "a control transfer failed (Windows error 31)");
        // a dead device fails every later transfer too and the driver says so every time: the first cause is the ending, said ONCE for this open
        noteDeviceFault(&g_source1, "rtlsdr", "reading samples", "the device was unplugged");
        CHECK(takeCloseReported(kRtl.key));          // the engine's close of the same ending
        noteDeviceFault(&g_source1, "rtlsdr", "starting the stream", "the driver threw an exception");   // a new ending (the radio was opened again)
        const std::vector<json> more = ofKind(t.flush(), "radio_close");
        CHECK(more.size() == 2);
        if (more.size() == 2) {
            CHECK(more[0]["body"]["cause"] == "fault");
            CHECK(more[1]["body"]["cause"] == "error");
        }
        for (const json& m : more) { everything.push_back(m); }
        forgetRadio(kRtl.key);
    }

    // ---- stream trouble ---------------------------------------------------------------------------------------------------------------------------
    {
        Rig t("stream");
        t.start();
        registerSource(&g_source2, kHf);
        StreamTrouble tr;
        tr.windowSec = 60.2;
        tr.samples = 60ull * 768000ull;
        tr.errors = 3;
        tr.overflows = 5;
        tr.longestGapMs = 1800;
        noteStreamTrouble(&g_source2, "airspyhf", tr);
        noteStreamTrouble(&g_source2, "airspyhf", tr);   // a second window right after: trouble is not coarsened into the routine minute
        const std::vector<json> msgs = ofKind(t.flush(), "radio_stream");
        CHECK(msgs.size() == 2);
        if (!msgs.empty()) {
            CHECK(msgs[0]["body"]["usbErrors"] == 3);
            CHECK(msgs[0]["body"]["stalls"] == 1);
            CHECK(msgs[0]["body"]["drops"] == 5);
            CHECK(msgs[0]["body"]["windowSec"] == 60);
            CHECK(msgs[0]["body"]["samplesPerSec"] == 768000);
        }
        for (const json& m : msgs) { everything.push_back(m); }
        forgetRadio(kHf.key);
    }

    // ---- a vendor fault, a service fault ----------------------------------------------------------------------------------------------------------
    {
        Rig t("vendor");
        t.start();
        registerSource(&g_source1, kRtl);
        noteVendorCallFault(&g_source1, "rtlsdr", "vendorcall", "the vendor library threw while setting the gain", /*absorbed=*/true);
        noteVendorCallFault(&g_source1, "rtlsdr", "pllretry", "the tuner would not lock", /*absorbed=*/false);
        noteServiceFault("rtlsdr", "servicerestart", "the service restarted", /*absorbed=*/true);
        const std::vector<json> msgs = ofKind(t.flush(), "radio_recovery");
        CHECK(msgs.size() == 3);
        if (msgs.size() == 3) {
            CHECK(msgs[0]["body"]["phase"] == "ok");
            CHECK(msgs[0]["body"]["what"] == "vendorcall");
            CHECK(msgs[0]["body"]["reasonClass"] == "vendor");
            CHECK(msgs[1]["body"]["phase"] == "gave-up");
            CHECK(msgs[2]["body"]["what"] == "servicerestart");
            CHECK(msgs[2]["radioKey"] == kRtl.key);   // the one open radio of that driver
        }
        for (const json& m : msgs) { everything.push_back(m); }
        forgetRadio(kRtl.key);
        // no radio of that driver open: no phantom radio is made up, and the state is a session_fault with NO radio key (issue 12; it used to be dropped)
        noteServiceFault("rtlsdr", "servicestate", "the service is not running", false);
        const std::vector<json> flushed = t.flush();
        CHECK(ofKind(flushed, "radio_recovery").empty());   // no phantom radio is made up for the service
        const std::vector<json> sf = ofKind(flushed, "session_fault");
        CHECK(sf.size() == 1);
        if (sf.size() == 1) {
            CHECK(sf[0]["radioKey"] == "");
            CHECK(sf[0]["body"]["service"] == "rtlsdr" && sf[0]["body"]["phase"] == "gave-up");
            CHECK(sf[0]["body"]["reasonClass"] == "driver");
            CHECK(!sf[0]["body"].contains("serial") && !sf[0]["body"].contains("model"));
        }
        for (const json& m : sf) { everything.push_back(m); }
        // a repeat inside ten seconds is folded, not sent twice
        noteServiceFault("rtlsdr", "servicestate", "the service is not running", false);
        CHECK(ofKind(t.flush(), "session_fault").empty());
    }
    // ---- the RTL-SDR's re-open that worked and then gave up inside ten seconds: BOTH are told (fix/rtlsdr-reopen, decision F7) ----------------------------------
    {
        Rig t("usbreopen-phases");
        t.start();
        registerSource(&g_source1, kRtl);
        noteVendorCallFault(&g_source1, "rtlsdr", "usbreopen", "the radio stopped answering and was reopened; samples flowed again after 800 ms", /*absorbed=*/true);
        noteVendorCallFault(&g_source1, "rtlsdr", "usbreopen", "the radio keeps dropping off USB: it was reopened 2 times and stopped answering again", /*absorbed=*/false);
        // the same phase repeated inside ten seconds is still folded
        noteVendorCallFault(&g_source1, "rtlsdr", "usbreopen", "the radio keeps dropping off USB: it was reopened 2 times and stopped answering again", /*absorbed=*/false);
        const std::vector<json> msgs = ofKind(t.flush(), "radio_recovery");
        CHECK(msgs.size() == 2);
        if (msgs.size() == 2) {
            CHECK(msgs[0]["body"]["phase"] == "ok");
            CHECK(msgs[0]["body"]["what"] == "usbreopen");
            CHECK(msgs[1]["body"]["phase"] == "gave-up");
            CHECK(msgs[1]["body"]["what"] == "usbreopen");
        }
        for (const json& m : msgs) { everything.push_back(m); }
        forgetRadio(kRtl.key);
    }
    // ---- the RTL-SDR's PLL that did not lock: degraded, said as the tuner's, and not urgent -----------------------------------------------------------------
    {
        Rig t("pll");
        t.start();
        registerSource(&g_source1, kRtl);
        noteVendorCallFault(&g_source1, "rtlsdr", "pllunlocked", "the tuner's PLL did not lock at the requested frequency", /*absorbed=*/false);
        const std::vector<json> msgs = ofKind(t.flush(), "radio_recovery");
        CHECK(msgs.size() == 1);
        if (msgs.size() == 1) {
            CHECK(msgs[0]["body"]["phase"] == "degraded");   // issue 11: it was sent as gave-up although the radio keeps streaming
            CHECK(msgs[0]["body"]["what"] == "pllunlocked");
            CHECK(msgs[0]["body"]["reasonClass"] == "tuner");
        }
        for (const json& m : msgs) { everything.push_back(m); }
        forgetRadio(kRtl.key);
    }

    // ---- a radio that is still OPENING: what its driver says is held and said about the right radio once the engine announces it ------------------------
    {
        Rig t("unknown");
        t.start();
        noteControlRefused(&g_source2, "airspyhf", Control::Ppm, "the receiver refused to take back its stored crystal trim", false, "open");
        CHECK(ofKind(t.flush(), "radio_settings").empty());   // not yet: no radio is known to be this one
        registerSource(&g_source2, kHf);                       // the open succeeded: the engine says which radio it was
        const std::vector<json> msgs = ofKind(t.flush(), "radio_settings");
        CHECK(msgs.size() == 1);
        if (msgs.size() == 1) {
            CHECK(msgs[0]["radioKey"] == kHf.key);
            CHECK(msgs[0]["body"]["why"] == "open");
            CHECK(msgs[0]["body"]["refused"] == "ppm");
        }
        for (const json& m : msgs) { everything.push_back(m); }
        // an open that never succeeds says nothing more: the failure of an open is the radio_fail
        noteControlRefused(&g_source3, "airspyhf", Control::Rate, "x");
        // a caller with no source object at all (a service) means the one open radio of that driver, and nobody when none is open
        const std::uint64_t before = unattributedCount();
        noteVendorCallFault(nullptr, "airspyhf", "vendorcall", "a vendor call threw", true);
        CHECK(ofKind(t.flush(), "radio_recovery").size() == 1);
        forgetRadio(kHf.key);
        noteVendorCallFault(nullptr, "airspyhf", "vendorcall", "a vendor call threw", true);
        CHECK(ofKind(t.flush(), "radio_recovery").empty());
        CHECK(unattributedCount() == before + 1);
    }

    // ---- folding: a slider dragged against a refusal is one event and a count, never silence and never a flood ----------------------------------------------
    {
        Rig t("fold");
        t.start();
        registerSource(&g_source1, kRtl);
        for (int i = 0; i < 6; ++i) { noteControlRefused(&g_source1, "rtlsdr", Control::Gain, "the tuner refused that gain"); }
        const std::vector<json> msgs = ofKind(t.flush(), "radio_settings");
        CHECK(msgs.size() == 1);   // the first went; five were folded
        // after the window the next one that goes out says how many were folded
        std::this_thread::sleep_for(std::chrono::milliseconds(5100));
        noteControlRefused(&g_source1, "rtlsdr", Control::Gain, "the tuner refused that gain");
        const std::vector<json> later = ofKind(t.flush(), "radio_settings");
        CHECK(later.size() == 1);
        if (later.size() == 1) { CHECK(later[0]["body"].value("dropped", 0) == 5); }   // the five folded ones are said, as the radio's own dropped count
        for (const json& m : later) { everything.push_back(m); }
        CHECK(lostCount() == 0);
        forgetRadio(kRtl.key);
    }

    // ---- Usage reporting off: a journal event has no anonymous form, so nothing is queued or sent ----------------------------------------------------
    {
        Rig t("usageoff");
        t.start(/*usage=*/false);
        registerSource(&g_source1, kRtl);
        noteControlRefused(&g_source1, "rtlsdr", Control::Gain, "nope");
        noteDeviceFault(&g_source1, "rtlsdr", "reading samples", "the device was unplugged");
        CHECK(t.flush().empty());
        forgetRadio(kRtl.key);
    }

    // ---- the build switch: a build with the live send off queues the events and posts none --------------------------------------------------------------
    {
        Rig t("switch");
        t.start(/*usage=*/true, /*live=*/false);
        registerSource(&g_source1, kRtl);
        noteControlRefused(&g_source1, "rtlsdr", Control::BiasTee, "the radio would not switch its bias tee");
        CHECK(t.flush().empty());
        CHECK(readQueueFiles((t.dir / "radio-reports").string()).size() >= 1);   // queued
        forgetRadio(kRtl.key);
    }

    // ---- NEVER SENT: every helper handed hostile text (a frequency in four forms, a path, the radio's serial, an account, a host, an address) -------------------
    {
        Rig t("never");
        t.start();
        const RadioIdentity hf = identify("airspyhf", "serial=SN9900AA", "Airspy HF+ (serial SN9900AA)");
        registerSource(&g_source1, hf);
        const char* const hostile = "failed at 433.920 MHz / 433920000 Hz / 433,920 kHz for serial SN9900AA in C:\\Users\\alice\\SecretFolder\\zz_secret_capture.iq via 192.168.7.77 (mynas.lan)";   // (a computer name or a callsign in free text cannot be told from a word: no driver is ever handed one)
        noteControlRefused(&g_source1, "airspyhf", Control::Frequency, hostile, true);
        noteControlRefused(&g_source1, "airspyhf", Control::Gain, hostile);
        noteDeviceFault(&g_source1, "airspyhf", hostile, hostile);
        noteVendorCallFault(&g_source1, "airspyhf", "vendorcall", hostile, false);
        noteStreamTrouble(&g_source1, "airspyhf", StreamTrouble{60.0, 1000, 2, 0, 0, 1500});
        const std::vector<json> msgs = t.flush();
        CHECK(msgs.size() >= 5);
        std::string all;
        for (const json& m : msgs) { all += m.dump(); }
        std::string lowered = all;
        for (char& c : lowered) { if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); } }
        for (const char* needle : {"433.920", "433920000", "433,920", "secretfolder", "zz_secret_capture", "alice", "192.168.7.77", "mynas.lan", "g4zzz", "c:\\users"}) {
            const bool leaked = lowered.find(needle) != std::string::npos;
            if (leaked) { std::printf("LEAK: %s\n", needle); }
            CHECK(!leaked);
        }
        // the serial is allowed in its own field and the radio key, nowhere else
        for (const json& m : msgs) {
            std::string text = m.dump();
            for (const char* pat : {"\"serial\":\"SN9900AA\"", ":SN9900AA\""}) {
                std::size_t at;
                while ((at = text.find(pat)) != std::string::npos) { text.erase(at, std::string(pat).size()); }
            }
            CHECK(text.find("SN9900AA") == std::string::npos);
        }
        for (const json& m : msgs) { everything.push_back(m); }
        forgetRadio(hf.key);
    }

    // =============================================================================================================================================
    // SLEEP AND REPLUG (the owner, 2026-11-27: "Yes, add them"): whether the PC slept, and whether the radio came back
    // =============================================================================================================================================
    {
        std::printf("  the sleep record: the last suspend, and the first resume after it\n");
        cascade::core::sys::SleepRecord r;
        CHECK(r.sleptSecFor(0, 100000) == -1);                          // nothing has happened
        r.onEvent(PowerEvent::ResumeAutomatic, 5000);
        CHECK(r.sleptSecFor(0, 100000) == -1);                          // a resume with no suspend is no sleep
        r.onEvent(PowerEvent::Suspend, 20000);
        CHECK(r.sleptSecFor(10000, 20500) == 0);                        // asleep, no resume heard yet
        r.onEvent(PowerEvent::ResumeAutomatic, 50000);
        r.onEvent(PowerEvent::ResumeSuspend, 90000);                    // a person touched the machine later: the wake was at 50 s
        CHECK(r.sleptSecFor(10000, 99999) == 49);
        r.onEvent(PowerEvent::Other, 99999);
        CHECK(r.sleptSecFor(10000, 100000) == 50);
        CHECK(r.sleptSecFor(80000, 80500) == -1);                       // opened 60 s after the suspend: not while open, not in the 60 s before the close
        CHECK(r.sleptSecFor(79999, 80000) == 30);                       // exactly 60 s before the close counts
        r.clear();
        CHECK(r.sleptSecFor(0, 100000) == -1);

        // the watcher tells its second listener of every event as it arrives
        std::vector<PowerEvent> heard;
        cascade::core::sys::ResumeWatcher w(cascade::core::sys::ResumeGateConfig{}, [] {});
        w.setObserver([&heard](PowerEvent e) { heard.push_back(e); });
        w.inject(PowerEvent::Suspend);
        w.inject(PowerEvent::ResumeAutomatic);
        CHECK(heard.size() == 2 && heard[0] == PowerEvent::Suspend && heard[1] == PowerEvent::ResumeAutomatic);
    }
    {
        std::printf("  a close after a sleep while the radio was open carries sleptSec: the seconds since the wake\n");
        Rig t("slept");
        t.start();
        const RadioIdentity a = radioNo(1);
        registerSource(&g_source1, a);
        t.passMs(100000);
        power(PowerEvent::Suspend);
        t.passMs(3600000);
        power(PowerEvent::ResumeAutomatic);
        t.passMs(7000);
        power(PowerEvent::ResumeSuspend);
        t.passMs(2000);
        noteDeviceFault(&g_source1, "rtlsdr", "reading samples", "the device was unplugged");
        const json m = oneClose(t.flush());
        CHECK(sleptOf(m) == 9);
        CHECK(m["body"].value("openSec", -1LL) == 3709);   // the radio's open is timed on the same clock
        everything.push_back(m);
        forgetRadio(a.key);
    }
    {
        std::printf("  a close with no sleep has no sleptSec; a sleep more than 60 s before the open does not count; one just before it does\n");
        Rig t("nosleep");
        t.start();
        const RadioIdentity a = radioNo(2), b = radioNo(3), c = radioNo(4);
        registerSource(&g_source1, a);
        t.passMs(30000);
        noteDeviceFault(&g_source1, "rtlsdr", "reading samples", "the device was unplugged");
        json m = oneClose(t.flush());
        CHECK(!m["body"].contains("sleptSec"));
        forgetRadio(a.key);

        power(PowerEvent::Suspend);
        t.passMs(31000);
        power(PowerEvent::ResumeAutomatic);
        t.passMs(30000);                       // the suspend is 61 s before this open
        registerSource(&g_source2, b);
        t.passMs(500);
        noteDeviceFault(&g_source2, "rtlsdr", "reading samples", "the device was unplugged");
        m = oneClose(t.flush());
        CHECK(!m["body"].contains("sleptSec"));
        forgetRadio(b.key);

        power(PowerEvent::Suspend);
        t.passMs(10000);
        power(PowerEvent::ResumeAutomatic);
        t.passMs(20000);                       // the suspend is 30 s before this open, 40 s before the close
        registerSource(&g_source3, c);
        t.passMs(10000);
        noteDeviceFault(&g_source3, "rtlsdr", "reading samples", "the device was unplugged");
        m = oneClose(t.flush());
        CHECK(sleptOf(m) == 30);
        everything.push_back(m);
        forgetRadio(c.key);
    }
    {
        std::printf("  sleptSec rides on died, unplugged, fault, error and other, never on user, quit or switch-radio; it is 0 to 86400; the sweeper's close too\n");
        Rig t("sleptcauses");
        t.start();
        power(PowerEvent::Suspend);
        t.passMs(5000);
        power(PowerEvent::ResumeAutomatic);
        t.passMs(4000);
        int n = 10;
        for (const char* clean : {"user", "quit", "switch-radio"}) {
            engineClose(radioNo(++n), clean, 100);
            const json m = oneClose(t.flush());
            CHECK(!m["body"].contains("sleptSec"));
        }
        for (const char* unclean : {"died", "unplugged", "fault", "error", "other"}) {
            engineClose(radioNo(++n), unclean, 100);
            const json m = oneClose(t.flush());
            CHECK(sleptOf(m) == 4);
            everything.push_back(m);
        }
        noteSideRadioStopped("hackrf", "serial=E1SWEEP1", "sweeping", "the device was unplugged");   // openSec 0: only the 60 s before the close can count
        CHECK(sleptOf(oneClose(t.flush())) == 4);
        t.passMs(57000);
        noteSideRadioStopped("hackrf", "serial=E1SWEEP2", "sweeping", "the device was unplugged");   // the suspend is now 66 s back
        CHECK(!oneClose(t.flush())["body"].contains("sleptSec"));
        power(PowerEvent::Suspend);
        power(PowerEvent::ResumeAutomatic);
        t.passMs(200000000);                    // a wake more than a day before the close of a radio open all along
        engineClose(radioNo(++n), "died", 300000);
        const json m = oneClose(t.flush());
        CHECK(sleptOf(m) == 86400);
        everything.push_back(m);
    }
    {
        std::printf("  the same radio listed again within 120 s of a close that was not a clean one: ONE radio_back with backSec and the cause\n");
        Rig t("back");
        t.start();
        const RadioIdentity a = radioNo(30), other = radioNo(31);
        registerSource(&g_source1, a);
        listed(a);                              // listed before the close: not a return
        noteDeviceFault(&g_source1, "rtlsdr", "reading samples", "the device was unplugged");
        t.passMs(2000);
        listed(other);                          // a different radio gives nothing
        CHECK(ofKind(t.flush(), "radio_back").empty());
        t.passMs(3400);
        listed(a);
        listed(a);                              // two re-finds give one event
        t.passMs(1000);
        listed(a);
        const std::vector<json> backs = ofKind(t.flush(), "radio_back");
        CHECK(backs.size() == 1);
        if (backs.size() == 1) {
            CHECK(backs[0]["radioKey"] == a.key);
            CHECK(backs[0]["body"]["backSec"] == 5);
            CHECK(backs[0]["body"]["cause"] == "unplugged");
            CHECK(backs[0]["body"]["serial"] == a.serial && backs[0]["body"]["driver"] == "rtlsdr" && backs[0]["body"]["model"] == a.model);
            CHECK(!backs[0]["body"].contains("sleptSec"));
            everything.push_back(backs[0]);
        }
        forgetRadio(a.key);
    }
    {
        std::printf("  120 s is inside, 121 s is not; a user stop, a switch and a quit give nothing; a listing that says the radio is NOT on the bus is not a sighting\n");
        Rig t("backedge");
        t.start();
        const RadioIdentity in = radioNo(40), late = radioNo(41);
        engineClose(in, "died", 10);
        t.passMs(120000);
        listed(in);
        std::vector<json> backs = ofKind(t.flush(), "radio_back");
        CHECK(backs.size() == 1 && backs[0]["body"]["backSec"] == 120 && backs[0]["body"]["cause"] == "died");
        engineClose(late, "died", 10);
        t.passMs(121000);
        listed(late);
        listed(late);
        CHECK(ofKind(t.flush(), "radio_back").empty());
        int n = 50;
        for (const char* clean : {"user", "switch-radio", "quit"}) {
            const RadioIdentity c = radioNo(++n);
            engineClose(c, clean, 10);
            t.passMs(5000);
            listed(c);
            CHECK(ofKind(t.flush(), "radio_back").empty());
        }
        const RadioIdentity gone = radioNo(60);
        engineClose(gone, "fault", 10);
        t.passMs(1000);
        for (const char* absent : {"no-device", "not-visible", "not-checked"}) { listed(gone, absent); }
        CHECK(ofKind(t.flush(), "radio_back").empty());
        t.passMs(1000);
        listed(gone, "wrong-driver");          // on the bus, with a driver FoxSDR cannot use: it came back
        backs = ofKind(t.flush(), "radio_back");
        CHECK(backs.size() == 1 && backs[0]["body"]["backSec"] == 2 && backs[0]["body"]["cause"] == "fault");
        // a sighting that files no radio_found of its own (the same radio listed by a second route in one scan)
        const RadioIdentity quiet = radioNo(61);
        engineClose(quiet, "error", 10);
        t.passMs(3000);
        global().noteRadioSeen(quiet.key);
        global().noteRadioSeen(quiet.key);
        backs = ofKind(t.flush(), "radio_back");
        CHECK(backs.size() == 1 && backs[0]["body"]["backSec"] == 3 && backs[0]["radioKey"] == quiet.key);
        for (const json& m : backs) { everything.push_back(m); }
        // a second ending before the radio was listed: the later one is what it came back from
        const RadioIdentity twice = radioNo(62);
        engineClose(twice, "fault", 10);
        t.passMs(100000);
        engineClose(twice, "unplugged", 5);
        t.passMs(7000);
        listed(twice);
        backs = ofKind(t.flush(), "radio_back");
        CHECK(backs.size() == 1 && backs[0]["body"]["backSec"] == 7 && backs[0]["body"]["cause"] == "unplugged");
    }
    {
        std::printf("  Usage reporting OFF sends neither fact; nothing from an OFF period, or from before it, is said after the switch goes ON again\n");
        Rig t("factsoff");
        t.start(/*usage=*/false);
        const RadioIdentity a = radioNo(70);
        registerSource(&g_source1, a);
        power(PowerEvent::Suspend);
        t.passMs(1000);
        power(PowerEvent::ResumeAutomatic);
        noteDeviceFault(&g_source1, "rtlsdr", "reading samples", "the device was unplugged");
        listed(a);
        CHECK(t.flush().empty());
        CHECK(messageFiles(t.dir / "radio-reports") == 0);
        // the close happened while OFF: switched ON, the radio's return says nothing about it
        t.usage(true);
        t.passMs(2000);
        listed(a);
        std::vector<json> after = t.flush();
        CHECK(ofKind(after, "radio_back").empty());
        // the sleep happened while OFF: a close of the ON period (a radio open across it) does not say it
        engineClose(a, "died", 600);
        CHECK(!oneClose(t.flush())["body"].contains("sleptSec"));
        // ON: a sleep and a pending return, then OFF and ON again: both are forgotten
        power(PowerEvent::Suspend);
        power(PowerEvent::ResumeAutomatic);
        engineClose(a, "fault", 600);
        (void)t.flush();
        t.usage(false);
        CHECK(t.flush().empty());
        t.usage(true);
        listed(a);
        CHECK(ofKind(t.flush(), "radio_back").empty());
        engineClose(a, "died", 600);
        CHECK(!oneClose(t.flush())["body"].contains("sleptSec"));
        // after OFF and ON again the sleep is recorded again: a new one is said
        power(PowerEvent::Suspend);
        power(PowerEvent::ResumeAutomatic);
        engineClose(a, "died", 600);
        CHECK(sleptOf(oneClose(t.flush())) == 0);
        // and a sleep heard while OFF, between two ON periods, is not recorded
        t.usage(false);
        power(PowerEvent::Suspend);
        power(PowerEvent::ResumeAutomatic);
        t.usage(true);
        engineClose(a, "died", 600);
        CHECK(!oneClose(t.flush())["body"].contains("sleptSec"));
        forgetRadio(a.key);
    }

    // =============================================================================================================================================
    // WHERE AN OUT-OF-RANGE SETTING CAME FROM (`from`): a coarse word, never a value
    // =============================================================================================================================================
    {
        std::printf("  the from words, on a refusal of class range only; the outermost scope wins; held with a refusal said while the radio was opening\n");
        CHECK(std::string(settingFromWord(SettingFrom::Unsaid)).empty());
        const std::pair<SettingFrom, const char*> words[] = {{SettingFrom::Typed, "typed"},       {SettingFrom::BandList, "band-list"},
                                                            {SettingFrom::Scanner, "scanner"},   {SettingFrom::Bookmark, "bookmark"},
                                                            {SettingFrom::PluginPreset, "plugin-preset"}, {SettingFrom::Restore, "restore"}};
        Rig t("from");
        t.start();
        int n = 80;
        for (const auto& w : words) {
            CHECK(std::string(settingFromWord(w.first)) == w.second);
            const RadioIdentity r = radioNo(++n);
            registerSource(&g_source1, r);
            {
                SettingFromScope from(w.first);
                CHECK(currentSettingFrom() == w.first);
                noteControlRefused(&g_source1, "rtlsdr", Control::Frequency, "outside the range this radio can do", /*userRange=*/true);
                noteControlRefused(&g_source1, "rtlsdr", Control::Gain, "the tuner refused that gain");   // the radio's own refusal says nothing about where a value came from
            }
            CHECK(currentSettingFrom() == SettingFrom::Unsaid);
            const std::vector<json> msgs = ofKind(t.flush(), "radio_settings");
            CHECK(msgs.size() == 2);
            if (msgs.size() == 2) {
                CHECK(msgs[0]["body"].value("from", std::string()) == w.second);
                CHECK(msgs[0]["body"]["refusedClass"] == "range");
                CHECK(!msgs[1]["body"].contains("from"));
                for (const char* value : {"sampleRateSps", "bandwidth", "gainDb", "ppm", "band"}) { CHECK(!msgs[0]["body"].contains(value)); }   // NO values
                everything.push_back(msgs[0]);
            }
            forgetRadio(r.key);
        }
        const RadioIdentity plain = radioNo(90);
        registerSource(&g_source1, plain);
        noteControlRefused(&g_source1, "rtlsdr", Control::Frequency, "outside the range this radio can do", true);   // no scope: no field
        std::vector<json> msgs = ofKind(t.flush(), "radio_settings");
        CHECK(msgs.size() == 1 && !msgs[0]["body"].contains("from"));
        {
            SettingFromScope nothing(SettingFrom::Unsaid);
            SettingFromScope outer(SettingFrom::Scanner);
            SettingFromScope inner(SettingFrom::Bookmark);
            noteControlRefused(&g_source1, "rtlsdr", Control::Rate, "outside the range this radio can do", true);
            {
                SettingFromScope still(SettingFrom::Unsaid);
                CHECK(currentSettingFrom() == SettingFrom::Scanner);
            }
        }
        CHECK(currentSettingFrom() == SettingFrom::Unsaid);
        msgs = ofKind(t.flush(), "radio_settings");
        CHECK(msgs.size() == 1 && msgs[0]["body"].value("from", std::string()) == "scanner");
        forgetRadio(plain.key);
        // said while the radio was still opening (no radio registered): held, and the word with it
        {
            SettingFromScope from(SettingFrom::Restore);
            noteControlRefused(&g_source2, "rtlsdr", Control::Frequency, "outside the range this radio can do", true);
        }
        const RadioIdentity opening = radioNo(91);
        registerSource(&g_source2, opening);
        msgs = ofKind(t.flush(), "radio_settings");
        CHECK(msgs.size() == 1 && msgs[0]["body"].value("from", std::string()) == "restore" && msgs[0]["radioKey"] == opening.key);
        forgetRadio(opening.key);
        // Usage reporting OFF sends nothing of it
        t.usage(false);
        registerSource(&g_source3, radioNo(92));
        {
            SettingFromScope from(SettingFrom::Typed);
            noteControlRefused(&g_source3, "rtlsdr", Control::Frequency, "outside the range this radio can do", true);
        }
        CHECK(t.flush().empty());
        CHECK(messageFiles(t.dir / "radio-reports") == 0);
        forgetRadio(radioNo(92).key);
    }

    // ---- an Airspy HF+ that will not take back its stored settings (0.99.122, row 29) ------------------------------------------------------------------------
    // The real driver on a stand-in receiver that refuses the two optional writes at open (requests 17 and 18) and opens anyway. The note is said ONCE for a radio and
    // program version: not at the next open, not the next day, not in the next run. The 5.1 s waits put each open outside the refusal folding, so that only the
    // once rule can be what keeps a repeat quiet.
    {
        std::printf("  an Airspy HF+'s harmless refusal at open is said once for a radio and program version\n");
        Rig t("hfonce");
        const RadioIdentity other = identify("airspyhf", "serial=HF0002B7");
        const auto openNotes = [&](const RadioIdentity& who) {
            cascade::source::AirspyHfSource src;
            cascade::usb::UsbDeviceInfo info;
            info.vid = 0x03EB;
            info.pid = 0x800C;
            info.path = "\\\\?\\usb#vid_03eb&pid_800c#fake#{a5dcbf10}";
            info.serial = "AIRSPYHF SN:123456789ABCDEF0";
            auto fake = std::make_unique<cascade::test::FakeAirspyHfUsb>();
            fake->failingRequests = {17, 18};
            auto holder = std::make_shared<std::unique_ptr<cascade::usb::UsbDevice>>(std::move(fake));
            src.setTransportForTest({info}, [holder](const std::string&, std::string&) { return std::move(*holder); });
            t.server.clear();
            CHECK(src.open(""));
            registerSource(&src, who);
            std::vector<json> notes = ofKind(t.flush(), "radio_settings");
            for (const json& m : notes) { everything.push_back(m); }
            src.closeDevice();
            forgetRadio(who.key);
            return notes;
        };
        const auto apart = [] { std::this_thread::sleep_for(std::chrono::milliseconds(5100)); };

        t.start();
        const std::vector<json> first = openNotes(kHf);
        CHECK(first.size() == 2);   // the crystal trim and the front-end options
        if (first.size() == 2) {
            CHECK(first[0]["body"]["refused"] == "ppm" && first[0]["body"]["why"] == "open");
            CHECK(first[1]["body"]["refused"] == "other" && first[1]["body"]["why"] == "open");
        }
        apart();
        CHECK(openNotes(kHf).empty());                          // the same radio opened again
        t.clock += 2 * 86400;
        apart();
        CHECK(openNotes(kHf).empty());                          // two days on: the day's bound starting again does not bring it back
        apart();
        CHECK(openNotes(other).size() == 2);                    // another radio is its own once
        global().shutdown();
        t.start();                                              // the next run of the same version, the same queue folder
        apart();
        CHECK(openNotes(kHf).empty());
        // A refusal that is not this note is still said every time, the same control included.
        registerSource(&g_source1, kHf);
        t.server.clear();
        noteControlRefused(&g_source1, "airspyhf", Control::Ppm, "the receiver refused that crystal correction");
        CHECK(ofKind(t.flush(), "radio_settings").size() == 1);
        forgetRadio(kHf.key);
        t.usage(false);
        t.usage(true);                                          // OFF forgets what was said, as it forgets the rest
        apart();
        CHECK(openNotes(kHf).size() == 2);
        global().shutdown();
        t.start(true, true, "0.99.110");                        // a new program version says it once more
        apart();
        CHECK(openNotes(kHf).size() == 2);
    }

    // ---- the two windows mark what only they know ------------------------------------------------------------------------------------------------------------
    // The engine cannot tell a typed figure from a drag: both are SET_FREQUENCY. The window that took the figure says so in ival[1]. Source text, because these are the windows' own handlers.
    {
        std::printf("  both windows mark a typed frequency, a band picked from the list of bands and a bookmark's name clicked on the picture\n");
        auto source = [](const char* rel) {
            std::ifstream f(std::string(CASCADE_SOURCE_ROOT) + "/" + rel, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        };
        auto has = [](const std::string& text, const char* needle) {
            const bool found = text.find(needle) != std::string::npos;
            if (!found) { std::printf("    missing: %s\n", needle); }
            return found;
        };
        const std::string slintMain = source("src/slint/main.cpp");
        CHECK(has(slintMain, "if (from != 0) { c.ival[1] = from; }"));                                            // the one sender carries the word
        CHECK(has(slintMain, "parseTypedFrequencyHz(clipGet(), hz)) { setFrequency(hz, FOXAPP_TUNE_FROM_TYPED); }"));   // a pasted figure
        CHECK(has(slintMain, "&ambiguousComma)) { setFrequency(hz, FOXAPP_TUNE_FROM_TYPED); }"));                  // the counter's editor
        CHECK(has(slintMain, "setFrequency(hz, FOXAPP_TUNE_FROM_TYPED); }});"));                                    // the command palette's "Tune to"
        CHECK(has(slintMain, "setFrequency(rv.fig.bookmarkHz[static_cast<std::size_t>(i)], FOXAPP_TUNE_FROM_BOOKMARK);"));
        const std::string bands = source("src/slint/lanes2_publish.cpp");
        CHECK(has(bands, "c.i1 = FOXAPP_TUNE_FROM_BAND_LIST;"));
        const std::string classic = source("src/gui/app_window.cpp");
        CHECK(has(classic, "typedTune.ival[1] = FOXAPP_TUNE_FROM_TYPED;"));
    }

    // ---- the Worker's own validator over every message made above ---------------------------------------------------------------------------------------
    {
        const int refused = validateWithWorker(everything);
        if (refused >= 0) {
            CHECK(refused == 0);
        } else {
            std::printf("SKIP: node not found, the Worker's validator was not run\n");
        }
    }

    return testSummary("test_radio_events");
}
