// Tests for core/telemetry.hpp.
//
// The point of most of these is NEGATIVE: proving that things which must
// never be transmitted are not in the payload. A privacy promise in a README
// is worth exactly as much as the test that holds the payload to it, so the
// serial-number stripping and the field inventory are asserted explicitly
// rather than left to inspection.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/breadcrumb.hpp"
#include "core/config.hpp"
#include "core/package_identity.hpp"
#include "core/sentinel.hpp"
#include "core/telemetry.hpp"
#include "test_check.hpp"

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>

// Must match every other TU in the program that includes httplib.h on
// non-Windows (plugin_repo.cpp, crash_upload.cpp, telemetry.cpp,
// web_server.cpp), or a client/server layout mismatch reproduces a SEGV
// inside ClientImpl::create_client_socket - see the comment in
// web_server.cpp for the ASan trace this was found from.
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif
#include <httplib.h>
#endif

using namespace cascade::core;

namespace {

// This machine's host name, so the OS-description test can assert that the
// name is absent rather than assuming the implementation left it out. uname()
// carries it in an adjacent field, which is exactly the kind of thing that
// gets picked up by a later edit without anyone noticing.
std::string hostNameForTest() {
    char buf[256] = {0};
#if defined(_WIN32)
    DWORD n = static_cast<DWORD>(sizeof(buf));
    if (::GetComputerNameA(buf, &n) == 0) { return std::string(); }
#else
    if (::gethostname(buf, sizeof(buf) - 1) != 0) { return std::string(); }
#endif
    return std::string(buf);
}

void testDeviceSerialIsStripped() {
    // THE ONE THAT MATTERS. This is the real argument string for the B200 on
    // the development machine, and it contains the serial twice - once on its
    // own and once embedded in the label.
    const std::string real =
        "driver=uhd, label=B200 EDR04ZDB2, name=, product=B200, "
        "serial=EDR04ZDB2, type=b200";
    const std::string got = sanitiseDevice(real);
    CHECK(got.find("EDR04ZDB2") == std::string::npos);
    CHECK(got.find("edr04zdb2") == std::string::npos);
    // ...while still saying which radio it is, which is the whole point.
    CHECK(got.find("uhd") != std::string::npos);
    CHECK(got.find("b200") != std::string::npos);

    // A driver inventing its own keys must not leak them: the allow list is
    // positive, so anything unrecognised is dropped rather than passed on.
    const std::string nosy =
        "driver=rtlsdr, serial=00000001, addr=192.168.1.40, "
        "uri=usb://1-2, hostname=steve-pc, product=RTL2838";
    const std::string s2 = sanitiseDevice(nosy);
    CHECK(s2.find("192.168.1.40") == std::string::npos);
    CHECK(s2.find("steve-pc") == std::string::npos);
    CHECK(s2.find("usb://") == std::string::npos);
    CHECK(s2.find("00000001") == std::string::npos);
    CHECK(s2.find("rtlsdr") != std::string::npos);

    CHECK(sanitiseDevice("").empty());
    CHECK(sanitiseDevice("garbage with no equals").empty());
}

// THE LEAK THIS CLOSES (2026-10-24): the usage reports of the 30 days before
// held eight rows whose model was a native radio's args - "serial=170204A600",
// "rtltcp=garage.lan:1234", "uri=ip:192.168.1.9" - because the label lookup
// fell back to the args when the row was not in the current list. Every string
// below is one of those real rows, or its shape.
void testNativeFallbackIsTheFamilyNeverTheArgs() {
    CHECK(nativeFamilyModel("rtlsdr") == "RTL-SDR");
    CHECK(nativeFamilyModel("rtltcp") == "rtl_tcp server (network)");
    CHECK(nativeFamilyModel("pluto") == "ADALM-Pluto (network)");
    CHECK(nativeFamilyModel("HackRF") == "HackRF");  // case does not matter
    CHECK(nativeFamilyModel("") == "other");
    CHECK(nativeFamilyModel("serial=170204A600") == "other");  // args are never a name
    for (const char* key : {"rtlsdr", "hackrf", "airspy", "airspyhf", "hydrasdr", "mirisdr",
                            "rx888", "sdrplay", "aor", "pluto", "rtltcp", "nonsense"}) {
        const std::string m = nativeFamilyModel(key);
        CHECK(!m.empty());
        CHECK(m.find_first_of("=:/\\@") == std::string::npos);
    }
}

void testScrubModelDropsEverySerialAndAddress() {
    // The real leaked rows: nothing of them may survive.
    CHECK(scrubModel("serial=170204A600") == "other");
    CHECK(scrubModel("serial=0000000001") == "other");
    CHECK(scrubModel("rtltcp=garage.lan:1234") == "other");
    CHECK(scrubModel("rtltcp=192.168.0.10:1234") == "other");
    CHECK(scrubModel("uri=ip:192.168.1.9") == "other");
    CHECK(scrubModel("index=0") == "other");
    CHECK(scrubModel("192.168.1.40") == "other");
    CHECK(scrubModel("RTL2838 user@host") == "RTL2838");
    // The models people actually send pass through unchanged.
    for (const char* ok : {"Blog V4", "RTL2838UHIDIR", "HackRF One", "NESDR SMArt v5", "uhd b200",
                           "SDRplay RSPdx-R2", "AIRSPY HF+", "ADALM-Pluto (network)",
                           "rtl_tcp server (network)", "Mirics MSi2500"}) {
        CHECK(scrubModel(ok) == ok);
    }
    // No radio stays no radio; it does not become "other".
    CHECK(scrubModel("").empty());
    CHECK(scrubModel("   ").empty());
}

void testReportScrubsTheModelWhateverFilledIt() {
    TelemetryReport r;
    r.installId = newInstallId();
    r.appVersion = "0.99.88";
    r.session.sdrModel = "rtltcp=garage.lan:1234";
    const nlohmann::json j = nlohmann::json::parse(r.toJson());
    CHECK(j["sdr"] == "other");
    CHECK(r.toJson().find("garage") == std::string::npos);
    r.session.sdrModel = "Blog V4";
    CHECK(nlohmann::json::parse(r.toJson())["sdr"] == "Blog V4");
}

void testInstallIdIsRandomAndValidated() {
    const std::string a = newInstallId();
    const std::string b = newInstallId();
    CHECK(validInstallId(a));
    CHECK(validInstallId(b));
    // Two ids in a row must differ; a constant would make every install look
    // like one user, and a counter would be guessable.
    CHECK(a != b);
    CHECK(a.size() == 32);

    CHECK(!validInstallId(""));
    CHECK(!validInstallId("short"));
    CHECK(!validInstallId(std::string(32, 'z')));       // not hex
    CHECK(!validInstallId(std::string(33, 'a')));       // too long
    CHECK(!validInstallId("steve@example.com"));        // hand-edited config
    CHECK(!validInstallId("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"));  // uppercase
}

void testPayloadContainsOnlyTheAgreedFields() {
    TelemetryReport r;
    r.installId = newInstallId();
    r.appVersion = "0.48.0";
    r.os = osDescription();
    r.arch = archDescription();
    r.launches = 12;
    r.crashes = 7;
    // How the unclean exits ended (0.99.69): four counts that add up.
    r.exits.died = 2;
    r.exits.killed = 3;
    r.exits.ended = 1;
    r.exits.unknown = 1;
    r.channel = "installer";
    r.updateChannel = "beta";
    r.firstRun = "2026-09-29";
    r.firstVersion = "0.99.46";
    r.session.seconds = 3600;
    r.session.modeSeconds["WFM"] = 3000;
    r.session.modeSeconds["RAW"] = 600;
    r.session.panels = {"map", "decoded"};
    r.session.plugins = {"ADS-B 1.0.0", "Aircraft Info 1.0.0"};
    r.session.sdrModel = sanitiseDevice("driver=uhd, product=B200, serial=EDR04ZDB2");
    // Only after a run that did not close properly (0.99.119); set here so the inventory below holds it.
    r.exitPhase = "shutdown-plugins";
    r.window = "new";            // a conditional field is still a field the inventory must name
    r.pluginMenus = "simple";

    const nlohmann::json j = nlohmann::json::parse(r.toJson());

    // THE FIELD INVENTORY. If someone adds a field to the payload, this fails
    // and they have to come and change the privacy notice too - which is
    // exactly the conversation that should happen.
    const std::set<std::string> allowed = {
        "id", "v", "os", "arch", "launches", "crashes", "exits_died", "exits_killed", "exits_ended",
        "exits_unknown", "stalls", "health", "ch", "uch", "first", "fv", "sessionSec", "sdr", "radios_max",
        "modes", "panels", "plugins", "exit_phase", "window", "plugin_menus"};
    std::set<std::string> actual;
    for (auto it = j.begin(); it != j.end(); ++it) { actual.insert(it.key()); }
    CHECK(actual == allowed);

    CHECK(j["v"] == "0.48.0");
    CHECK(j["launches"] == 12);
    CHECK(j["crashes"] == 7);
    // THE SPLIT RIDES BESIDE THE SUM, as bare numbers under their own names, and the
    // four add up to what a client that has only ever run this version would send.
    CHECK(j["exits_died"] == 2);
    CHECK(j["exits_killed"] == 3);
    CHECK(j["exits_ended"] == 1);
    CHECK(j["exits_unknown"] == 1);
    CHECK(j["exits_died"].is_number_unsigned() && j["exits_unknown"].is_number_unsigned());
    CHECK(j["exits_died"].get<std::uint64_t>() + j["exits_killed"].get<std::uint64_t>() +
              j["exits_ended"].get<std::uint64_t>() + j["exits_unknown"].get<std::uint64_t>() ==
          j["crashes"].get<std::uint64_t>());
    CHECK(j["ch"] == "installer");
    // THE UPDATE CHANNEL (field-early-warning): the Updates section's setting, `stable` or `beta`,
    // and nothing else - the Worker keeps it in its own column and the admin page splits crash
    // and health rates by it. Anything that is not one of the two words is sent empty, never
    // forwarded, so the member cannot carry text from the machine.
    CHECK(j["uch"] == "beta");
    for (const char* ok : {"stable", "beta"}) {
        TelemetryReport t = r;
        t.updateChannel = ok;
        CHECK(nlohmann::json::parse(t.toJson())["uch"] == ok);
    }
    for (const char* bad : {"", "Beta", "STABLE", "nightly", "beta ", "C:/Users/steve/x",
                            "stable; tuned to 145.500 MHz", "0.99.96"}) {
        TelemetryReport t = r;
        t.updateChannel = bad;
        const nlohmann::json tj = nlohmann::json::parse(t.toJson());
        CHECK(tj.contains("uch"));
        CHECK(tj["uch"] == "");
        CHECK(t.toJson().find("tuned") == std::string::npos);
    }
    CHECK(j["first"] == "2026-09-29");
    CHECK(j["fv"] == "0.99.46");
    CHECK(j["modes"]["WFM"] == 3000);
    CHECK(j["panels"].size() == 2);

    // And the serial has not crept back in through the whole-document route.
    CHECK(r.toJson().find("EDR04ZDB2") == std::string::npos);
}

// ---------------------------------------------------------------------------
// PRIVACY.md, held to the payload in BOTH directions.
//
// testPayloadContainsOnlyTheAgreedFields above compares the payload to a list
// that lives in this file, so a field added to the payload and to that list
// passed without PRIVACY.md ever being opened - and PRIVACY.md's own sentence
// ("a new field cannot be added without that test failing and this document
// being updated with it") was only half true. The crash upload, the feature
// request and the problem report each read the document; the usage record did
// not. This is the missing half.
//
// The document's table names fields in words ("Launch count"), not by their
// JSON key, so the mapping from key to row label is held HERE. That is what
// makes the comparison two-way: a payload key with no row fails, a row with no
// payload key fails, and a key added to this table but not to the document
// fails.
// ---------------------------------------------------------------------------
const std::map<std::string, std::string>& usageFieldLabels() {
    static const std::map<std::string, std::string> kLabels = {
        {"id", "Install identifier"},
        {"v", "Application version"},
        {"os", "Operating system"},
        {"arch", "Architecture"},
        {"ch", "How it was installed"},
        {"uch", "Update channel"},
        {"first", "First run"},
        {"fv", "First version"},
        {"launches", "Launch count"},
        {"crashes", "Crash count"},
        {"exits_died", "Unclean exits: died"},
        {"exits_killed", "Unclean exits: killed"},
        {"exits_ended", "Unclean exits: ended by the system"},
        {"exits_unknown", "Unclean exits: unknown"},
        {"exit_phase", "How far it had got"},
        {"stalls", "Display stalls"},
        {"health", "Failure counts"},
        {"sessionSec", "Session length"},
        {"sdr", "SDR model"},
        {"radios_max", "Most radios running at once"},
        {"modes", "Demodulators used"},
        {"panels", "Panels opened"},
        {"window", "Which window"},
        {"plugin_menus", "Plugin menus"},
        {"plugins", "Installed plugins"},
    };
    return kLabels;
}

// The first column of the usage report's table in PRIVACY.md - the rows between
// its heading and the next one (the "still running" beat has a table of its
// own, and is held by testBeatPayloadContainsOnlyTheAgreedFields).
std::set<std::string> documentedUsageRows(bool* found) {
    std::set<std::string> rows;
    std::ifstream in(std::filesystem::path(CASCADE_SOURCE_DIR) / "PRIVACY.md", std::ios::binary);
    const std::string doc((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string heading = "## What is sent when usage reporting is enabled";
    const std::size_t start = doc.find(heading);
    *found = start != std::string::npos;
    if (!*found) { return rows; }
    std::size_t end = doc.find("\n#", start + heading.size());
    if (end == std::string::npos) { end = doc.size(); }
    std::istringstream lines(doc.substr(start, end - start));
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("| ", 0) != 0) { continue; }
        const std::size_t bar = line.find(" |", 2);
        if (bar == std::string::npos) { continue; }
        const std::string cell = line.substr(2, bar - 2);
        if (cell == "Field") { continue; }   // the header row
        rows.insert(cell);
    }
    return rows;
}

void testPrivacyDocumentsEveryUsagePayloadField() {
    TelemetryReport r;
    r.installId = newInstallId();
    r.appVersion = "0.48.0";
    r.exitPhase = "shutdown-plugins";   // a conditional field is still a field the document must name
    // The conditional fields are SET here, so that a row missing from PRIVACY.md is seen: `window` went undocumented from
    // 0.99.109 because this report never carried it.
    r.window = "new";
    r.pluginMenus = "simple";
    const nlohmann::json j = nlohmann::json::parse(r.toJson());

    std::set<std::string> payloadKeys;
    for (auto it = j.begin(); it != j.end(); ++it) { payloadKeys.insert(it.key()); }
    std::set<std::string> mappedKeys, mappedLabels;
    for (const auto& kv : usageFieldLabels()) {
        mappedKeys.insert(kv.first);
        mappedLabels.insert(kv.second);
    }

    bool found = false;
    const std::set<std::string> documented = documentedUsageRows(&found);
    CHECK(found);

    // Payload -> document: every key the report sends has a row.
    for (const std::string& k : payloadKeys) {
        if (mappedKeys.count(k) == 0) {
            std::printf("FAIL the payload sends \"%s\" and this test has no PRIVACY.md row for it\n",
                        k.c_str());
        }
        CHECK(mappedKeys.count(k) == 1);
    }
    // Document -> payload: every row has a key the report really sends.
    for (const std::string& row : documented) {
        if (mappedLabels.count(row) == 0) {
            std::printf("FAIL PRIVACY.md documents \"%s\" and no payload field maps to it\n",
                        row.c_str());
        }
        CHECK(mappedLabels.count(row) == 1);
    }
    // And the two lists this test holds agree with the payload and the
    // document exactly, so an entry cannot linger after its field is gone.
    for (const std::string& k : mappedKeys) {
        if (payloadKeys.count(k) == 0) {
            std::printf("FAIL the table maps \"%s\" but the payload no longer sends it\n", k.c_str());
        }
        CHECK(payloadKeys.count(k) == 1);
    }
    for (const std::string& label : mappedLabels) {
        if (documented.count(label) == 0) {
            std::printf("FAIL PRIVACY.md has no row \"%s\"\n", label.c_str());
        }
        CHECK(documented.count(label) == 1);
    }
    CHECK(payloadKeys == mappedKeys);
    CHECK(documented == mappedLabels);
}

void testPluginNamesCannotBreakTheReport() {
    // Plugin names are third-party text. Invalid UTF-8 in one must not make
    // the report unserialisable - the same failure that took the browser
    // interface down when it was left to throw.
    TelemetryReport r;
    r.installId = newInstallId();
    r.appVersion = "0.48.0";
    r.session.plugins = {std::string("bad\xFF\xFE name 1.0.0")};
    const std::string out = r.toJson();
    CHECK(!out.empty());
    // Parses cleanly despite the rubbish going in.
    const nlohmann::json j = nlohmann::json::parse(out);
    CHECK(j["plugins"].size() == 1);
}

void testModeSecondsAccrueAcrossFrames() {
    // THE ONE THAT MATTERS FOR MODE SECONDS. Accrual is sampled once per
    // rendered frame, so every delta is a fraction of a second. Truncating
    // each delta on its own banks nothing at all, which is how "modes used"
    // arrived at the endpoint empty for a whole release while the session
    // seconds beside it were correct.
    SecondAccrual a;
    a.reset(1000.0);
    std::uint64_t banked = 0;
    for (int k = 1; k <= 60; ++k) { banked += a.advance(1000.0 + 0.0167 * k); }
    CHECK(banked == 1);  // 60 frames at 16.7 ms is one second of wall clock
    for (int k = 61; k <= 120; ++k) { banked += a.advance(1000.0 + 0.0167 * k); }
    CHECK(banked == 2);

    // A long step banks its whole seconds at once and carries the rest, so
    // the second call sees 0.75 s of credit it did not have to earn again.
    SecondAccrual b;
    b.reset(0.0);
    CHECK(b.advance(2.75) == 2);
    CHECK(b.advance(3.30) == 1);

    // Nothing is banked before a reset, and a clock that steps backwards
    // re-marks rather than producing a huge count from a negative delta.
    SecondAccrual c;
    CHECK(c.advance(5.0) == 0);
    SecondAccrual d;
    d.reset(10.0);
    CHECK(d.advance(4.0) == 0);
    CHECK(d.advance(5.5) == 1);
}

void testPanelsReachThePayload() {
    // "Panels opened" was empty in every report ever sent, because nothing
    // called the recorder. Whether the GUI calls it cannot be asserted from
    // here; what can is that a noted panel survives the trip into the
    // payload, in order and without being folded away.
    TelemetryReport r;
    r.installId = newInstallId();
    r.appVersion = "0.48.0";
    r.session.panels = {"map", "decoded", "scanner"};
    const nlohmann::json j = nlohmann::json::parse(r.toJson());
    const std::vector<std::string> got = j["panels"].get<std::vector<std::string>>();
    CHECK(got == std::vector<std::string>({"map", "decoded", "scanner"}));
}

void testOsAndArchSayNothingIdentifying() {
    const std::string os = osDescription();
    CHECK(!os.empty());
    // A version string, not a machine name, a path or a user name. The prefix
    // is the kernel/OS family the build targets; what the property really
    // asserts is on the three lines below, which hold on every platform.
#if defined(_WIN32)
    CHECK(os.rfind("Windows", 0) == 0 || os == "unknown");
#else
    // uname's sysname: "Linux", "Darwin", "FreeBSD"...
    CHECK(!os.empty() && (std::isalpha(static_cast<unsigned char>(os[0])) != 0));
#endif
    CHECK(os.find('@') == std::string::npos);
    // The host name is the identifying thing uname could leak (nodename), so
    // assert it is absent by name rather than trusting the field selection.
    CHECK(os.find(hostNameForTest()) == std::string::npos || hostNameForTest().empty());
    CHECK(os.size() < 40);
    const std::string arch = archDescription();
    CHECK(arch == "x64" || arch == "arm64" || arch == "x86" || arch == "unknown");
}

void testBeatPayloadContainsOnlyTheAgreedFields() {
    // THE FIELD INVENTORY FOR BEATS. A heartbeat exists to say "running right
    // now" and nothing else - if a session field ever creeps in, this fails
    // and the privacy notice has to change in the same edit.
    const std::string id = newInstallId();
    const std::string out = HeartbeatSender::beatJson(id, "0.65.0");
    const nlohmann::json j = nlohmann::json::parse(out);

    const std::set<std::string> allowed = {"id", "v", "beat"};
    std::set<std::string> actual;
    for (auto it = j.begin(); it != j.end(); ++it) { actual.insert(it.key()); }
    CHECK(actual == allowed);

    CHECK(j["id"] == id);
    CHECK(j["v"] == "0.65.0");
    CHECK(j["beat"] == 1);
}

void testBeatScheduleFiresImmediatelyThenAtInterval() {
    // The url is http:// on purpose: postJson refuses non-https before any
    // network I/O, so the schedule can be driven for real - threads and all -
    // without a request ever leaving the machine.
    HeartbeatSender h;
    h.configure("http://beat.invalid/", newInstallId(), "0.65.0", 300);

    // First beat is due immediately, so a session shorter than the interval
    // still counts as running.
    CHECK(h.due(1000.0));
    h.poll(1000.0);
    // ...and not again until the interval has passed.
    CHECK(!h.due(1000.5));
    CHECK(!h.due(1299.0));
    CHECK(h.due(1300.0));
    h.poll(1300.0);
    CHECK(!h.due(1301.0));

    // Re-arming resets the schedule: the first beat after configure() is
    // immediate again.
    h.configure("http://beat.invalid/", newInstallId(), "0.65.0", 300);
    CHECK(h.due(1301.0));
}

// DRIVE FIXES 4, item 1: a real user's copy (usage reporting on, a valid id, an https address) sends its "still running" beat on the FIRST poll after
// it is armed and then every five minutes by the clock, and the body is exactly the three approved fields. Mock clock, mock transport: nothing is sent.
// WHY THIS EXISTS: the end-to-end test pointed the application at a plain http loopback Worker and saw no beat in six minutes; the real transport
// (postJson) refuses every non-https address before any connection, so that run could not have shown one. The schedule itself was never broken.
void testBeatSendsOnTheApprovedScheduleWithAMockClock() {
    std::vector<std::pair<double, std::string>> sent;
    std::atomic<double> clock{0.0};
    auto waitForSend = [&](std::size_t n) {
        for (int i = 0; i < 400 && sent.size() < n; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    };
    std::mutex m;
    const std::string id = newInstallId();
    HeartbeatSender h;
    h.setTransportForTest([&](const std::string& url, const std::string& json) {
        std::lock_guard<std::mutex> lk(m);
        sent.emplace_back(clock, url + " " + json);
        return true;
    });
    h.configure("https://telemetry.example.invalid/", id, "0.99.109");   // the DEFAULT interval, as the engine arms it
    h.poll(0.0);                                                         // the first pass after start-up
    waitForSend(1);
    { std::lock_guard<std::mutex> lk(m); CHECK(sent.size() == 1); }
    // Between the beats nothing is sent (poll every "frame" for 299 s).
    for (double t = 1.0; t < 300.0; t += 1.0) { clock = t; h.poll(t); }
    { std::lock_guard<std::mutex> lk(m); CHECK(sent.size() == 1); }
    clock = 300.0;
    h.poll(300.0);                                                       // five minutes: the second beat
    waitForSend(2);
    { std::lock_guard<std::mutex> lk(m); CHECK(sent.size() == 2); }
    clock = 599.0; h.poll(599.0);
    clock = 600.0; h.poll(600.0);                                        // ten minutes: the third
    waitForSend(3);
    std::lock_guard<std::mutex> lk(m);
    CHECK(sent.size() == 3);
    for (const auto& s : sent) {
        const std::size_t sp = s.second.find(' ');
        CHECK(s.second.substr(0, sp) == "https://telemetry.example.invalid/");
        const nlohmann::json j = nlohmann::json::parse(s.second.substr(sp + 1));
        std::set<std::string> keys;
        for (auto it = j.begin(); it != j.end(); ++it) { keys.insert(it.key()); }
        CHECK((keys == std::set<std::string>{"id", "v", "beat"} || keys == std::set<std::string>{"id", "v", "beat", "synthetic"}));
        CHECK(j["id"] == id);
        CHECK(j["beat"] == 1);
    }
    // The first beat falls at the first pass (second 0) and the next at second 300, not later.
    CHECK(sent[0].first == 0.0);
    CHECK(sent[1].first == 300.0);
    CHECK(sent[2].first == 600.0);
}

// The same arming with usage reporting OFF (an empty id, what the opt-out leaves) sends nothing for an hour of passes.
void testBeatSendsNothingWhenReportingIsOff() {
    std::atomic<int> sent{0};
    HeartbeatSender h;
    h.setTransportForTest([&](const std::string&, const std::string&) { ++sent; return true; });
    h.configure("https://telemetry.example.invalid/", "", "0.99.109");
    for (double t = 0.0; t < 3600.0; t += 1.0) { h.poll(t); }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(sent.load() == 0);
}

// The real transport drops a beat to a plain http address (the end-to-end run's address) and to nothing else: this is the line that made that run
// show no beat. A beat is never sent in clear.
void testBeatToPlainHttpIsDroppedByTheRealTransport() {
    HeartbeatSender h;
    h.configure("http://127.0.0.1:9/", newInstallId(), "0.99.109");
    CHECK(h.due(0.0));
    h.poll(0.0);   // posts through postJson: refused before any connection (nothing listens at port 9 either)
    CHECK(!h.due(1.0));   // the schedule still advanced, as the header says
}

void testBeatRefusesToArmWithoutARealId() {
    // Opt-out clears the install id; configure() refusing anything that is
    // not exactly newInstallId()'s shape is what makes "off means off" hold
    // for beats. An unconfigured sender is never due and poll() is a no-op.
    HeartbeatSender h;
    h.configure("http://beat.invalid/", "", "0.65.0", 300);
    CHECK(!h.due(0.0));
    h.poll(0.0);
    CHECK(!h.due(1e9));

    HeartbeatSender h2;
    h2.configure("http://beat.invalid/", "not-an-id", "0.65.0", 300);
    CHECK(!h2.due(0.0));

    // And no url means nowhere to send, which also refuses to arm.
    HeartbeatSender h3;
    h3.configure("", newInstallId(), "0.65.0", 300);
    CHECK(!h3.due(0.0));
}

// The in-app privacy link must name the page the site serves and the store
// listing links to, over https, on the project's own domain. A relative path,
// a plain-http address or a workers.dev host would each pass a reviewer's eye
// and fail the moment the page moved or the transport was tampered with.
void testPrivacyPolicyUrlIsTheSitePageOverHttps() {
    const std::string url = cascade::core::kPrivacyPolicyUrl;
    CHECK(url == "https://foxsdr.com/privacy.html");
    CHECK(url.rfind("https://foxsdr.com/", 0) == 0);
    CHECK(url.find("workers.dev") == std::string::npos);
}

#if !defined(_WIN32)
namespace fs = std::filesystem;

// --- The POSIX transport: telemetryEndpoint() actually reads the seam ------
//
// Before this change the POSIX branch of telemetryEndpoint() did not exist:
// the override block was compiled only under _WIN32, so FOXSDR_TELEMETRY_URL
// was silently ignored here and every interactive run on Linux would have
// posted real usage to the live endpoint regardless of what the environment
// said - exactly the hazard installer/msix/README.md's black-hole recipe
// exists to prevent, and it never worked on this platform until now.
void testTelemetryEndpointOverridePosix() {
    ::unsetenv("FOXSDR_TELEMETRY_URL");
    CHECK(telemetryEndpoint() == "https://telemetry.foxsdr.com");

    ::setenv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9", 1);
    CHECK(telemetryEndpoint() == "http://127.0.0.1:9");
    ::unsetenv("FOXSDR_TELEMETRY_URL");
    CHECK(telemetryEndpoint() == "https://telemetry.foxsdr.com");
}

// --- The documented black hole: a plain http override never opens a socket -
//
// Unlike the crash uploader, telemetry's transport has no loopback exception
// (see the comment in telemetry.cpp): ANY non-https URL is refused before a
// socket is even created. That is what makes
// FOXSDR_TELEMETRY_URL=http://127.0.0.1:9 (installer/msix/README.md) a black
// hole - not that port 9 refuses the connection, but that the scheme check
// stops it before a connection is attempted at all. Bounded well under the
// 4 s connect timeout because no I/O happens; a looser bound would not
// distinguish "refused instantly" from "connected, then failed".
void testTelemetryHttpUrlNeverConnects() {
    const auto t0 = std::chrono::steady_clock::now();
    {
        TelemetryReporter r;
        r.send("http://127.0.0.1:9/", "{\"probe\":1}");
    }  // the destructor joins the send thread
    const double ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
    std::printf("telemetry http:// black hole: %.0f ms\n", ms);
    CHECK(ms < 500.0);
}

// --- A refused https connection fails closed, promptly ---------------------
//
// The complement to the test above: an https URL DOES attempt a real
// connection (proving the scheme check above is not simply refusing
// everything), and a refused port on loopback still returns well within the
// 4 s connect timeout rather than hanging or retrying.
void testTelemetryHttpsConnectionRefusedFailsFast() {
    int port = 0;
    {
        httplib::Server probe;
        port = probe.bind_to_any_port("127.0.0.1");
        // httplib::Server's destructor is `= default` and does not close the
        // listening socket - without this the port stays open and a client
        // connecting to it hangs until the READ timeout instead of being
        // refused, which very nearly hid this exact scenario in
        // test_crash_upload.cpp's own Refuse mode. See that file's comment.
        probe.stop();
    }
    CHECK(port > 0);

    const auto t0 = std::chrono::steady_clock::now();
    {
        TelemetryReporter r;
        r.send("https://127.0.0.1:" + std::to_string(port) + "/", "{\"probe\":1}");
    }
    const double ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
    std::printf("telemetry https connection-refused: %.0f ms\n", ms);
    CHECK(ms < 4500.0);
}

// A short-lived self-signed certificate, generated with the system openssl
// binary rather than hand-rolled OpenSSL API calls - this test needs one
// disposable keypair, not a library feature, and shelling out to the same
// tool a developer would use keeps the fixture readable.
struct TempSelfSignedCert {
    fs::path dir;
    fs::path certPath;
    fs::path keyPath;
    bool ok = false;

    TempSelfSignedCert() {
        dir = fs::temp_directory_path() /
              ("cascade-telemetry-cert-" + std::to_string(static_cast<long>(::getpid())));
        std::error_code ec;
        fs::create_directories(dir, ec);
        certPath = dir / "cert.pem";
        keyPath = dir / "key.pem";
        const std::string cmd = "openssl req -x509 -newkey rsa:2048 -nodes -keyout '" +
                                keyPath.string() + "' -out '" + certPath.string() +
                                "' -days 1 -subj /CN=127.0.0.1 >/dev/null 2>&1";
        ok = (std::system(cmd.c_str()) == 0) && fs::exists(certPath) && fs::exists(keyPath);
    }
    ~TempSelfSignedCert() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

// --- Certificate verification is actually ON, not merely documented as on -
//
// The real transport (TelemetryReporter -> postJson) must refuse a server
// presenting a certificate nobody signed, exactly as plugin_repo.cpp's
// catalogue client does. Proved two ways in one fixture: the REAL code path
// against a self-signed server never lets the request through, and a
// deliberately-weakened CONTROL client (verification off, built here in the
// test rather than in product code) reaches the same server fine - which is
// what proves the first result is about the certificate and not a harness
// that cannot connect to anything.
void testCertificateVerificationIsOnPosix() {
    TempSelfSignedCert cert;
    CHECK(cert.ok);
    if (!cert.ok) {
        std::printf("skipping certificate-verification test: no local openssl to mint a "
                    "test certificate\n");
        return;
    }

    httplib::SSLServer srv(cert.certPath.string().c_str(), cert.keyPath.string().c_str());
    CHECK(srv.is_valid());
    bool sawRequest = false;
    std::string sawBody;
    srv.Post("/", [&](const httplib::Request& req, httplib::Response& res) {
        sawRequest = true;
        sawBody = req.body;
        res.status = 204;
    });
    const int port = srv.bind_to_any_port("127.0.0.1");
    CHECK(port > 0);
    std::thread th([&] { srv.listen_after_bind(); });
    srv.wait_until_ready();

    // THE REAL PATH. Verification is on in production code, so the TLS
    // handshake against this self-signed certificate must fail and the
    // server's handler must never run.
    {
        TelemetryReporter r;
        r.send("https://127.0.0.1:" + std::to_string(port) + "/", "{\"probe\":1}");
    }
    CHECK(!sawRequest);
    CHECK(sawBody.empty());

    // THE CONTROL. Same server, same port, verification explicitly disabled -
    // proving the rejection above is the certificate check doing its job,
    // not a fixture that cannot reach its own server.
    httplib::SSLClient control("127.0.0.1", port);
    control.enable_server_certificate_verification(false);
    control.set_connection_timeout(4, 0);
    const httplib::Result res = control.Post("/", "{\"probe\":1}", "application/json");
    CHECK(res.operator bool());
    if (res) { CHECK(res->status == 204); }
    CHECK(sawRequest);
    CHECK(sawBody == "{\"probe\":1}");

    srv.stop();
    th.join();
}
#endif  // !_WIN32

// A private scratch folder per run: the PID keeps two concurrent ctest runs
// (parallel worktrees) from claiming each other's markers.
std::filesystem::path claimScratch(const char* tag) {
#if defined(_WIN32)
    const unsigned long pid = ::GetCurrentProcessId();
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    const std::filesystem::path d = std::filesystem::temp_directory_path() /
                                    ("foxsdr_claim_" + std::string(tag) + "_" + std::to_string(pid));
    std::error_code ec;
    std::filesystem::remove_all(d, ec);
    std::filesystem::create_directories(d);
    return d;
}

std::string u8(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

// THE BUG THIS GUARDS: the same pending report sent on every launch until a
// save replaced it - one install's report arrived fifteen times.
void testReportIsSentOncePerReport() {
    const std::filesystem::path d = claimScratch("once");
    const std::string a = "{\"id\":\"a\",\"sessionSec\":33693}";
    const std::string b = "{\"id\":\"a\",\"sessionSec\":3012}";

    CHECK(claimReportSend(u8(d), a));    // first launch: sends
    CHECK(!claimReportSend(u8(d), a));   // relaunch with the same report: does not
    CHECK(!claimReportSend(u8(d), a));   // nor the one after
    CHECK(std::filesystem::exists(d / reportSendMarkerName(a)));

    // A NEW report is its own claim, and it clears the old marker so the
    // folder never collects one file per session.
    CHECK(claimReportSend(u8(d), b));
    CHECK(std::filesystem::exists(d / reportSendMarkerName(b)));
    CHECK(!std::filesystem::exists(d / reportSendMarkerName(a)));
    CHECK(!claimReportSend(u8(d), b));

    // The name depends on the content, not merely its length.
    CHECK(reportSendMarkerName(a) != reportSendMarkerName(b));
    CHECK(reportSendMarkerName(a) == reportSendMarkerName(a));
    CHECK(reportSendMarkerName(a).rfind("telemetry-sent-", 0) == 0);

    std::error_code ec;
    std::filesystem::remove_all(d, ec);
}

// Copies started together all read the report before any of them writes, so
// clearing it would not help; the claim must let EXACTLY one of them win.
void testConcurrentClaimsLetExactlyOneSend() {
    const std::filesystem::path d = claimScratch("race");
    const std::string dir = u8(d);
    const std::string report = "{\"id\":\"race\",\"sessionSec\":42}";
    constexpr int kCopies = 16;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> winners{0};
    std::vector<std::thread> copies;
    for (int i = 0; i < kCopies; ++i) {
        copies.emplace_back([&]() {
            ++ready;
            while (!go.load()) { std::this_thread::yield(); }
            if (claimReportSend(dir, report)) { ++winners; }
        });
    }
    while (ready.load() < kCopies) { std::this_thread::yield(); }
    go.store(true);
    for (std::thread& t : copies) { t.join(); }
    CHECK(winners.load() == 1);

    std::error_code ec;
    std::filesystem::remove_all(d, ec);
}

// Anything that stops the claim from working at all must fall back to SENDING:
// a duplicate is recoverable on the dashboard, silence forever is not.
void testClaimFailsOpen() {
    const std::filesystem::path d = claimScratch("open");
    const std::filesystem::path missing = d / "no-such-folder";
    CHECK(claimReportSend(u8(missing), "{\"x\":1}"));
    CHECK(claimReportSend(u8(missing), "{\"x\":1}"));   // still no marker, still sends
    CHECK(!std::filesystem::exists(missing));
    CHECK(claimReportSend("", "{\"x\":1}"));

    std::error_code ec;
    std::filesystem::remove_all(d, ec);
}

// The config folder is under the user's profile, which is not ASCII for
// everybody: the path goes in as UTF-8 and must land in the right folder.
void testClaimHonoursANonAsciiFolder() {
    const std::filesystem::path d = claimScratch("utf8");
    const std::filesystem::path uni = d / std::filesystem::path(u8"Jørgen-été");
    std::filesystem::create_directories(uni);
    const std::string report = "{\"id\":\"utf8\"}";
    CHECK(claimReportSend(u8(uni), report));
    CHECK(std::filesystem::exists(uni / reportSendMarkerName(report)));
    CHECK(!claimReportSend(u8(uni), report));

    std::error_code ec;
    std::filesystem::remove_all(d, ec);
}

// WHERE IT CAME FROM, read from the running program. On Windows the only two
// downloads are the Store package and the installer; the Store case is the
// package identity the rest of the app already uses.
void testInstallChannelFollowsThePackage() {
#if defined(__ANDROID__)
    CHECK(installChannel() == "android");
#elif defined(_WIN32)
    clearPackageIdentityForTest();
    CHECK(installChannel() == "installer");
    PackageIdentity pkg;
    pkg.packaged = true;
    pkg.fullName = "FoxSDR_1.99.46.0_x64__8wekyb3d8bbwe";
    setPackageIdentityForTest(pkg);
    CHECK(installChannel() == "store");
    clearPackageIdentityForTest();
    CHECK(installChannel() == "installer");
#else
    ::unsetenv("APPIMAGE");
    CHECK(installChannel() == "tarball");
    ::setenv("APPIMAGE", "/home/x/FoxSDR.AppImage", 1);
    CHECK(installChannel() == "appimage");
    ::setenv("APPIMAGE", "", 1);
    CHECK(installChannel() == "tarball");
    ::unsetenv("APPIMAGE");
#endif
}

// A day, never a time - and only exactly a day or a version string is ever
// kept or sent.
void testFirstRunFieldsHaveOneShape() {
    const std::string today = utcDateToday();
    CHECK(today.size() == 10);
    CHECK(validFirstRunDate(today));
    CHECK(validFirstRunDate("2026-09-29"));
    CHECK(!validFirstRunDate(""));
    CHECK(!validFirstRunDate("2026-09-29T10:05:00Z"));   // a time is refused
    CHECK(!validFirstRunDate("2026-13-01"));
    CHECK(!validFirstRunDate("2026-00-10"));
    CHECK(!validFirstRunDate("2026-09-32"));
    CHECK(!validFirstRunDate("2025-12-31"));             // before the field existed
    CHECK(!validFirstRunDate("steve@x.com"));
    CHECK(validFirstVersion("0.99.46"));
    CHECK(validFirstVersion("0.98.1-android.4"));
    CHECK(validFirstVersion("0.57.0-nightly.20260819.b97092e"));
    CHECK(!validFirstVersion(""));
    CHECK(!validFirstVersion("Steven Fox"));              // a space: not a version
    CHECK(!validFirstVersion(std::string(49, '1')));
}

// The config keeps the fields across a save, and drops them when they are not
// exactly the right shape, or when there is no install id for them to belong to.
void testFirstRunFieldsSurviveASaveAndRefuseAnythingElse() {
    namespace fs = std::filesystem;
#if defined(_WIN32)
    const unsigned long pid = ::GetCurrentProcessId();
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    const fs::path tmp = fs::temp_directory_path() / ("foxsdr_firstrun_" + std::to_string(pid) + ".json");
    std::string werr, error;
    std::error_code ec;

    AppConfig good;
    good.telemetryEnabled = true;
    good.telemetryInstallId = std::string(32, 'a');
    good.telemetryFirstRun = "2026-09-29";
    good.telemetryFirstVersion = "0.99.46";
    CHECK(ConfigStore::writeFile(tmp.string(), ConfigStore::serialize(good), werr));
    AppConfig back;
    CHECK(ConfigStore::load(tmp.string(), back, error));
    CHECK(back.telemetryFirstRun == "2026-09-29");
    CHECK(back.telemetryFirstVersion == "0.99.46");

    AppConfig bad = good;
    bad.telemetryFirstRun = "2026-09-29 10:05:33";
    bad.telemetryFirstVersion = "my name is Steve";
    CHECK(ConfigStore::writeFile(tmp.string(), ConfigStore::serialize(bad), werr));
    AppConfig backBad;
    CHECK(ConfigStore::load(tmp.string(), backBad, error));
    CHECK(backBad.telemetryFirstRun.empty());
    CHECK(backBad.telemetryFirstVersion.empty());
    CHECK(backBad.telemetryInstallId == good.telemetryInstallId);   // the id itself is untouched

    AppConfig orphan = good;
    orphan.telemetryInstallId.clear();
    orphan.telemetryEnabled = false;
    CHECK(ConfigStore::writeFile(tmp.string(), ConfigStore::serialize(orphan), werr));
    AppConfig backOrphan;
    CHECK(ConfigStore::load(tmp.string(), backOrphan, error));
    CHECK(backOrphan.telemetryFirstRun.empty());
    CHECK(backOrphan.telemetryFirstVersion.empty());

    fs::remove(tmp, ec);
}

}  // namespace

// WHERE THE LAST SESSION HAD GOT TO (0.99.119): the words, what the record may carry, and the page that keeps them across an ending.
void testExitPhaseWordsAndTheRecord() {
    namespace bc = cascade::core::breadcrumb;
    // The words are the sentinel's own phase ids: one vocabulary for the report a watcher writes and the usage record.
    for (std::uint32_t p = 1; p <= bc::kLastPhase; ++p) {
        bc::Snapshot s;
        s.valid = true;
        s.phase = static_cast<bc::Phase>(p);
        s.beatMs = bc::nowMs();
        CHECK(exitPhaseWord(p, false) == std::string(sentinelPhaseLabel(s).id));
        CHECK(exitPhaseWord(p, true) == exitPhaseWord(p, false) + ".signal");
        CHECK(validExitPhaseWord(exitPhaseWord(p, false)) && validExitPhaseWord(exitPhaseWord(p, true)));
    }
    CHECK(exitPhaseWord(0, false).empty() && exitPhaseWord(bc::kLastPhase + 1, true).empty());
    TelemetryReport r;
    r.installId = newInstallId();
    CHECK(!nlohmann::json::parse(r.toJson()).contains("exit_phase"));   // nothing to say: not sent at all
    r.exitPhase = "shutdown-plugins";
    CHECK(nlohmann::json::parse(r.toJson())["exit_phase"] == "shutdown-plugins");
    for (const char* bad : {"Running", "running ", "crashed", ".signal", "unknown", "C:/Users/steve/x", "running; tuned to 145.500 MHz"}) {
        r.exitPhase = bad;
        CHECK(!nlohmann::json::parse(r.toJson()).contains("exit_phase"));
    }
}

void testExitPhaseIsKeptForTheNextStart() {
    namespace bc = cascade::core::breadcrumb;
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("foxsdr_exit_phase_" + newInstallId());
    std::filesystem::create_directories(dir);
    const std::string path = exitPhasePathIn(dir.string());
    CHECK(exitPhasePathIn("").empty());
    CHECK(readExitPhase(path, 1000).empty());                  // no file
    CHECK(keepExitPhase(path, 1000));
    CHECK(readExitPhase(path, 1000) == "starting");            // no breadcrumb block in this process
    for (std::uint32_t p = 1; p <= bc::kLastPhase; ++p) {
        bc::setPhase(static_cast<bc::Phase>(p));
        CHECK(readExitPhase(path, 1000) == exitPhaseWord(p, false));
    }
    bc::setPhase(bc::Phase::Running);
    bc::noteExit(bc::ExitHow::Signalled, 11);
    CHECK(readExitPhase(path, 1000) == "running.signal");
    bc::noteExit(bc::ExitHow::Exited, 0);                      // the last write is the truth, as the breadcrumb has it
    CHECK(readExitPhase(path, 1000) == "running");
    CHECK(readExitPhase(path, 999).empty());                   // another session's page says nothing about this one
    CHECK(readExitPhase(path, 0).empty());
    stopKeepingExitPhase();
    CHECK(readExitPhase(path, 1000).empty());
    bc::setPhase(bc::Phase::ShutdownBegun);                    // nothing is kept after it
    CHECK(readExitPhase(path, 1000).empty());
    { std::ofstream(path, std::ios::binary | std::ios::trunc) << "garbage"; }   // (a view is still mapped: a Windows run may refuse the truncation)
    CHECK(readExitPhase(path, 1000).empty());
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

int main() {
    testExitPhaseWordsAndTheRecord();
    testExitPhaseIsKeptForTheNextStart();
    testPrivacyPolicyUrlIsTheSitePageOverHttps();
    testDeviceSerialIsStripped();
    testNativeFallbackIsTheFamilyNeverTheArgs();
    testScrubModelDropsEverySerialAndAddress();
    testReportScrubsTheModelWhateverFilledIt();
    testInstallIdIsRandomAndValidated();
    testPayloadContainsOnlyTheAgreedFields();
    testPrivacyDocumentsEveryUsagePayloadField();
    testPluginNamesCannotBreakTheReport();
    testModeSecondsAccrueAcrossFrames();
    testPanelsReachThePayload();
    testOsAndArchSayNothingIdentifying();
    testBeatPayloadContainsOnlyTheAgreedFields();
    testBeatScheduleFiresImmediatelyThenAtInterval();
    testBeatRefusesToArmWithoutARealId();
    testBeatSendsOnTheApprovedScheduleWithAMockClock();
    testBeatSendsNothingWhenReportingIsOff();
    testBeatToPlainHttpIsDroppedByTheRealTransport();
    testReportIsSentOncePerReport();
    testConcurrentClaimsLetExactlyOneSend();
    testClaimFailsOpen();
    testClaimHonoursANonAsciiFolder();
    testInstallChannelFollowsThePackage();
    testFirstRunFieldsHaveOneShape();
    testFirstRunFieldsSurviveASaveAndRefuseAnythingElse();
#if !defined(_WIN32)
    testTelemetryEndpointOverridePosix();
    testTelemetryHttpUrlNeverConnects();
    testTelemetryHttpsConnectionRefusedFailsFast();
    testCertificateVerificationIsOnPosix();
#endif
    return testSummary("test_telemetry");
}
