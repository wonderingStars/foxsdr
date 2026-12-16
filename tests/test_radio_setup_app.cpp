/*
 * THE RADIO SETUP PAGE, IN THE REAL APPLICATION (2026-10-06). The decision
 * table is pinned in tests/test_radio_setup.cpp; this runs cascade itself,
 * given a synthetic machine by FOXSDR_FAKE_RADIO_SETUP (so it needs no radio,
 * and a radio on the desk cannot change the answer), and checks from the UI
 * census and the diagnostic log it wrote:
 *
 *   rtl-dvbt       an RTL-SDR on the television driver: the page opens by
 *                  itself, shows the wrong-driver finding, its link, its CHECK
 *                  AGAIN key and the tick, and the log names the driver Windows
 *                  reported;
 *   the others     each machine raises the page, or leaves it down, as the
 *                  decision table says - no device, bound but unlisted, no SDRplay
 *                  API, no UHD, a radio that is fine, an unreadable bus;
 *   dont-show      the same machine with the choice persisted in the config
 *                  raises no page, and says in the log that it was the tick;
 *   the tick       pressed on the page it reaches the config file, and the NEXT
 *                  launch raises nothing;
 *   the key        the Source section's RADIO SETUP key opens the page for
 *                  someone who ticked the box;
 *   check again    the page's CHECK AGAIN key runs a second probe;
 *   no seam        a run without the variable reads the real bus and prints
 *                  what it found (reported, not asserted - the desk decides);
 *   install driver the one-click RTL-SDR driver install (0.99.88): the key is on the
 *                  finding that can use it and on no other; pressed, it starts ONE
 *                  install (the log says it once) and shows a sentence; a finished one
 *                  says what it did and - when the driver went in - checks the radios
 *                  again; pressed while one is out, it starts no second. (Written for
 *                  stub campaign B8: this test had no scenario for the key, which is
 *                  why the plan could not say it was covered. The synthetic machine
 *                  starts nothing and shows no prompt: FOXSDR_FAKE_DRIVER_INSTALL=
 *                  <outcome>[,<ms>] chooses what the key answers and how long it takes.)
 *
 * The presses are the application's own input script, aimed from the census.
 * The vendor links are NOT pressed: that would open a browser on the desktop.
 * Isolated like every other test that starts the application: its own config,
 * APPDATA, LOCALAPPDATA and diagnostics tree, and every FOXSDR_*_URL pointed at
 * a closed local port.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "test_check.hpp"

namespace fs = std::filesystem;

namespace {

int pid() {
#if defined(_WIN32)
    return static_cast<int>(::GetCurrentProcessId());
#else
    return static_cast<int>(::getpid());
#endif
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    ::SetEnvironmentVariableA(name, value.empty() ? nullptr : value.c_str());
    _putenv_s(name, value.c_str());
#else
    if (value.empty()) {
        ::unsetenv(name);
    } else {
        ::setenv(name, value.c_str(), 1);
    }
#endif
}

std::string exePath() {
#if defined(_WIN32)
    return std::string(CASCADE_APP_BINDIR) + "/cascade.exe";
#else
    return std::string(CASCADE_APP_BINDIR) + "/cascade";
#endif
}

std::string run(const std::string& cmd) {
    std::string out;
#if defined(_WIN32)
    FILE* p = _popen(("\"" + cmd + "\"").c_str(), "r");
#else
    FILE* p = popen(cmd.c_str(), "r");
#endif
    char buf[512];
    while (p != nullptr && std::fgets(buf, sizeof(buf), p) != nullptr) { out += buf; }
#if defined(_WIN32)
    if (p != nullptr) { _pclose(p); }
#else
    if (p != nullptr) { pclose(p); }
#endif
    return out;
}

struct Rect {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float cx() const { return (x0 + x1) * 0.5f; }
    float cy() const { return (y0 + y1) * 0.5f; }
};

struct Result {
    bool ok = false;
    std::set<std::string> items;
    std::map<std::string, Rect> rects;
    std::string log;     // the run's diagnostic log, whole
    std::string config;  // the config file as the run left it
    bool has(const char* item) const { return items.count(item) == 1; }
    bool logs(const char* text) const { return log.find(text) != std::string::npos; }
    int count(const char* text) const {
        int n = 0;
        for (std::size_t at = log.find(text); at != std::string::npos;
             at = log.find(text, at + 1)) {
            ++n;
        }
        return n;
    }
};

constexpr int kFrames = 90;
fs::path g_dir;

struct Run {
    std::string tag;
    std::string fake;           // FOXSDR_FAKE_RADIO_SETUP; empty = the real bus
    bool dontShow = false;      // radioSetupDontShow in the config
    std::string script;
    std::string reuseConfig;    // the tag of an earlier run whose config this one starts from
    std::string fakeInstall;    // FOXSDR_FAKE_DRIVER_INSTALL: "<outcome>[,<ms>]", empty = the default (not found, at once)
    std::string fakeBus;        // FOXSDR_FAKE_USB_BUS (lane VM1): "vvvv:pppp[:problem],..." - the stand-in the VMware check reads instead of the bus
    bool savedMissing = false;  // the config saves an RTL-SDR whose serial is on no radio: the start-up restore scans and fails (lane VM1)
    std::string sections;       // FOXSDR_OPEN_SECTIONS: the rail's sections to open for the run
    std::string setup;          // the first-time setup's own files, in a settings folder of this run's own: "finished", "closed", "not-now", "never-shown"
};

// The setup's saved state as the setup leaves it (core/setup_flow.cpp).
void writeSetupState(const fs::path& dir, const std::string& state) {
    const auto put = [&dir](const char* name, const std::string& text) { std::ofstream(dir / name, std::ios::binary) << text; };
    const std::string head = "{\"version\":1,\"origin\":\"new-profile\",";
    if (state == "finished") {
        put("first-run-setup.json", head + "\"status\":\"done\",\"step\":\"done\"}\n");
        put("setup-offered", "1\n");
        put("first-run-done", "1\n");
    } else if (state == "closed") {
        put("first-run-setup.json", head + "\"status\":\"in-progress\",\"step\":\"sound\"}\n");
    } else if (state == "not-now") {
        put("setup-offered", "1\n");
    } else if (state == "never-shown") {   // what a start writes for a new profile before anything is shown
        put("first-run-setup.json", head + "\"status\":\"in-progress\"}\n");
    }
}

Result once(const Run& r) {
    Result out;
    fs::path cfg = g_dir / (r.tag + ".json");
    if (!r.setup.empty()) {
        std::error_code made;
        fs::remove_all(g_dir / r.tag, made);
        fs::create_directories(g_dir / r.tag, made);
        cfg = g_dir / r.tag / "config.json";
        writeSetupState(g_dir / r.tag, r.setup);
    }
    const fs::path census = g_dir / (r.tag + ".census");
    const fs::path diag = g_dir / (r.tag + "-diag");
    std::error_code ec;
    fs::remove_all(diag, ec);
    fs::create_directories(diag, ec);
    if (!r.reuseConfig.empty()) {
        fs::copy_file(g_dir / (r.reuseConfig + ".json"), cfg, fs::copy_options::overwrite_existing, ec);
    } else {
        std::ofstream f(cfg, std::ios::binary | std::ios::trunc);
        f << "{ \"telemetryEnabled\": false, \"diagnosticsEnabled\": true, "
          << "\"updateCheckEnabled\": false, \"sourceKind\": \"" << (r.savedMissing ? "rtlsdr" : "siggen") << "\", "
          << (r.savedMissing ? "\"nativeArgs\": \"serial=VM1NOSUCH\", " : "") << "\"uiTheme\": \"today\", "
             "\"interfaceScale\": \"100\", \"railBank\": 0, \"radioSetupDontShow\": "
          << (r.dontShow ? "true" : "false") << " }\n";
    }
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("FOXSDR_UI_CENSUS", census.string());
    setEnv("FOXSDR_DIAG_DIR", diag.string());
    setEnv("FOXSDR_WINDOW_SIZE", "1920x1080");
    setEnv("FOXSDR_FAKE_RADIO_SETUP", r.fake);
    setEnv("FOXSDR_FAKE_DRIVER_INSTALL", r.fakeInstall);
    setEnv("FOXSDR_FAKE_USB_BUS", r.fakeBus);
    setEnv("FOXSDR_OPEN_SECTIONS", r.sections);
    if (r.script.empty()) {
        setEnv("FOXSDR_INPUT_SCRIPT", "");
    } else {
        const fs::path sp = g_dir / (r.tag + ".script");
        std::ofstream f(sp);
        f << r.script;
        f.close();
        setEnv("FOXSDR_INPUT_SCRIPT", sp.string());
    }
    const std::string stdoutText =
        run("\"" + exePath() + "\" --frames " + std::to_string(kFrames) + " 2>&1");
    const bool rendered =
        stdoutText.find("rendered " + std::to_string(kFrames) + " frames") != std::string::npos;
    const bool written = stdoutText.find("ui census written") != std::string::npos;
    const bool scripted =
        r.script.empty() || stdoutText.find("script steps run") != std::string::npos;
    if (!rendered || !written || !scripted) {
        std::printf("  %s: the run did not finish cleanly:\n%s\n", r.tag.c_str(),
                    stdoutText.c_str());
        return out;
    }
    {
        std::ifstream in(census);
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind("item ", 0) == 0) { out.items.insert(line.substr(5)); }
            if (line.rfind("rect ", 0) != 0) { continue; }
            std::istringstream ss(line.substr(5));
            std::string name;
            Rect rc;
            ss >> name >> rc.x0 >> rc.y0 >> rc.x1 >> rc.y1;
            out.rects[name] = rc;
        }
    }
    {
        std::ifstream in(diag / "logs" / "foxsdr.log", std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        out.log = ss.str();
    }
    {
        std::ifstream in(cfg, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        out.config = ss.str();
    }
    out.ok = !out.log.empty();
    if (!out.ok) { std::printf("  %s: no diagnostic log was written\n", r.tag.c_str()); }
    return out;
}

// A click at a rectangle's centre, at the given frame, then the pointer moved
// away so no hover state outlives it.
std::string pressAt(int frame, const Rect& k) {
    char buf[160];
    std::snprintf(buf, sizeof buf, "%d screen %.0f %.0f\n%d down\n%d up\n%d screen %.0f %.0f\n",
                  frame, k.cx(), k.cy(), frame + 2, frame + 4, frame + 6, k.cx() + 400.0f,
                  k.cy() + 300.0f);
    return buf;
}

bool configSaysDontShow(const Result& r) {
    // The file is JSON this program wrote itself; the key and its value, in
    // either spacing the writer might use.
    return r.config.find("\"radioSetupDontShow\": true") != std::string::npos ||
           r.config.find("\"radioSetupDontShow\":true") != std::string::npos;
}

// --- the page, raised by a machine with an RTL-SDR on the television driver ----

void testTheTelevisionDriverRaisesThePage() {
    std::printf("  rtl-dvbt\n");
    Run r;
    r.tag = "dvbt";
    r.fake = "rtl-dvbt";
    const Result a = once(r);
    CHECK(a.ok);
    // THE PAGE, ITS FINDING AND ITS THREE CONTROLS.
    CHECK(a.has("radio-setup:page"));
    CHECK(a.has("radio-setup:finding:wrong-driver"));
    CHECK(!a.has("radio-setup:finding:usable"));
    CHECK(a.has("radio-setup:link"));
    CHECK(a.rects.count("radio-setup:link0") == 1);
    CHECK(a.has("radio-setup:check-again"));
    CHECK(a.has("radio-setup:dont-show"));
    // THE LOG: the synthetic machine was named, the driver Windows reported is
    // in the summary, and the page's raising is a line of its own.
    CHECK(a.logs("radio setup: FOXSDR_FAKE_RADIO_SETUP=rtl-dvbt - a synthetic machine"));
    CHECK(a.logs("wrong-driver [RTL2832UUSB (Realtek)]"));
    CHECK(a.logs("radio setup: page raised on its own - 1 finding(s), first: wrong-driver"));
    CHECK(a.logs("page wanted: yes"));
    // Nothing was pressed, nothing was opened, nothing was saved as a choice.
    CHECK(!a.logs("radio setup: opening"));
    CHECK(!configSaysDontShow(a));
}

// --- after the first-time setup, "no radio at all" is not news (0.99.122) ----------
// A person who told the setup "I don't have a radio yet" got the page at EVERY start. Once the setup has been finished or closed here, a check that finds no radio at all on
// USB leaves the page down. A radio that is there and cannot be used still raises it.
void testAfterTheSetupNoRadioIsNotNews() {
    struct Row {
        const char* setup;
        const char* fake;
        bool page;
    };
    const Row rows[] = {
        {"finished", "none", false},          {"closed", "none", false},          {"not-now", "none", false},
        {"never-shown", "none", true},                                                                               // behaves as before
        {"finished", "rtl-dvbt", true},       {"closed", "rtl-nodriver", true},   {"finished", "vmware-held", true}, // a radio IS there
    };
    for (const Row& row : rows) {
        std::printf("  setup %s, machine %s\n", row.setup, row.fake);
        Run r;
        r.tag = std::string("s-") + row.setup + "-" + row.fake;
        r.fake = row.fake;
        r.setup = row.setup;
        const Result a = once(r);
        CHECK(a.ok);
        CHECK(a.has("radio-setup:page") == row.page);
        CHECK(a.logs("radio setup: page raised on its own") == row.page);
        CHECK(a.logs("radio setup: page not raised - no radio on the USB ports, and the first-time setup has been finished or closed here") == !row.page);
    }
}

// --- every machine, raising the page or not as the table says ----------------------

void testEveryMachine() {
    struct Row {
        const char* fake;
        const char* finding;  // the census item of the one finding
        bool page;
    };
    const Row rows[] = {
        {"none", "radio-setup:finding:no-device", true},
        {"rtl-nodriver", "radio-setup:finding:wrong-driver", true},
        {"rtl-winusb", "radio-setup:finding:not-visible", true},
        {"rsp-noapi", "radio-setup:finding:vendor-missing", true},
        {"usrp-nouhd", "radio-setup:finding:vendor-missing", true},
        {"usrp-unlisted", "radio-setup:finding:not-visible", true},
        // The radioconda machine: UHD installed, no firmware images, scan ran
        // and listed nothing (2026-10-21).
        {"usrp-noimages", "radio-setup:finding:vendor-missing", true},
        // A radio that is fine, listed by the application: no page.
        {"rtl-winusb-listed", "radio-setup:finding:usable", false},
        {"rsp-ok", "radio-setup:finding:usable", false},
        {"usrp-ok", "radio-setup:finding:usable", false},
        // A bus that could not be read: said once in the log, never a page.
        {"unreadable", "radio-setup:finding:not-checked", false},
    };
    for (const Row& row : rows) {
        std::printf("  %s\n", row.fake);
        Run r;
        r.tag = std::string("m-") + row.fake;
        r.fake = row.fake;
        const Result a = once(r);
        CHECK(a.ok);
        CHECK(a.has("radio-setup:page") == row.page);
        if (row.page) {
            CHECK(a.has(row.finding));
            CHECK(a.logs("radio setup: page raised on its own"));
        } else {
            CHECK(!a.has(row.finding));  // nothing is drawn, so nothing is censused
            CHECK(!a.logs("radio setup: page raised on its own"));
            CHECK(a.logs("radio setup: page not raised"));
        }
        // Every machine is probed and summarised exactly once at start-up.
        CHECK(a.count("radio setup: ") >= 2);
        CHECK(a.logs(row.page ? "page wanted: yes" : "page wanted: no") || std::string(row.fake) == "unreadable");
    }
}

// --- a USB device VMware holds (lane VM1, 0.99.120) ----------------------------------------------------------------

// THE SETUP PAGE: the synthetic machine with the placeholder and no radio raises the page with the notice above the one finding, and the log says it once; beside a working
// radio the page stays down and the notice is not drawn (nothing is raised for it).
void testVmwareHeldIsOnThePageAndInTheLog() {
    std::printf("  vmware-held\n");
    Run r;
    r.tag = "vmware-held";
    r.fake = "vmware-held";
    const Result a = once(r);
    CHECK(a.ok);
    CHECK(a.has("radio-setup:page"));
    CHECK(a.has("radio-setup:vmware-held"));
    CHECK(a.has("radio-setup:finding:no-device"));   // the notice is no finding: the ordinary one is still there
    CHECK(a.count("a USB device is held by VMware (VID_0E0F&PID_0001)") == 1);
    CHECK(a.logs("radio setup: page raised on its own - 1 finding(s), first: no-device"));
    Run q;
    q.tag = "vmware-held-ok";
    q.fake = "vmware-held-rtl-ok";
    const Result b = once(q);
    CHECK(b.ok);
    CHECK(!b.has("radio-setup:page") && !b.has("radio-setup:vmware-held"));
    CHECK(b.logs("a USB device is held by VMware"));   // the check still said so, once, in the log
    CHECK(b.logs("radio setup: page not raised"));
}

// THE SOURCE SECTION: the config saves a radio that is on no port (an RTL-SDR with a serial nothing has), so the start-up restore scans the bus and fails to reopen it. With the
// synthetic bus naming the placeholder the engine's own scan finds it, logs it ONCE, and the section draws the sentence naming the saved radio (it is missing at the same time);
// with a synthetic bus that has no placeholder, nothing is logged or drawn. The restore opens nothing (no radio has that serial) and no window is pressed.
void testVmwareHeldIsInTheSourceSection() {
    std::printf("  source section, synthetic bus\n");
    Run r;
    r.tag = "vmware-source";
    r.fakeBus = "0e0f:0001:10";
    r.sections = "Source";
    r.savedMissing = true;
    const Result a = once(r);
    CHECK(a.ok);
    CHECK(a.logs("did not reopen"));   // the saved radio is missing in this run, so the named sentence is the one drawn
    CHECK(a.has("source:vmware-hold"));
    CHECK(a.count("source: a USB device is held by VMware (VID_0E0F&PID_0001)") == 1);
    Run c;
    c.tag = "vmware-source-clear";
    c.fakeBus = "0bda:2838:0";
    c.sections = "Source";
    c.savedMissing = true;
    const Result b = once(c);
    CHECK(b.ok);
    CHECK(b.logs("did not reopen"));
    CHECK(!b.has("source:vmware-hold"));
    CHECK(!b.logs("held by VMware"));
}

// --- the persisted choice ------------------------------------------------------------

void testDontShowAgainPersistedRaisesNothing() {
    std::printf("  dont-show\n");
    Run r;
    r.tag = "dontshow";
    r.fake = "rtl-dvbt";
    r.dontShow = true;
    const Result a = once(r);
    CHECK(a.ok);
    CHECK(!a.has("radio-setup:page"));
    CHECK(!a.has("radio-setup:finding:wrong-driver"));
    // The check still RAN and logged what it found: only the page stayed down,
    // and the log says it was the tick that did it.
    CHECK(a.logs("wrong-driver [RTL2832UUSB (Realtek)]"));
    CHECK(a.logs("radio setup: page not raised - \"Don't show this again\" is ticked"));
    CHECK(!a.logs("radio setup: page raised on its own"));
    // ...and the choice survives the run's own config write.
    CHECK(configSaysDontShow(a));
}

// THE TICK, PRESSED ON THE PAGE, REACHES THE FILE AND SILENCES THE NEXT LAUNCH.
void testTheTickIsSavedAndSilencesTheNextLaunch() {
    std::printf("  the tick\n");
    Run first;
    first.tag = "tick-layout";
    first.fake = "rtl-dvbt";
    const Result layout = once(first);
    CHECK(layout.ok);
    CHECK(layout.rects.count("radio-setup:dont-show") == 1);
    if (layout.rects.count("radio-setup:dont-show") != 1) { return; }
    const Rect box = layout.rects.at("radio-setup:dont-show");
    std::printf("    tick at %.0f,%.0f .. %.0f,%.0f\n", box.x0, box.y0, box.x1, box.y1);

    Run press;
    press.tag = "tick";
    press.fake = "rtl-dvbt";
    press.script = pressAt(30, box);
    const Result pressed = once(press);
    CHECK(pressed.ok);
    CHECK(pressed.has("radio-setup:page"));
    // THE FILE: written by the run itself, with the tick in it.
    CHECK(configSaysDontShow(pressed));

    // THE NEXT LAUNCH, from the file the first one left: no page.
    Run next;
    next.tag = "after-tick";
    next.fake = "rtl-dvbt";
    next.reuseConfig = "tick";
    const Result after = once(next);
    CHECK(after.ok);
    CHECK(!after.has("radio-setup:page"));
    CHECK(after.logs("radio setup: page not raised - \"Don't show this again\" is ticked"));
    CHECK(configSaysDontShow(after));
}

// THE KEY IN THE SOURCE SECTION opens the page for a person who ticked the box.
void testTheSourceSectionKeyOpensThePage() {
    std::printf("  the key\n");
    setEnv("FOXSDR_CENSUS_HOLD_BANK", "1");
    Run first;
    first.tag = "key-layout";
    first.fake = "rtl-dvbt";
    first.dontShow = true;
    const Result layout = once(first);
    CHECK(layout.ok);
    CHECK(layout.has("source:radio-setup"));
    CHECK(!layout.has("radio-setup:page"));
    CHECK(layout.rects.count("source:radio-setup") == 1);
    if (layout.rects.count("source:radio-setup") == 1) {
        const Rect key = layout.rects.at("source:radio-setup");
        std::printf("    key at %.0f,%.0f .. %.0f,%.0f\n", key.x0, key.y0, key.x1, key.y1);
        Run press;
        press.tag = "key";
        press.fake = "rtl-dvbt";
        press.dontShow = true;
        press.script = pressAt(30, key);
        const Result k = once(press);
        CHECK(k.ok);
        // Silenced at launch (the log says so) and open because it was asked for.
        CHECK(k.logs("radio setup: page not raised - \"Don't show this again\" is ticked"));
        CHECK(k.has("radio-setup:page"));
        CHECK(k.has("radio-setup:finding:wrong-driver"));

        // ...and for a person whose finished setup keeps it down with no radio at all.
        Run after;
        after.tag = "key-after-setup";
        after.fake = "none";
        after.setup = "finished";
        after.script = pressAt(30, key);
        const Result n = once(after);
        CHECK(n.ok);
        CHECK(n.logs("radio setup: page not raised"));
        CHECK(n.has("radio-setup:page"));
        CHECK(n.has("radio-setup:finding:no-device"));
    }
    setEnv("FOXSDR_CENSUS_HOLD_BANK", "");
}

// CHECK AGAIN runs a second probe, and the page redraws from it.
void testCheckAgainRunsASecondProbe() {
    std::printf("  check again\n");
    Run first;
    first.tag = "again-layout";
    first.fake = "rtl-dvbt";
    const Result layout = once(first);
    CHECK(layout.ok);
    CHECK(layout.rects.count("radio-setup:check-again") == 1);
    if (layout.rects.count("radio-setup:check-again") != 1) { return; }
    // One probe at start-up and no more without a press.
    CHECK(layout.count("a synthetic machine, the bus is not read") == 1);

    Run press;
    press.tag = "again";
    press.fake = "rtl-dvbt";
    press.script = pressAt(30, layout.rects.at("radio-setup:check-again"));
    const Result a = once(press);
    CHECK(a.ok);
    CHECK(a.count("a synthetic machine, the bus is not read") == 2);
    // Each finished probe wrote its summary: the start-up one and the re-check.
    CHECK(a.count("devnode(s) of known radios on the bus") == 2);
    CHECK(a.has("radio-setup:page"));
    CHECK(a.has("radio-setup:finding:wrong-driver"));
}

// THE ONE-CLICK DRIVER INSTALL KEY (0.99.88). The census names are the page's own: the key is `radio-setup:install-driver<finding>`, the
// sentence under the findings `radio-setup:install-status`.
void testInstallDriver() {
    std::printf("  install driver\n");
    const char* const kRequested = "radio setup: one-click driver install requested";
    const char* const kProbe = "a synthetic machine, the bus is not read";

    // WHERE IT IS OFFERED: on the RTL-SDR whose interface 0 is on the bus and has the wrong driver, on nothing else.
    Run layoutRun;
    layoutRun.tag = "install-layout";
    layoutRun.fake = "rtl-dvbt";
    const Result layout = once(layoutRun);
    CHECK(layout.ok);
    CHECK(layout.has("radio-setup:install-driver"));
    CHECK(layout.rects.count("radio-setup:install-driver0") == 1);
    CHECK(!layout.has("radio-setup:install-status"));  // nothing pressed, nothing said
    CHECK(!layout.logs(kRequested));
    for (const char* machine : {"rsp-noapi", "usrp-nouhd", "none"}) {
        Run other;
        other.tag = std::string("install-none-") + machine;
        other.fake = machine;
        const Result o = once(other);
        CHECK(o.ok);
        CHECK(o.has("radio-setup:page"));
        CHECK(!o.has("radio-setup:install-driver"));
    }
    if (layout.rects.count("radio-setup:install-driver0") != 1) { return; }
    const Rect key = layout.rects.at("radio-setup:install-driver0");
    std::printf("    key at %.0f,%.0f .. %.0f,%.0f\n", key.x0, key.y0, key.x1, key.y1);

    // PRESSED: one request, the answer in the log and on the page, and no second probe (nothing was installed).
    {
        Run press;
        press.tag = "install-press";
        press.fake = "rtl-dvbt";
        press.script = pressAt(30, key);
        const Result a = once(press);
        CHECK(a.ok);
        CHECK(a.count(kRequested) == 1);
        CHECK(a.logs("radio setup: driver install not-found - a synthetic machine: nothing was started"));
        CHECK(a.has("radio-setup:install-status"));
        CHECK(a.count(kProbe) == 1);
        CHECK(a.has("radio-setup:page"));
    }
    // A FINISHED INSTALL THAT PUT THE DRIVER IN checks the radios again, so the radio appears without another press.
    {
        Run press;
        press.tag = "install-done";
        press.fake = "rtl-dvbt";
        press.fakeInstall = "installed";
        press.script = pressAt(30, key);
        const Result a = once(press);
        CHECK(a.ok);
        CHECK(a.count(kRequested) == 1);
        CHECK(a.logs("radio setup: driver install installed - a synthetic machine: nothing was started"));
        CHECK(a.has("radio-setup:install-status"));
        CHECK(a.count(kProbe) == 2);
    }
    // ONE AT A TIME: three presses while the first install is still out (it takes ten minutes) start one install, say nothing finished, and
    // check nothing again.
    {
        Run press;
        press.tag = "install-busy";
        press.fake = "rtl-dvbt";
        press.fakeInstall = "installed,600000";
        press.script = pressAt(30, key) + pressAt(46, key) + pressAt(62, key);
        const Result a = once(press);
        CHECK(a.ok);
        CHECK(a.count(kRequested) == 1);
        CHECK(!a.logs("radio setup: driver install installed"));
        CHECK(a.has("radio-setup:install-status"));
        CHECK(a.count(kProbe) == 1);
    }
}

// A seam value that names no machine reads as an unreadable bus and raises
// nothing: a typo in a test must not look like a radio that is missing.
void testAnUnknownMachineRaisesNothing() {
    std::printf("  unknown machine\n");
    Run r;
    r.tag = "unknown";
    r.fake = "no-such-machine";
    const Result a = once(r);
    CHECK(a.ok);
    CHECK(!a.has("radio-setup:page"));
    CHECK(a.logs("radio setup: the USB bus could not be listed"));
}

// THE REAL BUS, reported and not asserted: the desk decides what is on it. Only
// that the application runs, probes and logs coherently is checked.
void testTheRealBusIsProbed() {
    std::printf("  the real bus\n");
    Run r;
    r.tag = "real";
    const Result a = once(r);
    CHECK(a.ok);
    CHECK(!a.logs("FOXSDR_FAKE_RADIO_SETUP"));
    CHECK(a.logs("radio setup: checking the USB bus and what is installed for it"));
#if defined(_WIN32)
    CHECK(a.logs("devnode(s) of known radios on the bus"));
#else
    CHECK(a.logs("not probed (not probed on this platform)"));
#endif
    // A BOUNDED RUN NEVER RAISES THE PAGE ON THE REAL BUS (a CI runner has no
    // radio, and the page would sit over every scripted click of every other
    // test): the decision is logged once, with what it would have been.
    CHECK(!a.has("radio-setup:page"));
    CHECK(!a.logs("radio setup: page raised on its own"));
    CHECK(a.count("radio setup: page not raised - a bounded run raises it only for a synthetic machine") == 1);
    std::istringstream ss(a.log);
    std::string line;
    while (std::getline(ss, line)) {
        if (line.find("radio setup: ") != std::string::npos) { std::printf("    %s\n", line.c_str()); }
    }
}

}  // namespace

int main() {
    // Unbuffered, so a run that ctest kills on its time limit still shows which
    // case it had reached: the 0.99.69 Linux timeout printed nothing at all.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_radio_setup_app\n");
    g_dir = fs::temp_directory_path() / ("cascade-radio-setup-" + std::to_string(pid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir / "appdata", ec);
    fs::create_directories(g_dir / "local", ec);
    setEnv("APPDATA", (g_dir / "appdata").string());
    setEnv("LOCALAPPDATA", (g_dir / "local").string());
    setEnv("XDG_CONFIG_HOME", (g_dir / "appdata").string());
    setEnv("XDG_DATA_HOME", (g_dir / "local").string());
    setEnv("XDG_STATE_HOME", (g_dir / "local").string());
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL",
                            "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL",
                            "FOXSDR_BETA_API_URL", "FOXSDR_TESTER_USAGE_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }
    setEnv("FOXSDR_SINGLE_VIEWPORT", "1");
    setEnv("FOXSDR_PATCH_START", "");

    testTheTelevisionDriverRaisesThePage();
    testEveryMachine();
    testAfterTheSetupNoRadioIsNotNews();
    testVmwareHeldIsOnThePageAndInTheLog();
    testVmwareHeldIsInTheSourceSection();
    testDontShowAgainPersistedRaisesNothing();
    testTheTickIsSavedAndSilencesTheNextLaunch();
    testTheSourceSectionKeyOpensThePage();
    testCheckAgainRunsASecondProbe();
    testInstallDriver();
    testAnUnknownMachineRaisesNothing();
    testTheRealBusIsProbed();

    const int rc = testSummary("test_radio_setup_app");
    if (rc == 0) { fs::remove_all(g_dir, ec); }
    return rc;
}
