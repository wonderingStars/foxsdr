// plugin_setup.hpp - WHAT A PLUGIN NEEDS THAT THE USER MUST ADD, AND WHETHER THIS PC HAS IT (docs/setup-walkthrough.md; the owner's words of 2026-11-30:
// "easy setup walkthrough menus for adding libs and codecs to plugins"; the needed-library rule of 2026-11-12).
//
// THE TABLE. guides() holds one Guide per catalogue plugin that works only after the user installs something FoxSDR does not ship: a codec library, a decoder
// program, a runtime. Each Need carries the words of the four steps of the walkthrough (what and why, where to get it, how to put it in place, check) and the
// RULE OF THE CHECK, copied from the plugin's own lookup. A rule that drifts from its plugin would tell a person the opposite of the truth, so each Need
// names the plugin source it copies (pluginSource, never shown). The window draws all of this; nothing here knows the window or the engine.
//
// THE CHECK READS FILE HEADERS AND EXPORT NAMES. It loads no library, runs no program, downloads nothing, copies nothing, writes nothing and raises no
// Windows dialog. "Ready" therefore means: the file is where the plugin looks, is built for this machine and offers the functions the plugin calls; the
// plugin itself loads it when it runs, and the sentence says so.
//
// PRIVACY: a Result holds folder paths (they hold the user's name). They are for the screen only: never a log line, a report or the usage message.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace cascade::core::setup {

// ---- the file reader (pure of any plugin) ---------------------------------------------------------------------------------------------------------------------

enum class ImageKind : std::uint8_t {
    Missing,      // no such file
    Unreadable,   // there, and cannot be read
    NotAnImage,   // not a Windows program or library (a saved web page, a text file, an archive)
    Truncated,    // starts like one and ends too soon (an unfinished download)
    Library,      // a DLL
    Program,      // an executable
};

struct ImageInfo {
    ImageKind kind = ImageKind::Missing;
    std::uint32_t machine = 0;           // the PE Machine field (0x8664 x64, 0x14C 32-bit, 0xAA64 ARM64)
    std::set<std::string> exports;       // the exported names (read only when asked for, and only for a Library)
};

inline constexpr std::uint32_t kPe32 = 0x14C;
inline constexpr std::uint32_t kPeX64 = 0x8664;
inline constexpr std::uint32_t kPeArm64 = 0xAA64;

// The headers (and, with `wantExports`, the export names) of the file at `utf8Path`. Reads only the parts it needs; maps and loads nothing; never throws.
ImageInfo inspectImage(const std::string& utf8Path, bool wantExports);

// ---- the table ----------------------------------------------------------------------------------------------------------------------------------------------

enum class CheckKind : std::uint8_t {
    LibraryFile,       // one library, by one of its names, in one folder (mbelib) or at one path (Codec 2)
    FfmpegPair,        // avcodec-NN.dll and avutil-NN.dll in a folder the plugin's setting names
    DrmFfmpegPair,     // the same, the folder named by the xhe_library line of drm.cfg
    Program,           // a program the plugin runs beside itself (ffmpeg, nrsc5)
    PythonInstall,     // a Python 3.10+ install folder
    VoacapInstall,     // an ITSHFBC folder with VOACAP in it
    WindowsFiles,      // files of Windows itself or of a runtime installed into Windows (System32)
    CompanionProgram,  // the companion program the plugin store fits
    // ---- setup that is not software (the owner's second line of 2026-11-30: "each plugin that needs to be setup should have a step by step guide") ----
    Settings,          // settings the plugin does nothing without: the walkthrough edits them in place and checks that they are filled in
    SatelliteConfig,   // satellite.cfg's observer line
    Manual,            // something FoxSDR cannot see from here (a program that connects, a test transmitter, a key on the plugin's panel)
};

// Is this a need about software or files (steps "Where to get it" / "Put it in place"), or about setting the plugin up?
bool isSetupOnly(CheckKind k);

// One setting of a Settings (or Manual) need, drawn as a field in the walkthrough. A PASSWORD setting is never listed here: the walkthrough neither shows
// nor checks a secret.
struct SetupField {
    std::string key;           // the plugin's setting key
    std::string label;         // the plugin's own label (its words, not translated)
    bool tick = false;         // a tick box: on is "1"
    bool required = false;     // the check fails while it is empty
    std::string anyOf;         // a group name: at least one of the fields sharing it must be filled
    std::string when;          // counts only while this tick is on ("" always)
    int mustExist = 0;         // 0 no; 1 an existing FILE; 2 an existing FOLDER
};

struct Need {
    std::string libraryId;                // the link registry's id ("mbelib", "codec2", "ffmpeg", "vc-runtime-x64", ...)
    std::string title;                    // FOX_TR_NOOP, e.g. "mbelib (DMR voice)"
    bool optional = false;                // the plugin works without it (it says what is missing in `without`)
    CheckKind check = CheckKind::LibraryFile;

    // step 1: what is needed
    std::vector<std::string> fileNames;   // the names looked for, in the plugin's order (shown as they are)
    std::string why;                      // FOX_TR_NOOP: what works once it is there
    std::string without;                  // FOX_TR_NOOP: what still works without it ("" none)
    std::string kindLine;                 // FOX_TR_NOOP: "A 64-bit library." / "A program." ...
    std::string licence;                  // FOX_TR_NOOP
    std::string caution;                  // FOX_TR_NOOP, drawn in amber: a patent warning that only repeats the project's own page, or what leaves the PC ("" none)
    std::vector<SetupField> fields;       // Settings and Manual needs: the settings the walkthrough shows

    // step 2: where to get it
    std::string publisher;                // a name, never translated
    std::string pageUrl;                  // https, opened on 2026-11-30 (docs/setup-walkthrough.md section 2); "" = no page to offer
    std::vector<std::string> getNotes;    // FOX_TR_NOOP lines

    // step 3: put it in place
    std::vector<std::string> steps;       // FOX_TR_NOOP numbered steps

    // what the check and "Choose the file..." need
    std::string settingKey;               // the plugin setting that says where it is ("" = the plugin has none)
    bool settingTakesFile = false;        // the setting holds the file itself (else the folder it is in)
    bool choosable = false;               // "Choose the file..." is offered
    std::string chooseFilter;             // the file dialog's pattern: "*.dll" or "*.exe"
    std::vector<std::string> otherNames;  // names a project's own build produces that the plugin does NOT look for ("libcodec2.dll")
    std::string enableKey;                // a tick box the plugin also needs ("" none)
    std::string enableLabel;              // the plugin's own label for it (not translated: it is the plugin's text)
    std::vector<std::string> exports;     // functions a LibraryFile must offer
    bool loadedByFoxSdr = true;           // loaded into the 64-bit program: must be 64-bit. false = a program run beside it
    std::string pluginSource;             // "src/dvmon/dvmon_plugin.cpp:425" - the plugin's own rule, never shown
};

struct Guide {
    std::string catalogueId;              // "dmr-monitor"
    std::string title;                    // the plugin's name, not translated
    std::vector<Need> needs;
};

const std::vector<Guide>& guides();

// "dmr-monitor-0.9.3-abi3-win-x64.dll" -> "dmr-monitor"; "" for a file that is not named like a catalogue module of this platform.
std::string catalogueIdOfModule(const std::string& moduleFileName);
// The guide for a fitted module, nullptr when it needs nothing (or the name is not a catalogue module's). Windows only today.
const Guide* guideForModule(const std::string& moduleFileName);
const Guide* guideById(const std::string& catalogueId);

// ---- the check ------------------------------------------------------------------------------------------------------------------------------------------------

// What the check may look at on the machine. A test gives a fabricated one.
struct Env {
    std::function<std::string(const char*)> getenv;                 // "" when unset
    std::function<std::vector<std::string>()> pythonRegistryFolders;  // the InstallPath of every PEP 514 key
    std::string systemFolder;                                       // C:\Windows\System32
};
Env defaultEnv();

struct Context {
    std::string pluginTitle;                                    // the plugin's name as the sentences say it ("DMR Monitor"); "" = "the plugin"
    std::string moduleFolder;                                  // where the plugin's module file is
    std::string pluginLibFolder;                                // FoxSDR's plugin-libs/<name> folder, looked at only to say "wrong place"
    std::function<std::string(const std::string&)> setting;     // the plugin's saved setting for a key, "" when unset
};

enum class Status : std::uint8_t {
    Ready,
    NotFound,
    WrongPlace,          // a good one is on this PC, where the plugin does not look
    WrongName,           // a good one the plugin would not find under that name
    Wrong32Bit,
    WrongProcessor,
    WrongFile,           // not a library / program at all, cut short, or the other kind
    MissingFunctions,    // a library without the functions the plugin calls: another library, or another version
    WrongVersion,        // too old, or half of a pair
    Unreadable,
    Blocked,             // something else on this PC stops the plugin using it (PYTHONHOME)
    NotSet,              // a setting the plugin does nothing without is empty or off
    CannotCheck,         // nothing here that FoxSDR can look at: the plugin's own panel says whether it works
};
const char* statusWord(Status s);   // "ready", "not-found", ... (tests and drive scripts)

struct Result {
    Status status = Status::NotFound;
    std::string sentence;                 // one or two plain sentences, already translated
    std::string found;                    // the file or folder the verdict is about ("" none)
    std::vector<std::string> lookedIn;    // the folders looked in, for the screen
    bool ready() const { return status == Status::Ready; }
};

// Is it there now, where the plugin looks? Never throws.
Result check(const Need& need, const Context& ctx, const Env& env);

// A file or folder the person chose, judged BEFORE anything is saved. When the result is ready, `settingValue` is what the plugin's setting (need.settingKey)
// should hold; otherwise it is empty and nothing may be saved.
Result judgeChoice(const Need& need, const std::string& chosen, const Context& ctx, const Env& env, std::string& settingValue);

// The folder "Open that folder" opens for this need ("" none): where the file goes, or where the plugin keeps its own configuration file.
std::string folderToOpen(const Need& need, const Context& ctx, const Env& env, const Result& last);

// The drm.cfg path (%LOCALAPPDATA%\foxsdr\drm\drm.cfg, FOXSDR_DRM_DIR overrides) and the folder its xhe_library line names ("" none).
std::string drmConfigPath(const Env& env);
std::string drmConfigLibraryFolder(const std::string& configPath);

}  // namespace cascade::core::setup
