// THE SCRIPTED INPUT'S DRIVEN RUNS (src/slint/input_script.hpp; docs/engine-stage4.md 6.47): foxsdr-slint itself, on a scratch profile
// with a scripted pointer and keyboard, every step read back from the engine.
//
//   no argument   the first real driven run: the receiver stopped and started from the strip's key, a bookmark typed and added from the
//                 TOOLS bank, each effect read back through the table (running, count.bookmarks, the list's names) - the proof that a
//                 script reaches a real control and the engine answers;
//   <script>      one script of the drive suite (tests/drive/*.txt, registered one test each by src/slint/CMakeLists.txt): its "#!" header
//                 names the run (frames=, bank=, sections=, view=, open=, store= and any FOXSDR_* variable), the window plays it, and
//                 the run must say every step ran and none failed.
//
// Isolated like every test that starts the application (tests/test_bookmark_tick_app.cpp): APPDATA and the rest point into a scratch folder
// with this process's id in its name, CASCADE_CONFIG_TEST names the run's settings file, every network endpoint is a dead port. Runs on the
// hidden desktop under the gui label (it opens a window).
//
// SILENT (lane E24, tests/silent_run.hpp): every run has the null sound output switched on AFTER the header's own
// variables, its settings file is rewritten to volume 0 before each start (the seed's, the runner's own, and the one the
// first run saved for restart=), a file that cannot be made silent stops the run before the program starts, and a run
// whose log shows a real sound output opened fails.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <vector>
#include <algorithm>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "silent_run.hpp"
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
    if (value.empty()) { ::unsetenv(name); } else { ::setenv(name, value.c_str(), 1); }
#endif
}

// The run's output and its exit code.
struct Run {
    std::string out;
    int exitCode = -1;
};

Run run(const std::string& cmd) {
    Run r;
#if defined(_WIN32)
    FILE* p = _popen(("\"" + cmd + "\"").c_str(), "r");
#else
    FILE* p = popen(cmd.c_str(), "r");
#endif
    char buf[1024];
    while (p != nullptr && std::fgets(buf, sizeof(buf), p) != nullptr) { r.out += buf; }
#if defined(_WIN32)
    if (p != nullptr) { r.exitCode = _pclose(p); }
#else
    if (p != nullptr) { const int st = pclose(p); r.exitCode = WIFEXITED(st) ? WEXITSTATUS(st) : -1; }
#endif
    return r;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// The module files a script names that the plugin folder holds at another version, as the run found them: "<id>-<old version>-abi3-win-x64.dll" -> the folder's file, and "<id>-<old version>" -> "<id>-<new version>".
// The text fixtures a run reads (the patch document, a settings seed, a seeded file) name modules the same way and are given the same renames.
std::vector<std::pair<std::string, std::string>> g_moduleRenames;

std::string applyModuleRenames(std::string text) {
    for (const auto& [from, to] : g_moduleRenames) {
        for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) { text.replace(at, from.size(), to); }
    }
    return text;
}

// THE LAST THING BEFORE THE PROGRAM IS STARTED (lane E24): the switch on, whatever the script's header set, and the
// settings file the program will read silent. False: the run is refused and the program is not started.
bool readyToStartSilently() {
    setEnv(foxsdr_test_audio::kNullAudioEnv, "1");
    const char* cfg = std::getenv("CASCADE_CONFIG_TEST");
    std::string why;
    if (silent_run::silenceSettingsFile(fs::path(cfg != nullptr ? cfg : ""), why)) { return true; }
    std::printf("  REFUSED to start the program, its settings would not be silent: %s\n", why.c_str());
    return false;
}

// And the first thing after it: its own output and log must not name a real sound output.
void checkNothingRealWasOpened(const std::string& output, const fs::path& diagDir) {
    const std::vector<std::string> opened = silent_run::realSoundOpens(output, diagDir);
    for (const std::string& line : opened) { std::printf("  A REAL SOUND OUTPUT WAS OPENED: %s\n", line.c_str()); }
    CHECK(opened.empty());
}

// The "#!" header lines of a script: key=value tokens. Known keys name the run; an upper-case key is an environment variable.
struct Header {
    int frames = 240;
    std::string plugins;   // "all", or a comma list of plugin ids (file-name prefixes), to fit from the user's plugin folder
    std::string iqfile;    // an I/Q WAV played as the receiver's source instead of the generator (docs 6.50: the fixture runs); a relative path is under tests/drive/fixtures
    std::string centre;    // the source's centre frequency in Hz (the tune at start), with iqfile
    std::string mode;      // the demodulation mode at start (NFM WFM AM DSB USB CW LSB RAW), with iqfile
    std::string bandwidth; // the passband in Hz at start, with iqfile
    std::string config;    // a JSON file used as the run's settings seed instead of the generator profile (docs 6.51: a real radio's profile); relative = under tests/drive/fixtures
    bool windowsOnly = false;   // platform=windows (see parseHeader)
    bool fixturePlugins = false;   // pluginsdir=fixture: the plugins come from FOXSDR_DRIVE_FIXTURE_PLUGINS_DIR (built by the tests' CMake), never the user's folder
    bool userRadios = false;  // radios=user: the user's own SoapySDR vendor modules stay reachable (docs 6.51) - a hardware run on a real radio
    bool updateCheck = false; // updatecheck=on: the generator profile's "Check for updates at startup" tick is ON (it is off otherwise: a bounded run asks nobody)
    std::vector<std::string> logContains;   // logcontains=<text, underscores for spaces>: the run's diagnostic log must hold the text afterwards (docs 6.63: "a refused open reaches the log")
    std::string manifest;     // manifest=<file>: foxsdr.com's answer, canned (FOXSDR_FAKE_UPDATE_MANIFEST, core/updater.hpp); relative = under tests/drive/fixtures (docs 6.63)
    std::string patchdoc;     // patchdoc=<file>: a patch document (core/patch_io.hpp) the PATCH page restores in place of the profile's saved patch (FOXSDR_SLINT_PATCH_DOC, a bounded run's seam); relative = under tests/drive/fixtures (docs/multi-radio-records/patch-faces.md)
    std::vector<std::string> rootFiles;  // rootfile=<name>:<fixture>: the same, into the profile folder itself (beside config.json)
    std::vector<std::string> appFiles;   // appfile=<name>:<fixture>: the fixture is copied to <profile>/appdata/foxsdr/<name> before the run (window gaps: markers.json, a bookmarks file, a team-message answer)
    std::string args;         // args=<argument>: handed to the window after --frames
    std::string restart;      // restart=<file under tests/drive/restart>: after the run the SAME scratch profile (the settings file the first run wrote, the engine's own saved radios) is started again with this script (docs/multi-radio-records/screen-s6.md: "quit, start again")
    std::map<std::string, std::string> env;
};

// THE FOLDER A `plugins=` RUN COPIES ITS MODULES FROM (docs 6.49), and the one the module count is read from: the fixture folder the build made for pluginsdir=fixture, else
// FOXSDR_DRIVE_PLUGINS_DIR, else the user's own folder (%LOCALAPPDATA%\FoxSDR\plugins). ONE RULE for the copy below and for the count (Windows and Linux alike).
fs::path pluginsSourceFolder(bool fixturePlugins) {
#ifdef FOXSDR_DRIVE_FIXTURE_PLUGINS_DIR
    if (fixturePlugins) { return fs::path(FOXSDR_DRIVE_FIXTURE_PLUGINS_DIR); }   // the folder the build made (tests/CMakeLists.txt wg3_plugins), never the user's
#else
    (void)fixturePlugins;
#endif
    if (const char* o = std::getenv("FOXSDR_DRIVE_PLUGINS_DIR"); o != nullptr && *o != '\0') { return fs::path(o); }
    if (const char* la = std::getenv("LOCALAPPDATA"); la != nullptr && *la != '\0') { return fs::path(la) / "FoxSDR" / "plugins"; }
    return fs::path();
}

// The module files of a plugin folder, the very ones the copy takes: .dll on Windows, .so elsewhere.
int countPluginModules(const fs::path& folder) {
#if defined(_WIN32)
    const std::string ext = ".dll";
#else
    const std::string ext = ".so";
#endif
    int modules = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(folder, ec)) {
        const std::string n = e.path().filename().string();
        if (n.size() > ext.size() && n.compare(n.size() - ext.size(), ext.size(), ext) == 0) { ++modules; }
    }
    return modules;
}

Header parseHeader(const std::string& script) {
    Header h;
    std::istringstream in(script);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("#!", 0) != 0) { continue; }
        std::istringstream toks(line.substr(2));
        std::string tok;
        while (toks >> tok) {
            const std::size_t eq = tok.find('=');
            if (eq == std::string::npos) { continue; }
            const std::string key = tok.substr(0, eq), value = tok.substr(eq + 1);
            if (key == "frames") { h.frames = std::atoi(value.c_str()); }
            else if (key == "bank") { h.env["FOXSDR_SLINT_BANK"] = value; }
            else if (key == "sections") { h.env["FOXSDR_SLINT_SECTIONS"] = value; }
            else if (key == "view") { h.env["FOXSDR_SLINT_VIEW"] = value; }
            else if (key == "open") { h.env["FOXSDR_SLINT_OPEN"] = value; }
            else if (key == "store") { h.env["FOXSDR_SLINT_STORE_PAGE"] = value; }
            else if (key == "testradios") { h.env["FOXSDR_SLINT_TEST_RADIOS"] = value; }   // 2..8 made-up radios for the radio workspace (docs/multi-radio-records/screen-s3.md); a test-only seam of a bounded run
            else if (key == "size") { h.env["FOXSDR_SLINT_SIZE"] = value; }   // <w>x<h>: a taller window for a tall section body
            else if (key == "platform") { h.windowsOnly = (value == "windows"); }   // platform=windows: a script about a Windows-only feature (the SDRplay service restart behind a UAC prompt): off Windows it is a SKIP that says so
            else if (key == "pluginsdir") { h.fixturePlugins = (value == "fixture"); }   // window gaps 3: the plugins come from the folder the build made beside the tests
            else if (key == "plugins") { h.plugins = value; }                 // all | <id>,<id>...: the plugins fitted for this run (docs 6.49)
            else if (key == "iqfile") { h.iqfile = value; }                   // the I/Q WAV source (docs 6.50)
            else if (key == "centre") { h.centre = value; }
            else if (key == "mode") { h.mode = value; }
            else if (key == "bandwidth") { h.bandwidth = value; }
            else if (key == "config") { h.config = value; }                   // the settings seed file (docs 6.51)
            else if (key == "radios") { h.userRadios = (value == "user"); }   // the user's SoapySDR modules (docs 6.51: a hardware run)
            else if (key == "updatecheck") { h.updateCheck = (value == "on"); }   // the Updates tick on (docs 6.63: the kill switch's notice)
            else if (key == "restart") { h.restart = value; }
            else if (key == "args") { h.args = value; }                       // one more argument for the window ("--vehicle": the start-with-Windows start, CV1c)
            else if (key == "patchdoc") { h.patchdoc = value; }
            else if (key == "rootfile") { h.rootFiles.push_back(value); }
            else if (key == "appfile") { h.appFiles.push_back(value); }              // a seeded file of the profile (window gaps)
            else if (key == "manifest") { h.manifest = value; }                   // the canned update answer (docs 6.63)
            else if (key == "logcontains") {                                      // a line the run must have written to its diagnostic log (docs 6.63)
                std::string text = value;
                std::replace(text.begin(), text.end(), '_', ' ');
                h.logContains.push_back(text);
            }
            else if (key.rfind("FOXSDR_", 0) == 0 || key.rfind("CASCADE_", 0) == 0) {
                // a value that starts "fixtures/" names a file under tests/drive/fixtures (a local catalogue for FOXSDR_SLINT_STORE_LOCAL, window gaps 3)
                h.env[key] = value.rfind("fixtures/", 0) == 0 ? std::string(FOXSDR_DRIVE_FIXTURES_DIR) + "/" + value.substr(9) : value;
            }
        }
    }
    return h;
}

// The first real driven run (no argument).
const char* kBuiltIn =
    "#! frames=240 bank=2 sections=2\n"
    "# the TOOLS bank with its Bookmarks body open; the generator source\n"
    "10 dump\n"
    "state running == 1\n"
    "state deviceName == \"Signal generator\"\n"
    "state volume == 0\n"   // the silent settings file is the one the program read (lane E24)
    "state count.bookmarks == 0\n"
    "20 click \"Stop the receiver (Ctrl+F2)\"\n"
    "+15 state running == 0\n"
    "expect \"Start the receiver (Ctrl+F2)\" enabled equals \"true\"\n"
    "+1 click \"Start the receiver (Ctrl+F2)\"\n"
    "+25 state running == 1\n"
    "+1 type \"Bookmark name\" \"Probe\"\n"
    "+2 expect \"Bookmark name\" value equals \"Probe\"\n"
    "+1 click \"Add current\"\n"
    "+25 state count.bookmarks == 1\n"
    "state list.bookmarks.names contains Probe\n"
    "# a dropdown: the receiver strip's MODE key is labelled by its value; the popup row \"AM\" is clicked and the engine's mode read back\n"
    "+1 state mode == WFM\n"
    "+1 choose \"WFM\" \"AM\"\n"
    "+15 state mode == AM\n"
    "expect \"AM\" value equals \"AM\"\n"
    "+1 state cfg.uiTheme == today\n"
    "+1 shot \"drive-run.png\"\n";

}  // namespace

int main(int argc, char** argv) {
    std::printf("test_slint_drive_run\n");
    std::string script = kBuiltIn;
    std::string tag = "builtin";
    if (argc > 1) {
        script = readFile(argv[1]);
        tag = fs::path(argv[1]).stem().string();
        if (script.empty()) {
            std::printf("  cannot read the script %s\n", argv[1]);
            CHECK(!script.empty());
            return testSummary("test_slint_drive_run");
        }
    }
    // {fixtures} in a script or its header is the fixtures folder (forward slashes, which Windows takes as well as backslashes and which need no escaping inside a quoted
    // step): a step can name a recording the same on every machine (docs 6.63). FOXSDR_DRIVE_FIXTURES_DIR names another folder.
    {
        const char* fx = std::getenv("FOXSDR_DRIVE_FIXTURES_DIR");
        const std::string dirText = ((fx != nullptr && *fx != '\0') ? fs::path(fx) : fs::path(FOXSDR_DRIVE_FIXTURES_DIR)).generic_string();
        const std::string token = "{fixtures}";
        for (std::size_t at = script.find(token); at != std::string::npos; at = script.find(token, at + dirText.size())) { script.replace(at, token.size(), dirText); }
        // A recording a STEP or the header names (a typed path, FOXSDR_FILE_PICK, FOXSDR_FILE_CLIPBOARD) is made by its generator, make_<stem>.py beside it, when it is not there: the WAVs are not
        // committed, and a script that only names one used to pass only after some other test had made it (a fresh checkout, or a run in another order, found it missing).
        const std::string prefix = dirText + "/";
        for (std::size_t at = script.find(prefix); at != std::string::npos; at = script.find(prefix, at + prefix.size())) {
            const std::size_t from = at + prefix.size();
            const std::size_t dot = script.find(".wav", from);
            if (dot == std::string::npos) { break; }
            const std::string stem = script.substr(from, dot - from);
            bool plain = !stem.empty();
            for (const char c : stem) { plain = plain && (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '-' || c == '_'); }
            if (!plain) { continue; }
            const fs::path wav = fs::path(dirText) / (stem + ".wav");
            const fs::path gen = fs::path(dirText) / ("make_" + stem + ".py");
            if (!fs::exists(wav) && fs::exists(gen)) {
                std::printf("  making the fixture %s with %s\n", wav.generic_string().c_str(), gen.filename().string().c_str());
                const Run g = run("\"" FOXSDR_DRIVE_PYTHON "\" -I \"" + gen.string() + "\" 2>&1");
                if (g.exitCode != 0) { std::printf("  the generator failed (%d):\n%s\n", g.exitCode, g.out.c_str()); }
            }
        }
    }
#if !defined(_WIN32)
    // A "C:/..." path of a script (the lane L and M scripts type paths that do not exist, to see the engine refuse or fail them in its own words) is not a full path off Windows, and the engine rightly
    // refuses it as one ("give the full path of a file"): the drive letter becomes a folder under the temp folder, so the path is full and still names nothing. The expectation is unchanged.
    {
        const std::string driveRoot = (fs::temp_directory_path() / "foxsdr-drive-c").generic_string() + "/";
        for (std::size_t at = script.find("C:/"); at != std::string::npos; at = script.find("C:/", at + driveRoot.size())) { script.replace(at, 3, driveRoot); }
    }
#endif
    // THE PLUGIN MODULES, ON EVERY PLATFORM (docs/multi-radio-records/linux-local.md section 11; Windows too since 2026-11-23). The scripts were written on 2026-11-09 against the modules of the owner's folder as they
    // were then, "<id>-<version>-abi3-win-x64.dll": 82 of the 83 scripts that failed on 2026-11-23 named a version the folder no longer holds (the owner's plugins moved on: acars-decoder 1.0.0 to 1.1.2, adsb-decoder
    // 1.9.1 to 1.13.0, ...), so `open=module:<file>` named a module page that cannot open and the page's START / STOP keys never existed. A plugin's version is the plugin's, not the window's, so each module name of the
    // script, header and steps alike, is replaced by the module of that id in the folder when the named file is not there (the highest version if the folder holds more than one): the same plugin is fitted, opened and read
    // back. A Linux build has "<id>-<version>-abi3-linux-<arch>.so" in the folder FOXSDR_DRIVE_PLUGINS_DIR names. A script that drives plugin modules with no plugin folder, or that names a module of an id the folder does
    // not hold at all (a plugin the catalogue no longer carries, or one that is not installed), is a SKIP that says which, never a red for a file the machine does not have (the plugin binaries are built from a separate
    // repository). The scripts that say pluginsdir=fixture take their module from the folder the build itself made (tests/CMakeLists.txt wg3_plugins, named for this platform there), and are mapped to it the same way.
    if (script.find("-abi3-win-x64.dll") != std::string::npos || script.find("plugins=all") != std::string::npos) {
        const bool fixtureScript = script.find("pluginsdir=fixture") != std::string::npos;
        const fs::path pdFolder = pluginsSourceFolder(fixtureScript);
        std::error_code pdEc;
        if (pdFolder.empty() || !fs::is_directory(pdFolder, pdEc)) {
            ++g_checksSkipped;
            std::printf("SKIP (plugin folder): %s drives plugin modules and this machine has no plugin folder%s (set FOXSDR_DRIVE_PLUGINS_DIR to a folder of this platform's plugin modules)\n", tag.c_str(),
                        pdFolder.empty() ? "" : (" at " + pdFolder.string()).c_str());
            return testSummary("test_slint_drive_run");
        }
#if defined(_WIN32)
        const std::string suffix = "-abi3-win-x64.dll";
#elif defined(__aarch64__)
        const std::string suffix = "-abi3-linux-arm64.so";
#else
        const std::string suffix = "-abi3-linux-x64.so";
#endif
        const std::regex winName("([A-Za-z0-9][A-Za-z0-9_-]*?)-[0-9]+\\.[0-9]+\\.[0-9]+-abi3-win-x64\\.dll");
        // the version of "<id>-<a>.<b>.<c><suffix>" as three numbers, for the highest-version choice
        const auto versionOf = [&suffix](const std::string& n, std::size_t idLen) {
            std::array<long, 3> v{0, 0, 0};
            std::string digits = n.substr(idLen + 1, n.size() - suffix.size() - idLen - 1);
            int part = 0;
            for (const char c : digits) {
                if (c == '.') { if (++part > 2) { break; } continue; }
                if (std::isdigit(static_cast<unsigned char>(c)) != 0) { v[static_cast<std::size_t>(part)] = v[static_cast<std::size_t>(part)] * 10 + (c - '0'); }
            }
            return v;
        };
        std::string mapped;
        std::vector<std::string> absentIds;
        std::vector<std::pair<std::string, std::string>> stemMap;   // "<id>-<old version>" -> "<id>-<new version>"
        std::sregex_iterator it(script.begin(), script.end(), winName), end;
        std::size_t last = 0;
        for (; it != end; ++it) {
            const std::string id = (*it)[1].str();
            std::string found;
            std::array<long, 3> best{-1, 0, 0};
            const std::string named = it->str();
#if defined(_WIN32)
            const bool exact = fs::exists(pdFolder / named, pdEc);   // the very file the script names is there: nothing to map
#else
            const bool exact = false;
#endif
            if (exact) { found = named; }
            else {
                for (const auto& e : fs::directory_iterator(pdFolder, pdEc)) {
                    const std::string n = e.path().filename().string();
                    if (n.size() > id.size() + 1 + suffix.size() && n.compare(0, id.size() + 1, id + "-") == 0 && std::isdigit(static_cast<unsigned char>(n[id.size() + 1])) != 0 && n.compare(n.size() - suffix.size(), suffix.size(), suffix) == 0) {
                        const std::array<long, 3> v = versionOf(n, id.size());
                        if (found.empty() || v > best) { found = n; best = v; }
                    }
                }
            }
            if (found.empty()) { if (std::find(absentIds.begin(), absentIds.end(), id) == absentIds.end()) { absentIds.push_back(id); } }
            mapped.append(script, last, static_cast<std::size_t>(it->position()) - last);
            mapped += found.empty() ? named : found;
            if (!found.empty() && found != named) {
                // the module's version also appears without the platform tail ("dab-0.5.0" read back from a list): "<id>-<old version>" becomes "<id>-<new version>"
                const std::string oldStem = named.substr(0, named.size() - std::string("-abi3-win-x64.dll").size());
                const std::string newStem = found.substr(0, found.size() - suffix.size());
                if (std::find_if(stemMap.begin(), stemMap.end(), [&](const auto& p) { return p.first == oldStem; }) == stemMap.end()) { stemMap.emplace_back(oldStem, newStem); }
                if (std::find_if(g_moduleRenames.begin(), g_moduleRenames.end(), [&](const auto& p) { return p.first == named; }) == g_moduleRenames.end()) { g_moduleRenames.emplace_back(named, found); }
            }
            last = static_cast<std::size_t>(it->position() + it->length());
        }
        mapped.append(script, last, std::string::npos);
        for (const auto& [oldStem, newStem] : stemMap) {
            g_moduleRenames.emplace_back(oldStem, newStem);
            for (std::size_t at = mapped.find(oldStem); at != std::string::npos; at = mapped.find(oldStem, at + newStem.size())) { mapped.replace(at, oldStem.size(), newStem); }
        }
        if (!absentIds.empty()) {
            std::string ids;
            for (const std::string& a : absentIds) { ids += (ids.empty() ? "" : ", ") + a; }
            ++g_checksSkipped;
            std::printf("SKIP (module absent): %s drives the plugin module(s) %s, which the plugin folder %s does not hold\n", tag.c_str(), ids.c_str(), pdFolder.string().c_str());
            return testSummary("test_slint_drive_run");
        }
        script = mapped;
    }
    // THE MODULE COUNT, ON EVERY PLATFORM (one code path). plugins=all fits EVERY module of the folder, and the scripts count them ("state kit.plugins == 43": the 43 modules of the owner's
    // folder when they were written). The folder now holds more (89 on the owner's machine on 2026-11-23, which made every plugins=all script fail on the count and none of the 86 really run), and a
    // Linux folder holds as many as its own plugin build made. So the count in the script is the folder's: the expectation is the same - every module that was fitted is loaded - and the number is
    // logged once per run, so a reader of the log sees what was asked.
    if (script.find("plugins=all") != std::string::npos && script.find("kit.plugins == 43") != std::string::npos) {
        const fs::path folder = pluginsSourceFolder(script.find("pluginsdir=fixture") != std::string::npos);
        const int modules = folder.empty() ? 0 : countPluginModules(folder);
        if (modules > 0) {
            const std::string was = "kit.plugins == 43", now = "kit.plugins == " + std::to_string(modules);
            for (std::size_t at = script.find(was); at != std::string::npos; at = script.find(was, at + now.size())) { script.replace(at, was.size(), now); }
            std::printf("  plugins=all: %d module(s) in %s; the script's \"kit.plugins == 43\" is read as \"kit.plugins == %d\"\n", modules, folder.string().c_str(), modules);
        } else {
            std::printf("  plugins=all: no module found in '%s' (the script's count of 43 is left as written)\n", folder.string().c_str());
        }
    }
    Header h = parseHeader(script);
    // THE WINDOW'S HEIGHT FOLLOWS THE KIT. The scripts' size= was chosen on 2026-11-09 so that every row of the DECODE bank's plugin list was inside the window with the 43 modules of that day; the list
    // grows with the folder (89 modules on 2026-11-23), and a row below the window's bottom edge has no control to find ("no control labelled Survey Engine": the list's tail, from Satellites to Workbench).
    // A plugins=all run therefore gets its height scaled by modules / 43 (at most 8192, the window's own limit); the width and every other part of the script are as written.
    if (h.plugins == "all") {
        const auto sizeIt = h.env.find("FOXSDR_SLINT_SIZE");
        const fs::path folder = pluginsSourceFolder(h.fixturePlugins);
        const int modules = folder.empty() ? 0 : countPluginModules(folder);
        unsigned sw = 0, sh = 0;
        if (sizeIt != h.env.end() && modules > 43 && std::sscanf(sizeIt->second.c_str(), "%ux%u", &sw, &sh) == 2 && sw > 0 && sh > 0) {
            const unsigned scaled = std::min<unsigned>(8192u, static_cast<unsigned>((static_cast<unsigned long long>(sh) * static_cast<unsigned>(modules) + 42u) / 43u));
            sizeIt->second = std::to_string(sw) + "x" + std::to_string(scaled);
            std::printf("  plugins=all with %d modules: the window's height is scaled from %u to %u (the plugin list is taller than it was with 43)\n", modules, sh, scaled);
        }
    }
#if !defined(_WIN32)
    if (h.windowsOnly) {
        ++g_checksSkipped;
        std::printf("SKIP (linux): %s is about a Windows-only feature (platform=windows in its header)\n", tag.c_str());
        return testSummary("test_slint_drive_run");
    }
#endif
    // {FIXTURES} in a script is the fixtures folder, forward slashes (a file the script types into a path box: docs 6.61's airband-import.csv).
    {
        const char* fx = std::getenv("FOXSDR_DRIVE_FIXTURES_DIR");
        const std::string fixtures = fs::path((fx != nullptr && *fx != 0) ? fx : FOXSDR_DRIVE_FIXTURES_DIR).generic_string();
        for (std::size_t at = script.find("{FIXTURES}"); at != std::string::npos; at = script.find("{FIXTURES}", at + fixtures.size())) { script.replace(at, 10, fixtures); }
    }

    const fs::path dir = fs::temp_directory_path() / ("foxsdr-slint-drive-" + tag + "-" + std::to_string(pid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "appdata", ec);
    fs::create_directories(dir / "local", ec);
    // THE PLUGINS (docs 6.49): a run that says `plugins=` gets the DLLs copied from the user's own plugin folder (read-only; FOXSDR_DRIVE_PLUGINS_DIR
    // names another) into the scratch profile's %LOCALAPPDATA%\foxsdr\plugins, with catalogue.json and installed.json beside them, BEFORE the
    // variables are redirected - the host scans exactly that folder (core/plugin_host.cpp userPluginDir).
    int pluginsCopied = 0;
    if (!h.plugins.empty()) {
        const fs::path from = pluginsSourceFolder(h.fixturePlugins);   // pluginsdir=fixture: the folder the build made, never the user's
        const fs::path to = dir / "local" / "foxsdr" / "plugins";
        fs::create_directories(to, ec);
        std::vector<std::string> wanted;
        if (h.plugins != "all") {
            std::istringstream ids(h.plugins);
            std::string id;
            while (std::getline(ids, id, ',')) { if (!id.empty()) { wanted.push_back(id); } }
        }
        for (const auto& e : fs::directory_iterator(from, ec)) {
            const std::string name = e.path().filename().string();
#if defined(_WIN32)
            const bool dll = name.size() > 4 && name.compare(name.size() - 4, 4, ".dll") == 0;
#else
            const bool dll = name.size() > 3 && name.compare(name.size() - 3, 3, ".so") == 0;   // this platform's plugin module (the same name check as the .dll above)
#endif
            const bool meta = name == "catalogue.json" || name == "installed.json";
            if (!dll && !meta) { continue; }
            if (dll && !wanted.empty()) {
                bool hit = false;
                for (const auto& w : wanted) { if (name.rfind(w + "-", 0) == 0) { hit = true; } }
                if (!hit) { continue; }
            }
            fs::copy_file(e.path(), to / name, fs::copy_options::overwrite_existing, ec);
            if (!ec && dll) { ++pluginsCopied; }
        }
        std::printf("  plugins: %d DLL(s) copied from %s\n", pluginsCopied, from.string().c_str());
        setEnv("CASCADE_PLUGIN_DIR_TEST", to.string());   // the host's folder for this run (core/plugin_host.cpp defaultPluginDir): a writable exe folder would win otherwise
    } else {
        // no plugins for this run, whatever the build tree's exe folder holds
        fs::create_directories(dir / "local" / "foxsdr" / "plugins", ec);
        setEnv("CASCADE_PLUGIN_DIR_TEST", (dir / "local" / "foxsdr" / "plugins").string());
    }
    // THE USER'S RADIOS (docs 6.51): SoapySDR's vendor modules are looked for under the USER'S folders (source/soapy_modules.cpp candidateVendorRoots:
    // %USERPROFILE%\radioconda\Library, %LOCALAPPDATA%\radioconda\Library, Program Files\PothosSDR, SOAPY_SDR_ROOT), and this run is about to
    // redirect USERPROFILE and LOCALAPPDATA into the scratch profile - after which a saved B200 "did not reopen (absent)", the finding that cost
    // the first five-minute run its radio. A script that says `radios=user` keeps the per-user root reachable through SOAPY_SDR_ROOT, read
    // BEFORE the redirect; a run that does not say so stays hermetic (no module of the user's is loaded).
    if (h.userRadios && std::getenv("SOAPY_SDR_ROOT") == nullptr) {
        for (const char* base : {"USERPROFILE", "LOCALAPPDATA"}) {
            const char* v = std::getenv(base);
            if (v == nullptr || *v == '\0') { continue; }
            const fs::path root = fs::path(v) / "radioconda" / "Library";
            if (fs::is_directory(root / "lib" / "SoapySDR", ec)) {
                setEnv("SOAPY_SDR_ROOT", root.string());
                std::printf("  radios=user: SOAPY_SDR_ROOT=%s\n", root.string().c_str());
                break;
            }
        }
    }
    fs::create_directories(dir / "home", ec);
    fs::create_directories(dir / "diag", ec);
    setEnv("APPDATA", (dir / "appdata").string());
    setEnv("LOCALAPPDATA", (dir / "local").string());
    setEnv("XDG_CONFIG_HOME", (dir / "appdata").string());
    setEnv("XDG_DATA_HOME", (dir / "local").string());
    setEnv("XDG_STATE_HOME", (dir / "local").string());
    setEnv("FOXSDR_DIAG_DIR", (dir / "diag").string());
    setEnv("USERPROFILE", (dir / "home").string());
    setEnv("HOME", (dir / "home").string());
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");   // no report leaves this computer from a test or a drive (core/report_send_guard.hpp)
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL", "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }
    // THE SEEDED FILES (window gaps): `appfile=<name>:<fixture>` puts a fixture under the profile's foxsdr folder (markers.json, say) and `rootfile=<name>:<fixture>` in the profile's
    // own folder (beside config.json: the tester link's one-shot link-request file) before the window starts.
    const auto seedFile = [&](const std::string& spec, const fs::path& into) {
        const std::size_t colon = spec.find(':');
        if (colon == std::string::npos || colon == 0) { std::printf("  seed %s needs <name>:<fixture>\n", spec.c_str()); CHECK(false); return; }
        fs::path from(spec.substr(colon + 1));
        if (from.is_relative()) {
            const char* fx = std::getenv("FOXSDR_DRIVE_FIXTURES_DIR");
            from = (fx != nullptr && *fx != '\0') ? fs::path(fx) / from : fs::path(FOXSDR_DRIVE_FIXTURES_DIR) / from;
        }
        const std::string text = applyModuleRenames(readFile(from));
        if (text.empty()) { std::printf("  the seed fixture %s is missing or empty\n", from.string().c_str()); }
        CHECK(!text.empty());
        fs::create_directories(into, ec);
        std::ofstream f(into / spec.substr(0, colon), std::ios::binary | std::ios::trunc);
        f << text;
    };
    for (const std::string& spec : h.appFiles) { seedFile(spec, dir / "appdata" / "foxsdr"); }
    for (const std::string& spec : h.rootFiles) { seedFile(spec, dir); }
    const fs::path cfg = dir / "config.json";
    if (!h.config.empty()) {
        // THE SEED FILE (docs 6.51): a complete settings document of the author's - a real radio's profile, say - copied as the run's config.json.
        // It is the author's to keep hermetic (telemetryEnabled false, updateCheckEnabled false); the run still redirects every folder and endpoint.
        fs::path seed(h.config);
        if (seed.is_relative()) {
            const char* fx = std::getenv("FOXSDR_DRIVE_FIXTURES_DIR");
            seed = (fx != nullptr && *fx != '\0') ? fs::path(fx) / seed : fs::path(FOXSDR_DRIVE_FIXTURES_DIR) / seed;
        }
        const std::string text = applyModuleRenames(readFile(seed));
        if (text.empty()) { std::printf("  the config seed %s is missing or empty\n", seed.string().c_str()); }
        CHECK(!text.empty());
        std::ofstream f(cfg, std::ios::binary | std::ios::trunc);
        f << text;
    } else {
        std::ofstream f(cfg, std::ios::binary | std::ios::trunc);
        f << "{ \"telemetryEnabled\": false, \"updateCheckEnabled\": " << (h.updateCheck ? "true" : "false") << ", \"mainView\": \"receiver\", \"bandPlanOverlay\": false";
        if (h.iqfile.empty()) {
            f << ", \"sourceKind\": \"siggen\"";
        } else {
            // THE FIXTURE RUN (docs 6.50): the file source plays the WAV in a loop; its centre is the tune, and the demodulator and passband are the
            // plugin's. A relative path is under src/slint/tests/drive/fixtures (FOXSDR_DRIVE_FIXTURES_DIR names another folder).
            fs::path wav(h.iqfile);
            if (wav.is_relative()) {
                const char* fx = std::getenv("FOXSDR_DRIVE_FIXTURES_DIR");
                wav = (fx != nullptr && *fx != '\0') ? fs::path(fx) / wav : fs::path(FOXSDR_DRIVE_FIXTURES_DIR) / wav;
            }
            std::string p = wav.string();
            std::string esc;
            for (char c : p) { if (c == '\\') { esc += "\\\\"; } else if (c == '"') { esc += "\\\""; } else { esc += c; } }
            f << ", \"sourceKind\": \"file\", \"iqFilePath\": \"" << esc << "\"";
            if (!h.centre.empty()) { f << ", \"centerHz\": " << h.centre; }
            if (!h.mode.empty()) { f << ", \"mode\": \"" << h.mode << "\""; }
            if (!h.bandwidth.empty()) { f << ", \"bandwidthHz\": " << h.bandwidth; }
            // The WAVs are not committed (tens of megabytes each): a missing fixture is made by its generator, make_<stem>.py beside it,
            // with the standard-library Python the build found (deterministic, so every machine gets the same bytes).
            if (!fs::exists(wav)) {
                const fs::path gen = wav.parent_path() / ("make_" + wav.stem().string() + ".py");
                if (fs::exists(gen)) {
                    std::printf("  making the fixture %s with %s\n", p.c_str(), gen.filename().string().c_str());
                    const Run g = run("\"" FOXSDR_DRIVE_PYTHON "\" -I \"" + gen.string() + "\" 2>&1");
                    if (g.exitCode != 0) { std::printf("  the generator failed (%d):\n%s\n", g.exitCode, g.out.c_str()); }
                }
            }
            if (!fs::exists(wav)) { std::printf("  the fixture %s does not exist\n", p.c_str()); }
            CHECK(fs::exists(wav));
        }
        f << " }\n";
    }
    const fs::path scriptPath = dir / "input.txt";
    {
        std::ofstream f(scriptPath, std::ios::binary | std::ios::trunc);
        f << script;
    }
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("FOXSDR_INPUT_SCRIPT", scriptPath.string());
    // A bounded run keeps the receiver STOPPED unless CASCADE_DECODE_TEST asks (engine/window_service_options.cpp); a driven run wants the
    // engine running as a session has it - the generator fed, the scanner able to scan, STOP meaning something. A header line
    // "CASCADE_DECODE_TEST=" (empty) keeps the receiver stopped for a script that wants that.
    setEnv("CASCADE_DECODE_TEST", "1");
    // THE PATCH DOCUMENT (patchdoc=): resolved to a full path and handed to the window's bounded-run seam; every other run has none, whatever the test process inherited.
    {
        fs::path d(h.patchdoc);
        if (!h.patchdoc.empty() && d.is_relative()) {
            const char* fx = std::getenv("FOXSDR_DRIVE_FIXTURES_DIR");
            d = (fx != nullptr && *fx != '\0') ? fs::path(fx) / d : fs::path(FOXSDR_DRIVE_FIXTURES_DIR) / d;
        }
        if (!h.patchdoc.empty() && !fs::exists(d)) { std::printf("  the patch document %s does not exist\n", d.string().c_str()); }
        CHECK(h.patchdoc.empty() || fs::exists(d));
        if (!h.patchdoc.empty() && fs::exists(d) && !g_moduleRenames.empty()) {
            // the document names the modules by file, as the script does: a copy in the scratch folder with the folder's versions
            const std::string before = readFile(d);
            const std::string after = applyModuleRenames(before);
            if (after != before) {
                const fs::path mapped = dir / ("patchdoc-" + d.filename().string());
                std::ofstream pf(mapped, std::ios::binary | std::ios::trunc);
                pf << after;
                d = mapped;
            }
        }
        setEnv("FOXSDR_SLINT_PATCH_DOC", h.patchdoc.empty() ? std::string() : d.string());
    }
    for (const auto& [k, v] : h.env) { setEnv(k.c_str(), v); }
    // THE CANNED UPDATE ANSWER (docs 6.63): a script that says `manifest=` is given foxsdr.com's answer as a file, under the fixtures folder when relative; every other
    // run has none (the test process may have inherited one), so the check is never asked and never answered.
    {
        fs::path m(h.manifest);
        if (!h.manifest.empty() && m.is_relative()) {
            const char* fx = std::getenv("FOXSDR_DRIVE_FIXTURES_DIR");
            m = (fx != nullptr && *fx != '\0') ? fs::path(fx) / m : fs::path(FOXSDR_DRIVE_FIXTURES_DIR) / m;
        }
        if (!h.manifest.empty() && !fs::exists(m)) { std::printf("  the manifest %s does not exist\n", m.string().c_str()); }
        CHECK(h.manifest.empty() || fs::exists(m));
        setEnv("FOXSDR_FAKE_UPDATE_MANIFEST", h.manifest.empty() ? std::string() : m.string());
    }

    if (!readyToStartSilently()) {
        CHECK(false);
        return testSummary("test_slint_drive_run");
    }

    // The window under test; FOXSDR_DRIVE_EXE names another build of it for this run (docs 6.62: the clip sweep runs the probe build, whose Text elements report an overflow).
    std::string exe = FOXSDR_SLINT_EXE;
    if (const char* other = std::getenv("FOXSDR_DRIVE_EXE"); other != nullptr && *other != '\0') { exe = other; }
    const Run r = run("\"" + exe + "\" --frames " + std::to_string(h.frames) + (h.args.empty() ? std::string() : " " + h.args) + " 2>&1");
    const std::string ticks = std::to_string(h.frames) + " of " + std::to_string(h.frames) + " ticks, exit 0";
    const bool finished = r.out.find(ticks) != std::string::npos;
    std::string summary;
    {
        const std::size_t at = r.out.find("input script: ");
        if (at != std::string::npos) {
            const std::size_t end = r.out.find('\n', at);
            summary = r.out.substr(at, end == std::string::npos ? std::string::npos : end - at);
            // the summary is the LAST such line (the first is "input script: N steps from <file>")
            std::size_t more = r.out.find("input script: ", at + 1);
            while (more != std::string::npos) {
                const std::size_t e2 = r.out.find('\n', more);
                const std::string cand = r.out.substr(more, e2 == std::string::npos ? std::string::npos : e2 - more);
                if (cand.find(" steps, ") != std::string::npos) { summary = cand; }
                more = r.out.find("input script: ", more + 1);
            }
        }
    }
    const bool clean = summary.find(", 0 failed, 0 not reached") != std::string::npos;
    CHECK(r.exitCode == 0);
    CHECK(finished);
    CHECK(clean);
    // THE LOG (docs 6.63): the lines a script's header asks for (`logcontains=`) are looked for in every file the run's diagnostic folder holds.
    for (const std::string& want : h.logContains) {
        bool found = false;
        std::error_code lec;
        for (const auto& entry : fs::recursive_directory_iterator(dir / "diag", fs::directory_options::skip_permission_denied, lec)) {
            if (!entry.is_regular_file(lec)) { continue; }
            if (readFile(entry.path()).find(want) != std::string::npos) { found = true; break; }
        }
        if (!found) { std::printf("  the run's log does not hold \"%s\"\n", want.c_str()); }
        CHECK(found);
    }
    // FOXSDR_DRIVE_VERBOSE=1 prints the whole run (a script author reads its `dump` from here); a failed run prints it anyway.
    const char* verbose = std::getenv("FOXSDR_DRIVE_VERBOSE");
    if (r.exitCode != 0 || !finished || !clean || (verbose != nullptr && *verbose == '1')) {
        std::printf("  %s: exit %d; %s\n--- the run's output ---\n%s\n--- end ---\n", tag.c_str(), r.exitCode, summary.c_str(), r.out.c_str());
    }
    if (r.exitCode == 0 && finished && clean) {
        std::printf("  %s: %s\n", tag.c_str(), summary.c_str());
        // the step lines, for the record
        std::istringstream lines(r.out);
        std::string line;
        while (std::getline(lines, line)) {
            if (line.find("input script line ") != std::string::npos) { std::printf("  %s\n", line.c_str()); }
        }
    }
    // THE SECOND START (restart=): the profile is left as the first run saved it; only the script changes. Its header may name its own frames= and FOXSDR_* variables.
    if (!h.restart.empty()) {
        const fs::path scriptDir = fs::path(argv[1]).parent_path() / "restart";
        std::string script2 = readFile(scriptDir / h.restart);
        if (script2.empty()) { std::printf("  cannot read the restart script %s\n", (scriptDir / h.restart).string().c_str()); }
        CHECK(!script2.empty());
        const Header h2 = parseHeader(script2);
        {
            std::ofstream f(scriptPath, std::ios::binary | std::ios::trunc);
            f << script2;
        }
        for (const auto& [k, v] : h2.env) { setEnv(k.c_str(), v); }
        // the file the first run SAVED (a script may have turned the volume up) is silenced again
        if (!readyToStartSilently()) {
            CHECK(false);
            return testSummary("test_slint_drive_run");
        }
        const Run r2 = run("\"" + exe + "\" --frames " + std::to_string(h2.frames) + (h2.args.empty() ? std::string() : " " + h2.args) + " 2>&1");
        checkNothingRealWasOpened(r2.out, {});   // the log folder is read once, below, for both starts
        const bool finished2 = r2.out.find(std::to_string(h2.frames) + " of " + std::to_string(h2.frames) + " ticks, exit 0") != std::string::npos;
        std::string summary2;
        for (std::size_t at = r2.out.find("input script: "); at != std::string::npos; at = r2.out.find("input script: ", at + 1)) {
            const std::size_t e2 = r2.out.find('\n', at);
            const std::string cand = r2.out.substr(at, e2 == std::string::npos ? std::string::npos : e2 - at);
            if (cand.find(" steps, ") != std::string::npos) { summary2 = cand; }
        }
        const bool clean2 = summary2.find(", 0 failed, 0 not reached") != std::string::npos;
        CHECK(r2.exitCode == 0);
        CHECK(finished2);
        CHECK(clean2);
        if (r2.exitCode != 0 || !finished2 || !clean2 || (verbose != nullptr && *verbose == '1')) {
            std::printf("  %s (second start): exit %d; %s\n--- the run's output ---\n%s\n--- end ---\n", tag.c_str(), r2.exitCode, summary2.c_str(), r2.out.c_str());
        } else {
            std::printf("  %s (second start): %s\n", tag.c_str(), summary2.c_str());
            std::istringstream lines(r2.out);
            std::string line;
            while (std::getline(lines, line)) { if (line.find("input script line ") != std::string::npos) { std::printf("  %s\n", line.c_str()); } }
        }
    }
    checkNothingRealWasOpened(r.out, dir / "diag");
    if (tag == "builtin") {
        CHECK(r.out.find("input script line 3: dump -> ok") != std::string::npos);
        CHECK(r.out.find("labelled controls") != std::string::npos);
        CHECK(fs::exists(dir / "screenshots" / "drive-run.png"));
    }
    return testSummary("test_slint_drive_run");
}
