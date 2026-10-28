// Plugin host: discovers, validates and loads out-of-tree decoder plugins.
//
// WHY THIS EXISTS. cascade is sold as a binary. Some decoders are risky to
// ship inside it - a POCSAG or FLEX decoder is a parser fed by hostile RF, a
// crash there is a crash of the whole receiver, and several of the good
// reference implementations are GPL, which must never enter this tree (see
// PLAN.md's legal ground rules). Making those decoders separate downloads
// that the user installs solves both problems at once: the sold binary
// contains none of their code, and a badly behaved one is a plugin that
// failed rather than a product that crashed.
//
// WHAT THE HOST GUARANTEES.
//   - Every candidate file in the scanned directory produces exactly one
//     record. A plugin that cannot be loaded is recorded WITH ITS REASON and
//     not loaded; it is never silently skipped, because "my plugin does not
//     appear" with no explanation is the worst possible support ticket.
//   - A plugin is loaded only after its descriptor passes every check in
//     validatePluginDesc (exact ABI version, every struct size, all required
//     strings, a table for every declared capability, and every non-optional
//     function pointer in each of those tables). A module that fails is
//     unmapped again immediately - a rejected plugin never stays in the
//     address space.
//   - The licence string the plugin declares is copied into the record and
//     is meant to be displayed. A user-installed GPL plugin is the user's
//     business; hiding what got loaded is not acceptable either way.
//
// WHAT THE HOST DOES *NOT* GUARANTEE - read this before assuming safety.
//   - It cannot make a plugin memory-safe. A plugin that scribbles over the
//     heap, smashes its stack, or corrupts CRT state can take the process
//     down at any later moment, in code that has nothing to do with plugins.
//     There is no in-process defence against that; only a separate process
//     would provide one, and that is deliberately out of scope for now.
//   - On MSVC the single call into plugin code that the host itself makes
//     (cascade_plugin_query) is wrapped in a structured-exception handler, so
//     an access violation *inside that one call* is turned into a rejected
//     plugin instead of a dead process. That is damage limitation for the
//     common case of a stale or corrupt DLL, not a sandbox: by the time an
//     access violation has been raised the plugin's own state is suspect, so
//     the host unmaps the module and refuses it rather than continuing.
//   - Decoder callbacks (create/process/poll_text/destroy) are NOT wrapped.
//     They run in the real-time audio path where a per-call SEH frame is both
//     too costly and useless - a decoder that faults mid-stream has already
//     lost. The ABI's rule is that they must not throw or fault; the host
//     trusts it, exactly as it trusts any other loaded code.
//   - DllMain runs before the host sees the module at all. A plugin can do
//     anything it likes there, and LoadLibrary itself is the point of no
//     return. This is inherent to dynamic loading on every platform.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "core/plugin_abi.h"

namespace cascade::core {

// WHERE A MODULE FILE CAME FROM, as the install records (PluginRepo's installed.json) say
// (0.99.74). The host reads no manifest itself: the caller hands scan() what it already
// loaded, by bare file name, and the host stamps each record with the answer.
//   Unrecorded   no record names the file (hand-copied, or installed before records existed);
//   Official     a record names it and its source is the FoxSDR catalogue's (empty);
//   Site         a record names it and its source is a plugin site the user added.
// Only resolveDuplicatePlugins() reads it, for the one rule that a SITE'S module never takes a
// declared name away from an OFFICIAL one (see there).
enum class PluginOrigin { Unrecorded = 0, Official, Site };

// File name -> "installed from a plugin site". A file with an entry has an install record;
// `true` is a site's, `false` the official catalogue's. Keys are bare module file names
// (pluginKey), compared ASCII case-insensitively as NTFS names are.
using PluginFileOrigins = std::map<std::string, bool>;

// Why a plugin was refused. One value per distinct failure so the tests can
// assert the exact reason instead of grepping a message, and so the UI can
// group failures if it ever wants to.
enum class PluginRejection {
    None = 0,                   // descriptor is acceptable
    NullDescriptor,             // query returned NULL (plugin declined the host)
    AbiVersionMismatch,         // abiVersion != CASCADE_PLUGIN_ABI_VERSION
    DescStructSizeMismatch,     // sizeof(CascadePluginDesc) disagrees
    ReservedNotZero,            // reserved field used by a stranger's layout
    MissingName,                // name NULL or empty
    MissingVersion,             // version NULL or empty
    MissingAuthor,              // author NULL (empty is allowed)
    MissingLicence,             // licence NULL or empty - never negotiable
    NoCapabilities,             // capabilities == 0: the plugin does nothing
    UnknownCapability,          // a bit this ABI version does not define
    MissingDecoderApi,          // CASCADE_CAP_DECODER set, decoder NULL
    DecoderStructSizeMismatch,  // sizeof(CascadeDecoderApi) disagrees
    DecoderRateOutOfRange,      // requiredRateHz neither 0 nor sane audio rate
    MissingDecoderFunction,     // one of create/process/poll_text/destroy NULL
    // --- ABI 2: the IQ decoder table, checked exactly like the audio one ---
    MissingIqDecoderApi,          // CASCADE_CAP_IQ_DECODER set, iqDecoder NULL
    IqDecoderStructSizeMismatch,  // sizeof(CascadeIqDecoderApi) disagrees
    IqDecoderRateOutOfRange,      // required/preferredRateHz not 0 and not a
                                  // rate this host could ever deliver (also
                                  // catches NaN and infinity)
    MissingIqDecoderFunction,     // create/process/poll_text/destroy NULL
                                  // (retune is optional and may be NULL)
    // --- ABI 3: the capability table replaced the per-capability pointers ---
    CapabilityCountOutOfRange,  // capabilityCount is 0, or absurdly large
    MissingCapabilityTables,    // capabilityCount > 0 but the array is NULL
    NoUsableCapability,         // every capability declared is one this host
                                // does not know, or has an unusable table, so
                                // the plugin provides this host with nothing.
                                // NOT the same as UnknownCapability: an
                                // unknown bit ALONGSIDE a usable one is fine
                                // and is ignored (see plugin_abi.h).
    // --- ABI 3: the image decoder table, checked like the other two ---
    MissingImageDecoderApi,          // bit set, table entry absent or NULL
    ImageDecoderStructSizeMismatch,  // sizeof(CascadeImageDecoderApi) disagrees
    ImageDecoderBadInputKind,        // inputKind not AUDIO or IQ
    ImageDecoderRateOutOfRange,      // rate not 0 and not sane for inputKind
    MissingImageDecoderFunction,     // a mandatory pointer is NULL
                                     // (retune is optional and may be NULL)
    // --- UI and host-services capabilities, added without an ABI bump ------
    MissingTrackSourceApi,
    TrackSourceStructSizeMismatch,
    MissingTrackSourceFunction,   // poll_paths is optional and may be NULL
    MissingPanelApi,
    PanelStructSizeMismatch,
    PanelBadColumnCount,          // columns() is mandatory; 1..MAX enforced later
    MissingPanelFunction,
    MissingHostClientApi,
    HostClientStructSizeMismatch,
    MissingHostClientFunction,
    MissingPresetApi,
    PresetStructSizeMismatch,
    MissingPresetFunction,
    MissingBasemapApi,
    BasemapStructSizeMismatch,
    MissingBasemapFunction,
    MissingBasemapAttribution,  // ODbL-derived tiles REQUIRE it; see plugin_abi.h
    BasemapBadTileSize,
    MissingTrackInfoApi,
    TrackInfoStructSizeMismatch,
    MissingTrackInfoFunction,
    MissingInstrumentApi,
    InstrumentStructSizeMismatch,
    MissingInstrumentFunction,     // create/poll_state/destroy NULL, or no title
    InstrumentHalfMemory,          // columns and poll_rows must be both set or both NULL
    MissingAudioOutApi,
    AudioOutStructSizeMismatch,
    AudioOutBadRate,       // sampleRateHz 0, or outside the audio bounds. 0 is
                           // refused here though the decoder tables allow it:
                           // see CascadeAudioOutApi - a producer that will not
                           // state its rate cannot be resampled.
    AudioOutBadChannels,   // channels neither 1 nor 2
    MissingAudioOutFunction,  // pull or active NULL
    // --- Host API level 1: the in-chain audio processor ---------------------
    MissingAudioProcessorApi,
    AudioProcessorStructSizeMismatch,
    MissingAudioProcessorFunction,  // create/process/destroy NULL, or no title
    AudioProcessorReservedNotZero,  // flags is reserved and must be 0
    // --- CASCADE_CAP_SETTINGS_UI (0.99.43) ---------------------------------
    MissingSettingsUiApi,
    SettingsUiStructSizeMismatch,
    SettingsUiBadTable,  // specs NULL, or count 0 or above CASCADE_MAX_SETTING_SPECS
    // --- CASCADE_CAP_TX_AUDIO (0.99.74, host API level 2) -------------------
    MissingTxAudioApi,
    TxAudioStructSizeMismatch,
    TxAudioBadRate,          // sampleRateHz is not 48000, the only rate this host takes
    TxAudioBadChannels,      // channels is not 1
    TxAudioReservedNotZero,  // flags is reserved and must be 0
    MissingTxAudioFunction,  // pull or active NULL
    TxAudioNeedsDecoder,     // declared with no decoder capability to ride on
    MissingImageInputApi,
    ImageInputStructSizeMismatch,
    MissingImageInputFunction,
    ImageInputNeedsDecoder,
    MissingTrackPhotoApi,
    TrackPhotoStructSizeMismatch,
    MissingTrackPhotoFunction,
    TrackPhotoNeedsTrackInfo,  // rides on the track-info handle; refused without it
};

// The whole compatibility decision, as a pure function of the descriptor, so
// it is exhaustively testable without a DLL, a filesystem or a loader. `desc`
// may be null (-> NullDescriptor).
//
// Check ORDER is part of the contract: abiVersion is examined before
// structSize, and both before any other field, because those two fields are
// the only ones whose offsets are frozen across ABI versions (see the LAYOUT
// RULE in plugin_abi.h). Reading `name` out of a descriptor whose layout we
// have not yet verified would be exactly the memory-safety bug this check
// exists to prevent.
PluginRejection validatePluginDesc(const CascadePluginDesc* desc);

// Stable, human-readable text for a rejection. Never null, never empty.
const char* pluginRejectionMessage(PluginRejection r);

// Same, with the offending numbers appended where they help ("expected 1,
// plugin reports 7"). Reads only fields that are safe to read for the given
// rejection, so it is callable on any descriptor validatePluginDesc rejected.
std::string describePluginRejection(PluginRejection r, const CascadePluginDesc* desc);

// One record per candidate file found by the scan, in sorted filename order.
struct LoadedPlugin {
    std::string path;      // absolute path of the candidate file
    std::string name;      // descriptor fields, COPIED so they outlive
    std::string version;   // unloadAll(); empty when the plugin was refused
    std::string author;    // before its descriptor could be read
    std::string licence;
    std::uint32_t capabilities = 0;

    bool loaded = false;   // true iff the module is mapped and validated
    std::string error;     // empty iff loaded; the reason otherwise
    // The module file (pluginKey) of the copy that is running INSTEAD of
    // this one, when resolveDuplicatePlugins turned this one off as another
    // copy of the same plugin; empty otherwise. What core/plugin_cleanup.hpp
    // reads to find the old copies an update left behind, rather than
    // parsing `error`, which is words for a person.
    std::string supersededBy;

    // What the install records say about where this file came from (PluginOrigin), set by
    // scan() from the PluginFileOrigins it was given; Unrecorded when it was given none.
    PluginOrigin origin = PluginOrigin::Unrecorded;

    // Valid only while `loaded` and only until unloadAll()/scan()/destruction
    // - they point into the plugin's own image. Each is null unless the
    // plugin DECLARED the matching capability bit: a descriptor that supplies
    // a table without declaring its bit gets the table ignored here rather
    // than propagated, so no caller can end up driving a facility the plugin
    // never claimed to provide.
    const CascadeDecoderApi* decoder = nullptr;      // CASCADE_CAP_DECODER
    const CascadeIqDecoderApi* iqDecoder = nullptr;  // CASCADE_CAP_IQ_DECODER
    const CascadeImageDecoderApi* imageDecoder = nullptr;  // CASCADE_CAP_IMAGE_DECODER
    const CascadeImageInputApi* imageInput = nullptr;      // CASCADE_CAP_IMAGE_INPUT
    const CascadeTrackSourceApi* trackSource = nullptr;    // CASCADE_CAP_TRACK_SOURCE
    const CascadePanelApi* panel = nullptr;                // CASCADE_CAP_PANEL
    const CascadeInstrumentApi* instrument = nullptr;      // CASCADE_CAP_INSTRUMENT
    const CascadeHostClientApi* hostClient = nullptr;      // CASCADE_CAP_HOST_CLIENT
    const CascadePresetApi* preset = nullptr;              // CASCADE_CAP_PRESET
    // CASCADE_CAP_SETTINGS_UI (0.99.43): the form the host draws for the user.
    // A static table, like `preset`; core/plugin_settings_ui.hpp turns it
    // into fields.
    const CascadeSettingsUiApi* settingsUi = nullptr;
    const CascadeBasemapApi* basemap = nullptr;            // CASCADE_CAP_BASEMAP
    const CascadeTrackInfoApi* trackInfo = nullptr;        // CASCADE_CAP_TRACK_INFO
    // CASCADE_CAP_TRACK_PHOTO (0.99.98). No create/destroy: called on the
    // handle trackInfo's create() returned, so it is only ever used with it.
    const CascadeTrackPhotoApi* trackPhoto = nullptr;
    // CASCADE_CAP_AUDIO_OUT. Carries no create/destroy of its own: it rides on
    // whichever decoder instance this plugin's other capabilities produced (see
    // CascadeAudioOutApi), so a record with this set and no decoder table is a
    // plugin the runner will never pull from.
    const CascadeAudioOutApi* audioOut = nullptr;
    // CASCADE_CAP_AUDIO_PROCESSOR (host API level 1): transforms the
    // demodulated audio in place. Driven by PluginRunner.
    const CascadeAudioProcessorApi* audioProcessor = nullptr;
    // CASCADE_CAP_TX_AUDIO (host API level 2): audio to TRANSMIT. Like audioOut it has
    // no create/destroy and rides on this plugin's first decoder instance; the host
    // keys the transmitter only under the conditions plugin_abi.h lists. Driven by
    // PluginRunner, and never by anything else.
    const CascadeTxAudioApi* txAudio = nullptr;

    // HMODULE (Windows) or dlopen handle (POSIX), as void* so this header
    // stays free of <windows.h>. Null unless `loaded`.
    void* nativeHandle = nullptr;

    // THE SIZE OF `path` AS THE SCAN SAW IT, in bytes; 0 means "not measured"
    // (a record built by hand, or a size the listing could not give) and is
    // never to be drawn as a clean zero. It is taken ONCE, by scan(), out of the
    // directory listing it is already reading - and it is a field because the
    // Fitted modules window used to ask the file system for it again on every
    // frame, for every module, on the thread that draws the window: a
    // synchronous stat per plugin per frame, in a folder that may be a network
    // or synchronised profile, a scanner's, or a spun-down disk. That is the
    // fault class of the settings-folder poll fixed in 0.99.61 and it is fixed
    // the same way: nothing on the frame asks the disk, and a figure that is
    // allowed to be as old as the last scan is the whole of it. Refused records
    // carry it too - a file the host would not load still has a size.
    std::uint64_t fileBytes = 0;
};

// ONE VERSION OF A PLUGIN RUNS, NEVER TWO.
//
// A plugin's file name embeds its version, so installing 1.1.0 over 1.0.1 ADDS
// a file rather than replacing one, and nothing removes the old file. Both
// modules are then perfectly loadable, so scan() loads both, each gets its own
// instances, and the results are doubled: a track source reports every
// aircraft twice (the user's report was "4 targets" for two aeroplanes, drawn
// as two markers because the duplicates share coordinates), a decoder decodes
// twice, a basemap fights itself.
//
// This is the host's refusal to be confused by that. Given the records of one
// scan, in scan order, it keeps exactly ONE loaded record per declared plugin
// id and turns the rest OFF - loaded = false, capability pointers cleared, and
// an `error` saying which file was kept instead. Returns how many it turned
// off.
//
//   THE ID is the descriptor's `name`, copied into LoadedPlugin::name by the
//   loader. It is the only identity the module itself declares; the file name
//   is precisely what changes between two copies of one plugin. Compared
//   exactly, byte for byte.
//
//   ...AND THE RUN ID (0.99.77). The declared name can change between two
//   files of one plugin - a US tester had "TETRA" in tetra-decoder-0.1.0 and
//   "TETRA Monitor (data only, no voice)" in tetra-decoder-0.1.2, both
//   loaded, and the DECODE bank drew two sections under one widget-id scope.
//   The file name without its version (pluginRunId(pluginKey(r)),
//   "tetra-decoder") is the key the bank scopes by and the stop set, the
//   saved presets and the dormancy clock are kept under, so two LOADED records
//   with one run id are ONE plugin to all of those whatever each declares. The
//   rule is applied to what the name pass leaves: the highest version of those
//   candidates that share a run id wins (same comparator, same first-record
//   tie-break), the others are turned off with the same words - naming the
//   WINNER's name - and `supersededBy` naming the winner's file, which is what
//   the clean-up (core/plugin_cleanup.hpp) finds the copy that stays by. Two
//   records that differ in name AND in run id are two plugins and never meet;
//   a record with no path has no run id, and an empty run id matches nothing.
//
//   THE WINNER is the HIGHEST VERSION, ordered by PluginRepo::compareVersions
//   - the catalogue's own comparator, reused rather than reimplemented so the
//   host and the update check can never disagree about which of two versions
//   is newer. It compares dotted parts as NUMBERS: comparing them as text puts
//   "1.10.0" below "1.9.0" and would keep the older plugin, which is the exact
//   opposite of the point.
//
//   THE TIE-BREAK, for two files declaring the same id AND the same version,
//   is the FIRST record in the list. scan() sorts its candidates by path, so
//   that is the lexicographically first file name, and it is the same file on
//   every run - a scan that loaded a different module depending on the order
//   the filesystem happened to return would be worse than one that is
//   consistently wrong.
//
//   A PLUGIN SITE'S MODULE NEVER TAKES A NAME FROM AN OFFICIAL ONE (0.99.74).
//   The declared name is written by whoever built the binary, and the version
//   rule above would let a module from a site the user added declare an
//   official plugin's name with a higher version and switch the official one
//   off. So, for each name: if any LOADED record of it is Official (an install
//   record whose source is the FoxSDR catalogue's), every Site record of that
//   name is turned off whatever its version, with a reason that says so
//   ("Not loaded: it declares the same name as the official plugin ...") and
//   `supersededBy` naming the official module that stays. The winner among
//   the rest is chosen by the version rule as before. Everything else is
//   unchanged: two Site modules of one name compete by version, an Unrecorded
//   module (hand-copied, no record) competes by version against anything, and
//   with no origins given (every record Unrecorded) the policy is exactly the
//   one above. The FILE NAME is the publisher's to write as much as the
//   declared name is (0.99.77), so the same holds for the run id: a Site record
//   whose run id an Official record holds is turned off whatever its version,
//   with "Not loaded: its file name is the official plugin ...".
//
// DELETES NOTHING. It does not unlink, rename, move or truncate any file, and
// it does not close a module either - it only marks records, leaving
// nativeHandle set so its caller can unmap what it turned off, and naming the
// copy kept instead in LoadedPlugin::supersededBy. The stale file stays on
// disk, inert, until something removes it: since 0.99.49 an update removes the
// copies it superseded, and the plugin store's CLEAN UP OLD VERSIONS key the
// rest (core/plugin_cleanup.hpp) - or the Remove key, one file at a time.
//
// Records that did not load are ignored entirely: their descriptor was never
// read, so they have no id, and two unrelated broken files must stay two
// separately reported problems.
//
// Pure apart from the vector it is handed, so the whole policy is testable
// without a DLL, a filesystem or a loader.
std::size_t resolveDuplicatePlugins(std::vector<LoadedPlugin>& records);

// The plugin's MODULE FILE NAME, which is the identity every per-plugin
// decision in this product is keyed on: the tune grant, and now the stop.
//
// NOT the display name. The display name comes out of the plugin's own
// descriptor, so keying on it lets any plugin inherit another's setting simply
// by claiming its name; the file name it cannot change without replacing the
// granted file itself, which needs write access to the plugins directory and
// is already game over. A scan produces one record per file in one directory,
// so the file name is unique across a scan.
//
// Empty when the record has no path — and an empty key must never match
// anything, or every path-less record would share one entry.
std::string pluginKey(const LoadedPlugin& p);

// The set of plugins the user has STOPPED: loaded, listed, and deliberately
// given no runtime instances at all.
//
// ONE implementation, shared by the two halves of the plugin system
// (PluginRunner owns the decoders, PluginUi owns the map and panel
// capabilities). Two copies of "is this plugin stopped" would eventually
// disagree, and a disagreement here means a plugin the user stopped is still
// half-running — still on the map, or still holding the receiver.
//
// KEYED ON THE PLUGIN'S ID, not on its file name (0.99.73, core/plugin_run.hpp): the module
// file name carries the version, so a stop kept against "pocsag-decoder-1.0.2-...dll" was lost
// the day the plugin updated to 1.0.3 and the stopped decoder came back to life. Each entry
// is reduced to its id when it is set (a legacy file name and an id both work), and a key is
// reduced the same way when it is asked about, so the versioned file name no longer matters.
// pluginKey() is still the identity the tune grant and the mute override use, for the reason
// stated there.
class PluginStopSet {
public:
    // Replaces the whole set. The caller (the GUI) owns the durable copy and
    // pushes it down; nothing here reads or writes a config.
    void set(std::vector<std::string> keys);

    // The ids held, in the order given, without duplicates or empties.
    const std::vector<std::string>& keys() const { return keys_; }

    bool contains(const std::string& key) const;
    // Convenience for the rebuild loops, which have the record and not the key.
    bool contains(const LoadedPlugin& p) const { return contains(pluginKey(p)); }

private:
    std::vector<std::string> keys_;
};

class PluginHost {
public:
    PluginHost() = default;
    ~PluginHost();  // unloadAll(): a host leaving scope unmaps its plugins

    // Owns OS module handles; copying one would double-free them.
    PluginHost(const PluginHost&) = delete;
    PluginHost& operator=(const PluginHost&) = delete;

    // Where this installation keeps its plugins.
    //
    // "<directory of the running executable>/plugins" WHEN THAT DIRECTORY CAN
    // BE WRITTEN, which covers a portable copy, a developer build, and an
    // installation the user chose to put somewhere they own. Next to the
    // binary stays the preferred answer, because plugins are code and a
    // directory only the installer can write cannot be quietly repopulated.
    //
    // Otherwise a per-user directory: %LOCALAPPDATA%/foxsdr/plugins on
    // Windows, $XDG_DATA_HOME (or ~/.local/share) /foxsdr/plugins elsewhere.
    // That is less a weakening of the rule above than an admission of what
    // the rule was worth. A default installation lands under Program Files,
    // which is read-only to the user running the app, so WITHOUT this
    // fallback the catalogue cannot save its version policy and no plugin can
    // ever be installed at all - which is what shipped, and what this
    // repairs. The property the original comment claimed to protect does not
    // hold either way: FoxSDR does not run elevated, so anyone who can write
    // to the per-user directory can already run code as that user and gains
    // no privilege by routing it through this application.
    //
    // Falls back to the relative "plugins" if the executable path cannot be
    // determined (which would mean a very unusual host process).
    //
    // INSIDE AN MSIX PACKAGE the per-user directory is used and the write
    // probe is NOT RUN AT ALL. The package directory is read-only by design,
    // so the probe's answer is known in advance - and skipping it means the
    // application never attempts a write into
    // C:\Program Files\WindowsApps\<full name>, rather than attempting one
    // that is refused. See core/package_identity.hpp.
    static std::string defaultPluginDir();

    // The two candidates defaultPluginDir() chooses between, exposed so the
    // choice is testable and so the GUI can name the one in use.
    static std::string exePluginDir();
    static std::string userPluginDir();

    // True if this process can actually put a file in `dir`. Probes by
    // WRITING one and removing it again, because existence, is_directory and
    // even access() all answer "fine" for an installed program directory that
    // then refuses every write. When `dir` does not exist yet, the parent
    // that would have to hold it is probed instead, so the answer means "a
    // plugin can be installed here" rather than "this exists". Leaves nothing
    // behind, and never throws.
    static bool directoryIsWritable(const std::string& dir);

    // The decision itself, pure and total: `exeDir` when it is writable,
    // otherwise `userDir` - except that an empty `userDir` (nothing in the
    // environment to derive one from) yields `exeDir`, so the caller reports
    // the real failure against the real path rather than against "".
    //
    // `packaged` is "this process is running from an MSIX package" (see
    // core/package_identity.hpp). It OVERRIDES `exeDirWritable` rather than
    // being folded into it, because the two say different things: inside a
    // package the exe directory is C:\Program Files\WindowsApps\<full name>,
    // which Microsoft documents as read-only and which the OS protects, so
    // the per-user directory is the answer even if a probe somehow said
    // otherwise. It defaults to false so every existing caller and every
    // existing test keeps its exact meaning.
    static std::string choosePluginDir(const std::string& exeDir, const std::string& userDir,
                                       bool exeDirWritable, bool packaged = false);

    // True if `filename` has the shared-library extension this platform's
    // plugins use (".dll" on Windows, ".so"/".dylib" elsewhere). Case
    // insensitive on Windows, matching the filesystem. Pure and testable.
    static bool hasPluginExtension(const std::string& filename);

    // Scans `dir` for candidate files and tries to load each one.
    //
    // Always succeeds in the sense that it never throws and never reports a
    // global failure: a directory that does not exist, is not a directory, or
    // cannot be read yields an EMPTY plugin list, which is exactly right for
    // the overwhelmingly common case of a user who installed no plugins. A
    // missing plugins directory is not an error condition to surface.
    //
    // Any previously loaded plugins are unloaded first, so scan() is
    // idempotent and re-scannable after the user drops in a new file.
    //
    // `origins` is what the install records say about each file (PluginFileOrigins),
    // handed in by the caller that already loaded the manifest; scan() stamps each
    // record's `origin` with it and resolveDuplicatePlugins() uses it for the one rule
    // that a plugin site's module never takes a declared name from an official one.
    // Empty (the default) means no records: every module is Unrecorded.
    void scan(const std::string& dir, const PluginFileOrigins& origins = PluginFileOrigins{});

    // Convenience: scan(defaultPluginDir()).
    void scanDefault();

    // Every candidate from the last scan, loaded or refused, sorted by
    // filename so the UI order is deterministic across runs.
    const std::vector<LoadedPlugin>& plugins() const { return plugins_; }

    // Number of records with loaded == true.
    std::size_t loadedCount() const;

    // The directory the last scan looked in (empty before the first scan).
    const std::string& directory() const { return directory_; }

    // Unmaps every loaded module and clears the records. Idempotent: calling
    // it twice, or before any scan, is a no-op. After it returns, every
    // `decoder` and `iqDecoder` pointer previously handed out is dangling -
    // callers must drop their decoder instances BEFORE calling this.
    void unloadAll();

private:
    std::vector<LoadedPlugin> plugins_;
    std::string directory_;
};

}  // namespace cascade::core
