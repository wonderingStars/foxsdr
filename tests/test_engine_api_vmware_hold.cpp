// test_engine_api_vmware_hold.cpp - A USB DEVICE VMWARE HOLDS, through the real engine and the C table (lane VM1, 0.99.120).
//
// THE FAULT (seen on one PC on 22 Nov and 9 Dec 2026): VMware's USB arbitration service claims a radio at plug-in; Windows lists "VMware USB Device"
// (0E0F:0001, problem 10) and nothing with the radio's own id, so no radio is listed and FoxSDR said only "the saved radio ... did not reopen ... No devices
// found". The engine's scan now reads the bus (here: a stand-in list, never the desk's) and publishes fact.source.vmwareHold, which both windows draw.
//
//   A  THE PLACEHOLDER AND THE SAVED RADIO MISSING: the sentence names the saved radio ("may be the one"), says what to do, and the log says it once for the scan;
//   B  THE PLACEHOLDER AND NO SAVED RADIO: the sentence names no radio (it "may be your radio");
//   C  NO PLACEHOLDER: no sentence, no log line;
//   D  THE PLACEHOLDER AND THE SAVED RADIO'S OWN KIND OF THING PRESENT: an I/Q file or a sound card kept is no radio: the sentence is the plain one;
//   E  A RE-SCAN AFTER IT GOES AWAY clears the sentence; a scan that finds it again says it again, once;
//   F  A WORKING PLACEHOLDER (a running virtual machine has the device on purpose) says nothing;
//   G  NOTHING IS SENT: no source file that builds a usage record, radio report, issue report, problem report or crash report mentions VMware or reads the notice;
//   H  A HOOKED SCAN WITH NO BUS STAND-IN READS NO BUS.
//
// No radio, no real bus, no VMware, no window.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "check.hpp"
#include "core/app_commands.hpp"
#include "core/diag_log.hpp"
#include "core/radio_setup.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_fake_radio.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"

namespace fs = std::filesystem;
namespace rs = cascade::core::radiosetup;

namespace cascade::gui {
// The engine's friend, as every test that reaches an engine member is.
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static std::vector<rs::UsbBusDevice>& bus() {
        static std::vector<rs::UsbBusDevice> b;
        return b;
    }
    static void install() {
        Engine::testHooks_.makeDevice = &engine_api_test::makeFakeRadio;
        Engine::testHooks_.nativeScan = &engine_api_test::fakeNativeScan;
        Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
        Engine::testHooks_.usbBus = [] { return bus(); };
    }
    static void noBusStandIn() { Engine::testHooks_.usbBus = nullptr; }
    static void remove() {
        Engine::testHooks_.makeDevice = nullptr;
        Engine::testHooks_.nativeScan = nullptr;
        Engine::testHooks_.soapyScan = nullptr;
        Engine::testHooks_.usbBus = nullptr;
    }
    // The saved radio did not open: what the engine remembers for the next start (kind and label), as a restore that failed leaves them.
    static void keep(Engine& e, const std::string& kind, const std::string& label) {
        e.rx().restoreKeep_.kind = kind;
        e.rx().restoreKeepLabel_ = label;
    }
    static void unkeep(Engine& e) {
        e.rx().restoreKeep_ = cascade::gui::RememberedSource{};
        e.rx().restoreKeepLabel_.clear();
    }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using Engine = cascade::engine::Engine;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";
constexpr std::uint64_t kLocalGrants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS;

const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

fs::path g_scratch;

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    ::SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

void isolate() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    g_scratch = fs::temp_directory_path() / ("foxsdr_engine_api_vmware_hold_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);
    const std::string s = g_scratch.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, s);
    }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CRASH_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_UPDATE_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_FAKE_USB_BUS", "");   // the stand-in the engine's hook replaces: never the variable's, never the desk's bus
}

std::string fact(testing::Session& s, const std::string& key) {
    char buf[4096];
    const int32_t n = api()->get_setting(s.raw(), ("fact." + key).c_str(), buf, sizeof(buf));
    return n >= 0 ? std::string(buf) : std::string();
}

template <class F>
bool passUntil(Engine& eng, F done, int timeoutMs = 8000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < end) {
        eng.controlPass();
        if (done()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

void passes(Engine& eng, int n) {
    for (int i = 0; i < n; ++i) { eng.controlPass(); }
}

testing::Outcome pumped(Engine& eng, testing::Session& s, const FoxCommand& c) {
    testing::Outcome o;
    FoxSubmitResult sr{};
    sr.structSize = sizeof(sr);
    const int32_t n = api()->submit(s.raw(), &c, 1, &sr);
    o.submitStatus = n < 0 ? n : sr.status;
    if (o.submitStatus != FOXAPI_OK) { return o; }
    for (int pass = 0; pass < 20 && !o.landed; ++pass) {
        eng.controlPass();
        FoxCommandResult r[16];
        for (auto& x : r) { x.structSize = sizeof(x); }
        const int32_t got = api()->poll_results(s.raw(), r, 16);
        for (int32_t i = 0; i < got; ++i) {
            if (r[i].ticket == sr.ticket) {
                o.landed = true;
                o.result = r[i];
            }
        }
    }
    return o;
}

struct Direct {
    Engine eng;
    Direct() {
        eng.configureApi(kHooks);
        eng.initialise();
        eng.controlPass();
    }
};

// How many lines of the diagnostics ring say it (the engine's own wording starts "source: a USB device is held by VMware").
int logged() {
    int n = 0;
    for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (l.find("a USB device is held by VMware") != std::string::npos) { ++n; }
    }
    return n;
}

rs::UsbBusDevice dev(std::uint16_t vid, std::uint16_t pid, int problem) {
    rs::UsbBusDevice d;
    d.vid = vid;
    d.pid = pid;
    d.problemCode = problem;
    return d;
}

// One scan, as the Refresh key makes it, and the engine's passes until it has landed in the table.
bool scan(Direct& d, testing::Session& s) {
    if (pumped(d.eng, s, testing::cmd(FOXAPI_OP_SCAN_DEVICES)).status() != FOXAPI_OK) { return false; }
    passes(d.eng, 4);
    return true;
}

void testTheSavedRadioMissingIsNamed() {
    std::printf("  A: the placeholder with the saved radio missing\n");
    Access::bus() = {dev(0x0e0f, 0x0001, 10)};
    Direct d;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    Access::keep(d.eng, "uhd", "uhd b200 (soapy)");
    const int before = logged();
    CHECK(scan(d, s));
    const std::string said = fact(s, "source.vmwareHold");
    CHECK(said.find("held by VMware") != std::string::npos);
    CHECK(said.find("your saved radio uhd b200 (soapy) may be the one") != std::string::npos);
    CHECK(said.find("Close VMware") != std::string::npos);
    CHECK(said.find("unplug the radio and plug it in again") != std::string::npos);
    CHECK_EQ(logged() - before, 1);   // once for the scan, in the log
    Access::unkeep(d.eng);
}

void testNoSavedRadioNamesNoRadio() {
    std::printf("  B: the placeholder and no saved radio\n");
    Access::bus() = {dev(0x0e0f, 0x0001, 10)};
    Direct d;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    CHECK(scan(d, s));
    const std::string said = fact(s, "source.vmwareHold");
    CHECK(said.find("held by VMware") != std::string::npos);
    CHECK(said.find("it may be your radio") != std::string::npos);
    CHECK(said.find("saved radio") == std::string::npos);   // no model is named, and no saved radio is claimed
}

void testNoPlaceholderSaysNothing() {
    std::printf("  C: no placeholder\n");
    Access::bus() = {dev(0x0bda, 0x2838, 0)};   // another device, working
    Direct d;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    Access::keep(d.eng, "uhd", "uhd b200 (soapy)");
    const int before = logged();
    CHECK(scan(d, s));
    CHECK_EQ(fact(s, "source.vmwareHold"), std::string());
    CHECK_EQ(logged() - before, 0);
    Access::unkeep(d.eng);
}

void testAKeptFileOrCardIsNoRadio() {
    std::printf("  D: a kept I/Q file or sound card is not a saved radio\n");
    Access::bus() = {dev(0x0e0f, 0x0001, 10)};
    Direct d;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    Access::keep(d.eng, "file", "capture.wav");
    CHECK(scan(d, s));
    std::string said = fact(s, "source.vmwareHold");
    CHECK(said.find("held by VMware") != std::string::npos);
    CHECK(said.find("capture.wav") == std::string::npos && said.find("saved radio") == std::string::npos);
    Access::keep(d.eng, "soundcard", "Sound card: Line in");
    CHECK(scan(d, s));
    said = fact(s, "source.vmwareHold");
    CHECK(said.find("Line in") == std::string::npos && said.find("saved radio") == std::string::npos);
    Access::unkeep(d.eng);
}

void testAReScanClearsIt() {
    std::printf("  E: a re-scan after it goes away clears the notice; coming back says it again, once\n");
    Access::bus() = {dev(0x0e0f, 0x0001, 10)};
    Direct d;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    const int before = logged();
    CHECK(scan(d, s));
    CHECK(!fact(s, "source.vmwareHold").empty());
    CHECK_EQ(logged() - before, 1);
    // the radio is plugged in again: its own id is on the bus, the placeholder is gone
    Access::bus() = {dev(0x0bda, 0x2838, 0)};
    CHECK(scan(d, s));
    CHECK_EQ(fact(s, "source.vmwareHold"), std::string());
    CHECK_EQ(logged() - before, 1);   // nothing new said
    // and again: held once more, one more line, not a line a pass
    Access::bus() = {dev(0x0e0f, 0x0001, 10)};
    CHECK(scan(d, s));
    CHECK(!fact(s, "source.vmwareHold").empty());
    passes(d.eng, 30);
    CHECK_EQ(logged() - before, 2);
}

void testAWorkingPlaceholderIsLeftAlone() {
    std::printf("  F: a placeholder that works (a running virtual machine has the device) says nothing\n");
    Access::bus() = {dev(0x0e0f, 0x0001, 0)};
    Direct d;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    const int before = logged();
    CHECK(scan(d, s));
    CHECK_EQ(fact(s, "source.vmwareHold"), std::string());
    CHECK_EQ(logged() - before, 0);
}

// G. THE NOTICE REACHES NOTHING THAT IS SENT. Every file that builds a usage record, a radio report, an issue report, a problem report or a crash report is read as text:
// none names VMware, the placeholder's id, the engine's hold or the fact. (The notice is a sentence for this machine's screen and log; a report that later learns to carry it
// must be the owner's decision, and this test is the place that says so.)
void testNothingThatIsSentReadsTheNotice() {
    std::printf("  G: no report or usage code reads the notice\n");
    const fs::path core = fs::path(__FILE__).parent_path().parent_path() / "src" / "core";
    int read = 0;
    for (const char* name : {"telemetry.cpp", "telemetry.hpp", "health_events.cpp", "health_events.hpp", "radio_report.cpp", "radio_report.hpp", "radio_reporter.cpp",
                             "radio_reporter.hpp", "radio_events.cpp", "issue_report.cpp", "problem_report.cpp", "diag_report.cpp", "crash_upload.cpp", "tester_usage.cpp",
                             "tester_usage_session.cpp", "tester_link.cpp"}) {
        std::ifstream in(core / name, std::ios::binary);
        if (!in) { continue; }
        ++read;
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (const char* needle : {"vmware", "vmwarehold", "0e0f", "vmwarehold_"}) {
            if (text.find(needle) != std::string::npos) { std::printf("    %s mentions %s\n", name, needle); }
            CHECK(text.find(needle) == std::string::npos);
        }
    }
    CHECK(read >= 10);   // the files were found: a scan that read nothing proves nothing
}

void testNoBusStandInReadsNoBus() {
    std::printf("  H: a hooked scan with no bus stand-in reads no bus at all\n");
    Access::noBusStandIn();
    // Even with the desk's environment variable asking for a synthetic bus: a hooked scan (nativeScan) never reads one.
    setEnv("FOXSDR_FAKE_USB_BUS", "0e0f:0001:10");
    Direct d;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    CHECK(scan(d, s));
    CHECK_EQ(fact(s, "source.vmwareHold"), std::string());
    setEnv("FOXSDR_FAKE_USB_BUS", "");
    Access::install();
}

}  // namespace

int main() {
    std::printf("test_engine_api_vmware_hold\n");
    isolate();
    Access::install();
    testTheSavedRadioMissingIsNamed();
    testNoSavedRadioNamesNoRadio();
    testNoPlaceholderSaysNothing();
    testAKeptFileOrCardIsNoRadio();
    testAReScanClearsIt();
    testAWorkingPlaceholderIsLeftAlone();
    testNothingThatIsSentReadsTheNotice();
    testNoBusStandInReadsNoBus();
    Access::remove();
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return check::finish("test_engine_api_vmware_hold");
}
