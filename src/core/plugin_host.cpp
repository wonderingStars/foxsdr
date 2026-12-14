// Implementation of core/plugin_host.hpp. See that header for the safety
// contract - in particular for what this code deliberately does NOT protect
// against.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/plugin_host.hpp"
#include "core/secret_vault.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

// For runningInPackage(), which decides whether defaultPluginDir() may run its
// write probe at all - inside an MSIX package the exe directory is read-only
// by design and nothing here should try it.
#include "core/diag_log.hpp"
#include "core/utf8_text.hpp"
#include "core/plugin_load_words.hpp"   // lane KM1: the plain sentence for a refused load
#include "core/package_identity.hpp"
#include "core/plugin_fault.hpp"
#include "core/plugin_marker.hpp"
// For PluginRepo::compareVersions. The catalogue's version ordering is REUSED
// here rather than reimplemented: a second comparator would eventually
// disagree with the one the update check uses about which of two versions is
// newer, and then the host would keep a plugin the updater calls stale.
#include "core/plugin_repo.hpp"
#include "core/plugin_run.hpp"
#include "core/plugin_settings_ui.hpp"
// For kTxAudioRateHz, the one rate CASCADE_CAP_TX_AUDIO's table is accepted at.
#include "core/tx_audio.hpp"
// For registerOwnModuleFolder: a plugin and the DLLs beside it are FoxSDR's own to load, so
// the diagnostic log's "other software's DLLs" list must not name them (0.99.69).
#include "core/foreign_modules.hpp"

#if defined(_WIN32)
#include <process.h>  // _getpid, for the write probe's temp name
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace cascade::core {

namespace {

// A descriptor may declare a handful of capabilities; it may not declare
// thousands. The bound exists so a corrupt or hostile capabilityCount cannot
// make the host walk arbitrary memory looking for a table.
constexpr uint32_t kMaxCapabilityEntries = 32u;

// Finds the table a plugin supplied for one capability bit, or nullptr.
//
// Delegates to the accessor defined in plugin_abi.h rather than repeating the
// walk. That matters more than it looks: the plugins and their tests read the
// same array, and two implementations of "what counts as a malformed entry"
// would eventually disagree about some edge - a duplicate, a multi-bit entry,
// a null table - and the disagreement would show up as a plugin the tests
// accept and the host silently ignores. One definition, in the header both
// sides already include.
const void* findCapabilityTable(const CascadePluginDesc* desc, uint32_t bit) {
    return cascade_plugin_capability(desc, bit);
}

// ---------------------------------------------------------------------------
// Platform shim. Everything OS-specific is confined to these four functions
// so the loading logic below reads the same on both platforms.
// ---------------------------------------------------------------------------

// The system's own number for the failure lastOsError() last described on this thread (the Windows error code; 0 where the loader gives none): read by the load's refusal line (lane KM1).
thread_local unsigned long t_lastOsCode = 0;

#if defined(_WIN32)

using NativeModule = HMODULE;
constexpr NativeModule kNoModule = nullptr;

std::string lastOsError() {
    const DWORD err = ::GetLastError();
    t_lastOsCode = static_cast<unsigned long>(err);
    // The STL's text for a Windows code; made UTF-8 (a window shows this: see core/utf8_text.hpp) whatever code page the OS answered in.
    std::string msg = utf8OrAnsiToUtf8(std::error_code(static_cast<int>(err), std::system_category()).message());
    // Windows messages carry a trailing CRLF and a period; trim so the reason
    // reads as one line in a log or a tooltip.
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' ')) {
        msg.pop_back();
    }
    return msg + " (error " + std::to_string(err) + ")";
}

NativeModule openModule(const fs::path& p) {
    // Suppress the OS's modal hard-error dialogs FOR THIS THREAD across the
    // load. Loading an untrusted file is exactly the situation where Windows
    // may put up a "Bad Image" or "no disk in drive" box, and a message box
    // nobody can click - a headless run, a service, a user whose window is
    // behind the main one - is an indefinite hang instead of a recorded
    // error. Thread-scoped, not SetErrorMode, so this never changes the
    // behaviour of the rest of the application.
    DWORD previousMode = 0;
    const BOOL haveOld = ::SetThreadErrorMode(
        SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &previousMode);

    // LoadLibraryW, not the narrow form: a user's plugins directory can sit
    // under a name the ANSI codepage cannot spell.
    //
    // LOAD_WITH_ALTERED_SEARCH_PATH makes the plugin's OWN directory the
    // first place its dependencies are searched, so a plugin may ship the
    // DLLs it needs beside itself instead of demanding they be installed
    // system-wide. It does not widen the search for the host's own
    // dependencies, which are already loaded by this point.
    const NativeModule m =
        ::LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);

    // Restore without clobbering the failure the caller is about to report.
    const DWORD err = ::GetLastError();
    if (haveOld) {
        ::SetThreadErrorMode(previousMode, nullptr);
    }
    ::SetLastError(err);
    return m;
}

void closeModule(NativeModule m) { ::FreeLibrary(m); }

CascadePluginQueryFn findEntry(NativeModule m) {
    FARPROC p = ::GetProcAddress(m, CASCADE_PLUGIN_ENTRY_NAME);
    return reinterpret_cast<CascadePluginQueryFn>(reinterpret_cast<void*>(p));
}

#else

using NativeModule = void*;
constexpr NativeModule kNoModule = nullptr;

std::string lastOsError() {
    t_lastOsCode = 0;
    const char* e = ::dlerror();
    return e != nullptr ? std::string(e) : std::string("unknown dynamic loader error");
}

NativeModule openModule(const fs::path& p) {
    ::dlerror();  // clear any stale error so lastOsError() reports ours
    // RTLD_LOCAL: a plugin's symbols must not leak into the global namespace
    // where they could interpose on the host's or on another plugin's.
    return ::dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
}

void closeModule(NativeModule m) { ::dlclose(m); }

CascadePluginQueryFn findEntry(NativeModule m) {
    ::dlerror();
    void* p = ::dlsym(m, CASCADE_PLUGIN_ENTRY_NAME);
    return reinterpret_cast<CascadePluginQueryFn>(p);
}

#endif

// ---------------------------------------------------------------------------
// The one call the host makes into plugin code, guarded.
// ---------------------------------------------------------------------------

#if defined(_MSC_VER)
// MSVC forbids __try in a function that needs C++ object unwinding, hence
// this stripped-down helper: no locals with destructors, nothing but the
// call. Returns true on a clean return; on a structured exception it returns
// false and reports the code, and the caller unmaps the module rather than
// trying to carry on with a plugin that has already faulted.
//
// This catches C++ exceptions too (MSVC raises them as SEH), which is the
// point: the ABI forbids throwing across the boundary, and a plugin that
// does it anyway must not terminate the host during a routine directory
// scan.
bool callQueryGuarded(CascadePluginQueryFn fn, const CascadePluginDesc** out,
                      unsigned long* code) {
    __try {
        *out = fn(static_cast<uint32_t>(CASCADE_PLUGIN_ABI_VERSION));
        return true;
    } __except (*code = static_cast<unsigned long>(GetExceptionCode()),
                EXCEPTION_EXECUTE_HANDLER) {
        *out = nullptr;
        return false;
    }
}
#endif

// Calls the entry point. On success `out` holds whatever the plugin returned
// (possibly null - that is the plugin declining, not a failure of this call).
// On failure `error` explains and the module must be unmapped.
bool safeQuery(CascadePluginQueryFn fn, const CascadePluginDesc** out, std::string& error) {
#if defined(_MSC_VER)
    unsigned long code = 0;
    if (!callQueryGuarded(fn, out, &code)) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "0x%08lX", code);
        error = std::string(CASCADE_PLUGIN_ENTRY_NAME) +
                " raised a structured exception (code " + buf +
                ") - the plugin is faulty and was not loaded";
        return false;
    }
    return true;
#else
    try {
        *out = fn(static_cast<uint32_t>(CASCADE_PLUGIN_ABI_VERSION));
        return true;
    } catch (...) {
        // An exception escaping a C entry point is undefined behaviour that
        // we happen to be able to observe here; refuse the plugin.
        *out = nullptr;
        error = std::string(CASCADE_PLUGIN_ENTRY_NAME) +
                " threw an exception - the plugin is faulty and was not loaded";
        return false;
    }
#endif
}

// ---------------------------------------------------------------------------
// Reading what a plugin's descriptor points at
// ---------------------------------------------------------------------------

#if defined(_MSC_VER)
// The descriptor and everything it points at is memory the PLUGIN owns: a corrupt module can hand back a name that points at nothing, a
// table array that runs off the end of its page. Reading it faults in THIS program's code (validatePluginDesc, the string copies), so the
// vendor-call guard's rule - decline a fault in our own image - cannot be the filter here. This one is narrower and stands on a different
// ground: the function it guards does nothing but read plugin-provided memory and copy it into the record, so an access violation or a
// page that cannot be read IS the plugin's, whichever image the instruction is in. Nothing else is absorbed (no stack overflow, no
// illegal instruction, no C++ exception): those would be this program's bugs, and they still go to the crash handler.
bool readGuarded(void (*fn)(void*) noexcept, void* ctx) noexcept {
    __try {
        fn(ctx);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
#else
bool readGuarded(void (*fn)(void*) noexcept, void* ctx) noexcept {
    fn(ctx);   // no structured exceptions here (plugin_fault.hpp, the platform caveat)
    return true;
}
#endif

template <class F>
bool guardedRead(F&& f) noexcept {
    using Fn = std::remove_reference_t<F>;
    return readGuarded([](void* p) noexcept { (*static_cast<Fn*>(p))(); }, &f);
}

// The size of the mapped image, so the crash path can say which plugin's code a frame is in. 0 when it cannot be read (and then a crash is
// still attributed to a plugin whose call was in flight, just not by its stack).
std::size_t moduleImageSize(NativeModule m) {
#if defined(_WIN32)
    std::size_t size = 0;
    if (m == nullptr) { return 0; }
    (void)guardedRead([&] {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) { return; }
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const unsigned char*>(m) + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) { return; }
        size = nt->OptionalHeader.SizeOfImage;
    });
    return size;
#else
    (void)m;
    return 0;
#endif
}


// What the person is told for a file the host would not map: the words the check found, in the voice the other refusals use.
std::string notLoadedSentence(const ModuleCheck& c) { return "Not loaded: " + c.detail + "."; }

// Unmaps a module the host has finished with, as a guarded call into the plugin's own detach code (its DllMain runs in FreeLibrary). A
// plugin that faults there is switched off and its module is LEFT MAPPED: an unmapped image under a thread it started is a crash with no
// useful stack, and one leaked module is the lesser harm.
void releaseModule(fault::Slot* slot, NativeModule m) {
    const fault::Outcome o = fault::call(slot, fault::Entry::Unload, [&] { closeModule(m); });
    if (o == fault::Outcome::Faulted) {
        // (the PUBLIC id: the log ring is copied into every report; deep review of engine/stage4, batch A, docs/engine-stage4.md 6.31)
        diagWarnf("plugin: %s faulted while its module was being unmapped; the module is left mapped", fault::publicIdOf(slot));
    }
}

// The two facts, with its name, that say a file is still the one that was loaded: its size and its write time (0 where they cannot be read).
std::uint64_t fileSizeOf(const fs::path& p) {
    std::error_code ec;
    const std::uintmax_t n = fs::file_size(p, ec);
    return ec ? std::uint64_t{0} : static_cast<std::uint64_t>(n);
}

std::int64_t writeTimeOf(const fs::path& p) {
    std::error_code ec;
    const fs::file_time_type t = fs::last_write_time(p, ec);
    return ec ? std::int64_t{0} : static_cast<std::int64_t>(t.time_since_epoch().count());
}

std::string lowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
    }
    return s;
}

// One record's module leaves the process: what unloadAll() does for each listed plugin and releaseStaged() for each staged one.
void unmapRecord(LoadedPlugin& p) {
    if (p.loaded && p.nativeHandle != nullptr) {
        const std::string key = pluginKey(p);
        fault::Slot* slot = fault::slotFor(key);
        if (fault::isPinned(slot)) {
            // A PLUGIN THAT FAULTED, THREW OR WEDGED IS NEVER UNMAPPED: its instances were leaked (nothing calls into it again) and a
            // thread it started may still be running inside the image. One leaked module is the lesser harm; the next scan refuses to
            // map the file again while the quarantine stands.
            diagWarnf("plugin: %s is switched off, so its module is left mapped", fault::publicIdOf(slot));   // (the public id: see releaseModule)
            fault::clearModule(key);
        } else {
            marker::set(key, marker::Phase::Unload);
            releaseModule(slot, static_cast<NativeModule>(p.nativeHandle));
            fault::clearModule(key);
            marker::clear(key);
        }
    }
    p.nativeHandle = nullptr;
    p.decoder = nullptr;
    p.iqDecoder = nullptr;
    p.loaded = false;
}

// Loads and validates one candidate file. Never throws; every failure path
// produces a record with `loaded == false` and a populated `error`.
//
// THE ORDER IS THE CONTAINMENT (plugin containment P1, docs/engine-stage4.md 6.28): the gate (a plugin faulted last session, safe mode, a
// site's file that is not the bytes that were installed) and the file's own headers are judged BEFORE anything of the module runs; the
// mapping, its DllMain and the descriptor query run as guarded calls with a budget, the crash-loop marker saying `load` the whole time; and
// the descriptor is read under its own narrow guard.
LoadedPlugin loadOne(const fs::path& p, const PluginHost::LoadGate& gate) {
    LoadedPlugin rec;
    rec.path = p.string();
    const std::string leaf = p.filename().string();

    // A PLUGIN REFUSED AT LOAD IS COUNTED, ANONYMOUSLY (0.99.64,
    // core/health_events.hpp): one of "built for another ABI" and "could not be
    // loaded", never which plugin or what the loader said. A file in the plugins
    // folder that exports no plugin entry point is not counted at all - it is a
    // stray library, not a plugin that failed.
    auto refuse = [&rec](ModuleVerdict v, const std::string& sentence) {
        rec.error = sentence;
        rec.verdict = moduleVerdictWord(v);
    };

    // 1. THE GATE: a decision the host already made about this plugin. Nothing of the file is read.
    if (gate) {
        ModuleVerdict v = ModuleVerdict::Ok;
        std::string sentence;
        if (gate(leaf, v, sentence)) {
            refuse(v, sentence);
            return rec;
        }
    }
    fault::Slot* slot = fault::slotFor(leaf);
    if (fault::isQuarantined(slot)) {
        refuse(ModuleVerdict::Quarantined,
               "Not loaded: it faulted, threw an error or stopped answering earlier in this session and was switched off. RE-ENABLE it, or restart FoxSDR.");
        return rec;
    }

    // 2. THE FILE, as bytes: is it a library for this machine that exports the plugin entry point, and was it built for this plugin ABI?
    {
        const ModuleCheck c = checkModuleFile(rec.path);
        if (!c.ok()) {
            refuse(c.verdict, notLoadedSentence(c));
            // (A library that exports no plugin entry point is a stray file in the folder, not a failed load: it was never counted - the mapping
            // used to find that out - and the byte check that finds it first must not start to.)
            if (c.verdict != ModuleVerdict::NoExports && c.verdict != ModuleVerdict::NoEntry) {
                rec.loadFailure = moduleVerdictWord(c.verdict);
                health::notePluginLoadRefused(c.verdict == ModuleVerdict::WrongAbi ? health::LoadClass::Abi : health::LoadClass::Load);
            }
            return rec;
        }
    }

    // 3. THE MAPPING, with the module's DllMain inside it: a guarded call, and the marker says this plugin is in `load`.
    marker::set(leaf, marker::Phase::Load);
    NativeModule mod = kNoModule;
    std::string osError;
    unsigned long osCode = 0;
    const fault::Outcome mapped = fault::call(slot, fault::Entry::Load, [&] {
        mod = openModule(p);
        if (mod == kNoModule) { osError = lastOsError(); osCode = t_lastOsCode; }
    });
    if (mapped != fault::Outcome::Ran) {
        marker::clear(leaf);
        refuse(ModuleVerdict::Corrupt, "Not loaded: its start-up code faulted while the module was being mapped, so it was not loaded.");
        rec.loadFailure = "load-fault";
        health::notePluginLoadRefused(health::LoadClass::Load);
        return rec;
    }
    if (mod == kNoModule) {
        marker::clear(leaf);
        // ONE PLAIN SENTENCE FIRST, then what the system said (lane KM1, 0.99.121, core/plugin_load_words.hpp)
        rec.error = pluginload::loadRefusedLine(osCode, osError);
        rec.loadFailure = "os-refused";
        health::notePluginLoadRefused(health::LoadClass::Load);
        return rec;
    }

    CascadePluginQueryFn query = findEntry(mod);
    if (query == nullptr) {
        // The overwhelmingly likely cause is an unrelated DLL that happens to
        // live in the plugins directory, so say what was missing rather than
        // calling the file broken.
        rec.error = std::string("not a cascade plugin: it exports no ") +
                    CASCADE_PLUGIN_ENTRY_NAME;
        releaseModule(slot, mod);
        marker::clear(leaf);
        return rec;
    }

    const CascadePluginDesc* desc = nullptr;
    std::string queryError;
    bool queried = false;
    const fault::Outcome queryRan = fault::call(slot, fault::Entry::Load, [&] { queried = safeQuery(query, &desc, queryError); });
    if (queryRan != fault::Outcome::Ran || !queried) {
        // (safeQuery turned the plugin's fault into this refusal itself; the containment still has to hear of it.)
        if (queryRan == fault::Outcome::Ran) { fault::noteFault(slot, fault::Entry::Load, 0); }
        rec.error = queryError.empty() ? std::string("cascade_plugin_query faulted - the plugin is faulty and was not loaded") : queryError;
        rec.loadFailure = "query-fault";
        health::notePluginLoadRefused(health::LoadClass::Load);
        releaseModule(slot, mod);
        marker::clear(leaf);
        return rec;
    }

    // 4. THE DESCRIPTOR: validated and copied under the read guard - the memory it points at is the plugin's.
    PluginRejection why = PluginRejection::None;
    std::string rejection;
    const bool readable = guardedRead([&] {
        why = validatePluginDesc(desc);
        if (why != PluginRejection::None) {
            rejection = describePluginRejection(why, desc);
            return;
        }
        // Strings are COPIED, not aliased: the records outlive unloadAll(), and a
        // UI that still shows "you had plugin X loaded" after an unload must not
        // be reading a freed image.
        rec.name = desc->name;
        rec.version = desc->version;
        rec.author = desc->author;
        rec.licence = desc->licence;
        rec.capabilities = desc->capabilities;
        // Only the tables whose capability bit was DECLARED are propagated.
        // validatePluginDesc has already proven each declared bit has a usable
        // table; a table supplied without its bit is dropped here, so nothing
        // downstream can call into a facility the plugin did not claim.
        rec.decoder = (desc->capabilities & CASCADE_CAP_DECODER) != 0u
                          ? static_cast<const CascadeDecoderApi*>(
                                findCapabilityTable(desc, CASCADE_CAP_DECODER))
                          : nullptr;
        rec.iqDecoder = (desc->capabilities & CASCADE_CAP_IQ_DECODER) != 0u
                            ? static_cast<const CascadeIqDecoderApi*>(
                                  findCapabilityTable(desc, CASCADE_CAP_IQ_DECODER))
                            : nullptr;
        rec.imageDecoder = (desc->capabilities & CASCADE_CAP_IMAGE_DECODER) != 0u
                               ? static_cast<const CascadeImageDecoderApi*>(
                                     findCapabilityTable(desc, CASCADE_CAP_IMAGE_DECODER))
                               : nullptr;
        rec.imageInput = (desc->capabilities & CASCADE_CAP_IMAGE_INPUT) != 0u
                             ? cascade_plugin_image_input(desc) : nullptr;
        rec.trackSource = (desc->capabilities & CASCADE_CAP_TRACK_SOURCE) != 0u
                              ? static_cast<const CascadeTrackSourceApi*>(
                                    findCapabilityTable(desc, CASCADE_CAP_TRACK_SOURCE))
                              : nullptr;
        rec.panel = (desc->capabilities & CASCADE_CAP_PANEL) != 0u
                        ? static_cast<const CascadePanelApi*>(
                              findCapabilityTable(desc, CASCADE_CAP_PANEL))
                        : nullptr;
        rec.instrument = (desc->capabilities & CASCADE_CAP_INSTRUMENT) != 0u
                             ? static_cast<const CascadeInstrumentApi*>(
                                   findCapabilityTable(desc, CASCADE_CAP_INSTRUMENT))
                             : nullptr;
        rec.hostClient = (desc->capabilities & CASCADE_CAP_HOST_CLIENT) != 0u
                             ? static_cast<const CascadeHostClientApi*>(
                                   findCapabilityTable(desc, CASCADE_CAP_HOST_CLIENT))
                             : nullptr;
        rec.preset = (desc->capabilities & CASCADE_CAP_PRESET) != 0u
                         ? static_cast<const CascadePresetApi*>(
                               findCapabilityTable(desc, CASCADE_CAP_PRESET))
                         : nullptr;
        rec.settingsUi = (desc->capabilities & CASCADE_CAP_SETTINGS_UI) != 0u
                             ? static_cast<const CascadeSettingsUiApi*>(
                                   findCapabilityTable(desc, CASCADE_CAP_SETTINGS_UI))
                             : nullptr;
        // THE SETTINGS FORM IS READ ONCE HERE, UNDER THIS GUARD (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31). The validator checked that the
        // table's pointer and count are usable; the spec array behind them, and the strings the specs point at, are the plugin's memory too, and the engine reads them
        // when it builds the plugin's list - on the pass thread, long after the load, with no guard active and no plugin call in flight. A plugin that declares four
        // specs and keeps one (or a pointer into nowhere) took the process down there with a report that named nobody, and the same death at every launch with no
        // breaker. settingFieldsFrom is the very reader the engine will use later, so a table it cannot read to the end is a corrupt descriptor NOW: the fault is
        // caught by this guard and the module is refused. (What it builds is thrown away; the form is drawn from the table, as ever.)
        // wire-c begin: the named choices are read the same way, in the same guard (the options are the plugin's memory too).
        rec.settingChoices = (desc->capabilities & CASCADE_CAP_SETTING_CHOICES) != 0u
                                 ? static_cast<const CascadeSettingChoicesApi*>(findCapabilityTable(desc, CASCADE_CAP_SETTING_CHOICES))
                                 : nullptr;
        if (rec.settingsUi != nullptr) {
            for (const SettingField& sf : settingFieldsFrom(rec.settingsUi, rec.settingChoices)) {
                // A PASSWORD field's value is kept in the per-user protected store, not in the settings file (core/secret_vault.hpp, owner decision 16).
                if (sf.kind == CASCADE_SETTING_PASSWORD) { vault::declarePluginSecret(rec.name, sf.key); }
            }
        }
        // wire-c end
        // THE NOTICES ARE COPIED HERE, UNDER THIS GUARD, for the reason the settings form is read here: the specs and the words they point at are the plugin's
        // memory, and the host shows them long after the load (0.99.118).
        rec.noticesApi = (desc->capabilities & CASCADE_CAP_NOTICES) != 0u ? cascade_plugin_notices(desc) : nullptr;
        if (rec.noticesApi != nullptr && rec.noticesApi->structSize != static_cast<std::uint32_t>(sizeof(CascadeNoticesApi))) { rec.noticesApi = nullptr; }
        rec.notices = noticeSpecsFrom(rec.noticesApi);
        rec.basemap = (desc->capabilities & CASCADE_CAP_BASEMAP) != 0u
                          ? static_cast<const CascadeBasemapApi*>(
                                findCapabilityTable(desc, CASCADE_CAP_BASEMAP))
                          : nullptr;
        rec.trackInfo = (desc->capabilities & CASCADE_CAP_TRACK_INFO) != 0u
                            ? static_cast<const CascadeTrackInfoApi*>(
                                  findCapabilityTable(desc, CASCADE_CAP_TRACK_INFO))
                            : nullptr;
        rec.trackPhoto = (desc->capabilities & CASCADE_CAP_TRACK_PHOTO) != 0u
                             ? cascade_plugin_track_photo(desc) : nullptr;
        rec.trackExtra = (desc->capabilities & CASCADE_CAP_TRACK_EXTRA) != 0u
                             ? cascade_plugin_track_extra(desc) : nullptr;
        rec.audioOut = (desc->capabilities & CASCADE_CAP_AUDIO_OUT) != 0u
                           ? static_cast<const CascadeAudioOutApi*>(
                                 findCapabilityTable(desc, CASCADE_CAP_AUDIO_OUT))
                           : nullptr;
        rec.audioProcessor = (desc->capabilities & CASCADE_CAP_AUDIO_PROCESSOR) != 0u
                                 ? static_cast<const CascadeAudioProcessorApi*>(
                                       findCapabilityTable(desc, CASCADE_CAP_AUDIO_PROCESSOR))
                                 : nullptr;
        rec.txAudio = (desc->capabilities & CASCADE_CAP_TX_AUDIO) != 0u
                          ? static_cast<const CascadeTxAudioApi*>(
                                findCapabilityTable(desc, CASCADE_CAP_TX_AUDIO))
                          : nullptr;
    });
    if (!readable) {
        // The descriptor read faulted: the plugin handed back a pointer that points at nothing. Whatever was copied is thrown away.
        rec = LoadedPlugin{};
        rec.path = p.string();
        refuse(ModuleVerdict::Corrupt, "Not loaded: its descriptor points at memory that cannot be read, so the module is damaged or was not built for this program.");
        rec.loadFailure = "corrupt";
        health::notePluginLoadRefused(health::LoadClass::Load);
        releaseModule(slot, mod);
        marker::clear(leaf);
        return rec;
    }
    if (why != PluginRejection::None) {
        rec.error = rejection;
        // "Built for another ABI" is three ways of saying the same thing from here: a
        // descriptor that says so, a descriptor of another size, and - the common
        // one, what every plugin built for an OLDER host answers - a query that
        // returns null for a host version it does not know.
        const bool otherAbi = why == PluginRejection::AbiVersionMismatch || why == PluginRejection::NullDescriptor ||
                              why == PluginRejection::DescStructSizeMismatch;
        rec.loadFailure = otherAbi ? "wrong-abi" : "bad-descriptor";
        health::notePluginLoadRefused(otherAbi ? health::LoadClass::Abi : health::LoadClass::Load);
        // A refused plugin does not get to stay in the address space: its
        // DllMain already ran, but leaving it mapped would also leave its
        // static initialisers, threads and hooks alive for no benefit.
        releaseModule(slot, mod);
        marker::clear(leaf);
        return rec;
    }

    rec.nativeHandle = static_cast<void*>(mod);
    rec.loaded = true;
    // Out of the `load` phase: mapped and valid, with no instance yet. The slot stays (idle), so that a crash whose stack passes through this
    // module can still be blamed on it; scan() fills in its version and origin. (From here its instances set their own phases.)
    marker::set(leaf, marker::Phase::Idle);
    return rec;
}

bool isNonEmpty(const char* s) { return s != nullptr && s[0] != '\0'; }

// A rate an IQ decoder may legally ask for: 0 ("any rate") or inside the
// range the host's own DSP chain can be driven at.
//
// Written as a positive test (>= min && <= max) rather than as a negation,
// because the negation would ACCEPT NaN: every comparison against NaN is
// false, so "reject if r < min || r > max" lets a NaN straight through and
// into a divisor on the DSP thread. Infinity is excluded by the same
// comparisons. This is the whole reason the check is a named function.
bool iqRateOk(double r) {
    if (r == 0.0) {
        return true;
    }
    return r >= CASCADE_IQ_RATE_MIN_HZ && r <= CASCADE_IQ_RATE_MAX_HZ;
}

// The audio equivalent, for the ABI 3 image decoder, whose rates are doubles
// even when it asks for an audio stream. Positive test for the NaN reason
// documented on iqRateOk - the negation would accept NaN.
bool audioRateOk(double r) {
    if (r == 0.0) {
        return true;
    }
    return r >= static_cast<double>(CASCADE_AUDIO_RATE_MIN_HZ) &&
           r <= static_cast<double>(CASCADE_AUDIO_RATE_MAX_HZ);
}

}  // namespace

// ---------------------------------------------------------------------------
// Validation - pure, and the only place the compatibility policy lives
// ---------------------------------------------------------------------------

PluginRejection validatePluginDesc(const CascadePluginDesc* desc) {
    if (desc == nullptr) {
        return PluginRejection::NullDescriptor;
    }
    // Frozen-offset fields first (see the header's note on check order).
    if (desc->abiVersion != static_cast<uint32_t>(CASCADE_PLUGIN_ABI_VERSION)) {
        return PluginRejection::AbiVersionMismatch;
    }
    if (desc->structSize != static_cast<uint32_t>(sizeof(CascadePluginDesc))) {
        return PluginRejection::DescStructSizeMismatch;
    }
    // Only now is the rest of the struct known to be laid out as we expect.
    if (!isNonEmpty(desc->name)) {
        return PluginRejection::MissingName;
    }
    if (!isNonEmpty(desc->version)) {
        return PluginRejection::MissingVersion;
    }
    if (desc->author == nullptr) {
        return PluginRejection::MissingAuthor;
    }
    if (!isNonEmpty(desc->licence)) {
        return PluginRejection::MissingLicence;
    }
    if (desc->capabilities == 0u) {
        return PluginRejection::NoCapabilities;
    }
    if (desc->capabilityCount == 0u || desc->capabilityCount > kMaxCapabilityEntries) {
        return PluginRejection::CapabilityCountOutOfRange;
    }
    if (desc->capabilityTables == nullptr) {
        return PluginRejection::MissingCapabilityTables;
    }

    // CAPABILITY-WORD SANITY (plugin containment P1). The word says which tables the plugin has; the entries are where they are, and the two
    // must agree before any table is read: two entries for one declared capability are ambiguous (the accessor would take the first; a
    // corrupt module could put its good table first and a different one second) - refused. (An entry that names no capability, or two, is
    // skipped as the ABI says - the accessor ignores it. The entry's own tableSize stays ADVISORY, as it always was: the table's own
    // structSize, checked below before anything else in it is read, is the size the host trusts; tests/test_plugin_api.cpp holds that.)
    {
        const std::uint32_t n = std::min(desc->capabilityCount, kMaxCapabilityEntries);
        for (std::uint32_t bit = 1u; bit != 0u; bit <<= 1) {
            if ((desc->capabilities & bit) == 0u) { continue; }
            unsigned claims = 0;
            for (std::uint32_t i = 0; i < n; ++i) {
                const CascadeCapabilityEntry& e = desc->capabilityTables[i];
                if (e.capability == bit && e.table != nullptr) { ++claims; }
            }
            if (claims > 1) { return PluginRejection::DuplicateCapabilityTable; }
        }
    }

    // ABI 3: unknown capability bits are IGNORED, not refused. The host reads
    // only tables it recognises and never dereferences one it does not, so a
    // plugin built for a later host is usable here for whatever it has in
    // common. What is NOT acceptable is a plugin that provides this host
    // nothing at all, which is caught by `usable` at the end.
    unsigned usable = 0;

    // One block per capability bit, each self-contained: a plugin may declare
    // any combination, and a table is examined only when its bit is set. The
    // checks inside a block run table-size FIRST for the same reason
    // abiVersion runs first at descriptor level - until the size agrees, the
    // remaining fields are at offsets this host has not confirmed.
    if ((desc->capabilities & CASCADE_CAP_DECODER) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_DECODER);
        if (raw == nullptr) {
            return PluginRejection::MissingDecoderApi;
        }
        const auto* d = static_cast<const CascadeDecoderApi*>(raw);
        if (d->structSize != static_cast<uint32_t>(sizeof(CascadeDecoderApi))) {
            return PluginRejection::DecoderStructSizeMismatch;
        }
        if (d->requiredRateHz != 0u && (d->requiredRateHz < CASCADE_AUDIO_RATE_MIN_HZ ||
                                        d->requiredRateHz > CASCADE_AUDIO_RATE_MAX_HZ)) {
            return PluginRejection::DecoderRateOutOfRange;
        }
        if (d->create == nullptr || d->process == nullptr || d->poll_text == nullptr ||
            d->destroy == nullptr) {
            return PluginRejection::MissingDecoderFunction;
        }
        ++usable;
    }

    if ((desc->capabilities & CASCADE_CAP_IQ_DECODER) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_IQ_DECODER);
        if (raw == nullptr) {
            return PluginRejection::MissingIqDecoderApi;
        }
        const auto* q = static_cast<const CascadeIqDecoderApi*>(raw);
        if (q->structSize != static_cast<uint32_t>(sizeof(CascadeIqDecoderApi))) {
            return PluginRejection::IqDecoderStructSizeMismatch;
        }
        if (!iqRateOk(q->requiredRateHz) || !iqRateOk(q->preferredRateHz)) {
            return PluginRejection::IqDecoderRateOutOfRange;
        }
        // retune is DELIBERATELY absent from this list: the ABI makes it
        // optional and the host null-checks it at every call site. Every
        // other pointer is mandatory.
        if (q->create == nullptr || q->process == nullptr || q->poll_text == nullptr ||
            q->destroy == nullptr) {
            return PluginRejection::MissingIqDecoderFunction;
        }
        ++usable;
    }

    if ((desc->capabilities & CASCADE_CAP_IMAGE_DECODER) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_IMAGE_DECODER);
        if (raw == nullptr) {
            return PluginRejection::MissingImageDecoderApi;
        }
        const auto* im = static_cast<const CascadeImageDecoderApi*>(raw);
        if (im->structSize != static_cast<uint32_t>(sizeof(CascadeImageDecoderApi))) {
            return PluginRejection::ImageDecoderStructSizeMismatch;
        }
        if (im->inputKind != CASCADE_INPUT_AUDIO && im->inputKind != CASCADE_INPUT_IQ) {
            return PluginRejection::ImageDecoderBadInputKind;
        }
        // The rate bounds depend on which stream it asked for: an SSTV decoder
        // wanting 44.1 kHz of audio and an LRPT decoder wanting 140 kS/s of
        // I/Q are both legitimate, and checking one against the other's range
        // would reject a correct plugin.
        const bool rateOk = (im->inputKind == CASCADE_INPUT_IQ)
                                ? (iqRateOk(im->requiredRateHz) && iqRateOk(im->preferredRateHz))
                                : (audioRateOk(im->requiredRateHz) &&
                                   audioRateOk(im->preferredRateHz));
        if (!rateOk) {
            return PluginRejection::ImageDecoderRateOutOfRange;
        }
        if (im->create == nullptr || im->process == nullptr || im->poll_image == nullptr ||
            im->release_image == nullptr || im->poll_text == nullptr || im->destroy == nullptr) {
            return PluginRejection::MissingImageDecoderFunction;
        }
        ++usable;
    }

    // Optional input for the primary image decoder's dashboard.
    if ((desc->capabilities & CASCADE_CAP_IMAGE_INPUT) != 0u) {
        const auto* input = cascade_plugin_image_input(desc);
        if (input == nullptr) { return PluginRejection::MissingImageInputApi; }
        if (input->structSize != sizeof(CascadeImageInputApi)) {
            return PluginRejection::ImageInputStructSizeMismatch;
        }
        if (input->press == nullptr) { return PluginRejection::MissingImageInputFunction; }
        if ((desc->capabilities & CASCADE_CAP_IMAGE_DECODER) == 0u) {
            return PluginRejection::ImageInputNeedsDecoder;
        }
    }

    // A source of things to draw on the map. No rate to check: it is not fed
    // a signal, which is exactly why a satellite tracker can be a plugin.
    if ((desc->capabilities & CASCADE_CAP_TRACK_SOURCE) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_TRACK_SOURCE);
        if (raw == nullptr) {
            return PluginRejection::MissingTrackSourceApi;
        }
        const auto* t = static_cast<const CascadeTrackSourceApi*>(raw);
        if (t->structSize != static_cast<uint32_t>(sizeof(CascadeTrackSourceApi))) {
            return PluginRejection::TrackSourceStructSizeMismatch;
        }
        // poll_paths is DELIBERATELY absent from this list: most sources have
        // no polylines, the ABI makes it optional, and the host null-checks it
        // at the call site.
        if (t->create == nullptr || t->poll_tracks == nullptr || t->destroy == nullptr) {
            return PluginRejection::MissingTrackSourceFunction;
        }
        ++usable;
    }

    if ((desc->capabilities & CASCADE_CAP_PANEL) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_PANEL);
        if (raw == nullptr) {
            return PluginRejection::MissingPanelApi;
        }
        const auto* p = static_cast<const CascadePanelApi*>(raw);
        if (p->structSize != static_cast<uint32_t>(sizeof(CascadePanelApi))) {
            return PluginRejection::PanelStructSizeMismatch;
        }
        if (p->create == nullptr || p->columns == nullptr || p->poll_rows == nullptr ||
            p->destroy == nullptr) {
            return PluginRejection::MissingPanelFunction;
        }
        // The title is what the window is CALLED. An empty one would give the
        // user an anonymous window they cannot identify among several.
        if (!isNonEmpty(p->title)) {
            return PluginRejection::MissingPanelFunction;
        }
        ++usable;
    }

    if ((desc->capabilities & CASCADE_CAP_INSTRUMENT) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_INSTRUMENT);
        if (raw == nullptr) {
            return PluginRejection::MissingInstrumentApi;
        }
        const auto* in = static_cast<const CascadeInstrumentApi*>(raw);
        if (in->structSize != static_cast<uint32_t>(sizeof(CascadeInstrumentApi))) {
            return PluginRejection::InstrumentStructSizeMismatch;
        }
        if (in->create == nullptr || in->poll_state == nullptr || in->destroy == nullptr) {
            return PluginRejection::MissingInstrumentFunction;
        }
        if (!isNonEmpty(in->title)) {
            return PluginRejection::MissingInstrumentFunction;
        }
        // The memory feed is optional as a PAIR. Half of it would be a table
        // the host cannot shape, or rows it cannot ask for.
        if ((in->columns == nullptr) != (in->poll_rows == nullptr)) {
            return PluginRejection::InstrumentHalfMemory;
        }
        // The kind is NOT range-checked: a kind this host has no face for is
        // drawn as a plain readout, so a plugin built for a newer host still
        // shows its figures here.
        ++usable;
    }

    if ((desc->capabilities & CASCADE_CAP_AUDIO_OUT) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_AUDIO_OUT);
        if (raw == nullptr) {
            return PluginRejection::MissingAudioOutApi;
        }
        const auto* a = static_cast<const CascadeAudioOutApi*>(raw);
        if (a->structSize != static_cast<uint32_t>(sizeof(CascadeAudioOutApi))) {
            return PluginRejection::AudioOutStructSizeMismatch;
        }
        // 0 is NOT "any rate" here, unlike every consuming table above. The
        // host has to resample this stream to its device rate, and it cannot
        // do that from a rate the plugin declined to state - see
        // CascadeAudioOutApi. Refusing at load time means the author is told;
        // accepting would mean a broadcast played back at the wrong pitch.
        if (a->sampleRateHz < CASCADE_AUDIO_RATE_MIN_HZ ||
            a->sampleRateHz > CASCADE_AUDIO_RATE_MAX_HZ) {
            return PluginRejection::AudioOutBadRate;
        }
        if (a->channels != 1u && a->channels != 2u) {
            return PluginRejection::AudioOutBadChannels;
        }
        if (a->pull == nullptr || a->active == nullptr) {
            return PluginRejection::MissingAudioOutFunction;
        }
        // NOT counted toward `usable`, and for a stronger reason than the host
        // client and the preset tables: this capability has no create() and
        // rides on a decoder instance, so a plugin declaring ONLY this one has
        // no instance for the host to pull from and could never make a sound.
        // Counting it would load a plugin that is silent by construction and
        // let it look like a working audio source.
    }

    // HOST API LEVEL 2: audio to TRANSMIT. Checked like the audio-out table it is
    // modelled on - table size first - with the differences that matter for a
    // table that can put a signal on the air: the rate is exactly the one this
    // host's modulator runs at (48000, not a range), the channel count is exactly
    // one, the reserved word is zero, and a plugin with no decoder to ride on is
    // refused with that reason rather than loaded and silent.
    if ((desc->capabilities & CASCADE_CAP_TX_AUDIO) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_TX_AUDIO);
        if (raw == nullptr) {
            return PluginRejection::MissingTxAudioApi;
        }
        const auto* t = static_cast<const CascadeTxAudioApi*>(raw);
        if (t->structSize != static_cast<uint32_t>(sizeof(CascadeTxAudioApi))) {
            return PluginRejection::TxAudioStructSizeMismatch;
        }
        if (t->sampleRateHz != kTxAudioRateHz) {
            return PluginRejection::TxAudioBadRate;
        }
        if (t->channels != 1u) {
            return PluginRejection::TxAudioBadChannels;
        }
        // Reserved means reserved: a future flag this host cannot honour must not be
        // silently ignored on a table that can key a transmitter.
        if (t->flags != 0u) {
            return PluginRejection::TxAudioReservedNotZero;
        }
        if (t->pull == nullptr || t->active == nullptr) {
            return PluginRejection::MissingTxAudioFunction;
        }
        // The handle pull() and active() are called with is a decoder instance's; with
        // no decoder capability there is no instance, and the host would never call
        // either. Said at load, so the author is told, rather than discovered as a
        // transmitter that never answers.
        constexpr std::uint32_t kDecoderBits =
            CASCADE_CAP_DECODER | CASCADE_CAP_IQ_DECODER | CASCADE_CAP_IMAGE_DECODER;
        if ((desc->capabilities & kDecoderBits) == 0u) {
            return PluginRejection::TxAudioNeedsDecoder;
        }
        // NOT counted toward `usable` for the reason AUDIO_OUT is not: it has no
        // create() of its own, so on its own it provides nothing the host can drive.
    }

    // HOST API LEVEL 1: an in-chain audio processor. Checked exactly like the
    // decoder tables - size first, then every mandatory pointer - and counted
    // toward `usable`: transforming the audio the user hears is a job on its
    // own, unlike a preset or the host-client permission.
    if ((desc->capabilities & CASCADE_CAP_AUDIO_PROCESSOR) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_AUDIO_PROCESSOR);
        if (raw == nullptr) {
            return PluginRejection::MissingAudioProcessorApi;
        }
        const auto* a = static_cast<const CascadeAudioProcessorApi*>(raw);
        if (a->structSize != static_cast<uint32_t>(sizeof(CascadeAudioProcessorApi))) {
            return PluginRejection::AudioProcessorStructSizeMismatch;
        }
        if (a->create == nullptr || a->process == nullptr || a->destroy == nullptr ||
            !isNonEmpty(a->title)) {
            return PluginRejection::MissingAudioProcessorFunction;
        }
        // Reserved means reserved: a future flag this host cannot honour must
        // not be silently ignored on a table that rewrites what the user hears.
        if (a->flags != 0u) {
            return PluginRejection::AudioProcessorReservedNotZero;
        }
        ++usable;
    }

    if ((desc->capabilities & CASCADE_CAP_HOST_CLIENT) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_HOST_CLIENT);
        if (raw == nullptr) {
            return PluginRejection::MissingHostClientApi;
        }
        const auto* h = static_cast<const CascadeHostClientApi*>(raw);
        if (h->structSize != static_cast<uint32_t>(sizeof(CascadeHostClientApi))) {
            return PluginRejection::HostClientStructSizeMismatch;
        }
        if (h->attach == nullptr) {
            return PluginRejection::MissingHostClientFunction;
        }
        // NOT counted toward `usable`. Being able to ask the host for things
        // is not, on its own, doing anything for the user: a plugin that only
        // declares this contributes no decode, no map target and no window.
        // Counting it would let an empty plugin load and look functional.
    }

    if ((desc->capabilities & CASCADE_CAP_PRESET) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_PRESET);
        if (raw == nullptr) {
            return PluginRejection::MissingPresetApi;
        }
        const auto* p = static_cast<const CascadePresetApi*>(raw);
        if (p->structSize != static_cast<uint32_t>(sizeof(CascadePresetApi))) {
            return PluginRejection::PresetStructSizeMismatch;
        }
        if (p->count == nullptr || p->get == nullptr) {
            return PluginRejection::MissingPresetFunction;
        }
        // NOT counted toward `usable`, for the same reason as the host client:
        // telling the user where to tune is not, by itself, decoding anything.
        // A plugin offering only presets would load and look like a decoder.
    }

    if ((desc->capabilities & CASCADE_CAP_SETTINGS_UI) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_SETTINGS_UI);
        if (raw == nullptr) {
            return PluginRejection::MissingSettingsUiApi;
        }
        const auto* s = static_cast<const CascadeSettingsUiApi*>(raw);
        if (s->structSize != static_cast<uint32_t>(sizeof(CascadeSettingsUiApi))) {
            return PluginRejection::SettingsUiStructSizeMismatch;
        }
        // The TABLE must be usable; its ENTRIES are forgiven one by one when
        // the form is drawn (core/plugin_settings_ui.hpp) - an entry of a
        // later host's size or kind is skipped there, not refused here, so a
        // plugin built for a newer host still loads and shows what this host
        // can draw.
        if (s->specs == nullptr || s->count == 0u || s->count > CASCADE_MAX_SETTING_SPECS) {
            return PluginRejection::SettingsUiBadTable;
        }
        // NOT counted toward `usable`: a form for settings is not, on its
        // own, doing anything for the user - the same reason as presets.
    }

    // wire-c begin: named choices for settings fields (0.99.109). Not counted toward `usable`, like the form itself.
    if ((desc->capabilities & CASCADE_CAP_SETTING_CHOICES) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_SETTING_CHOICES);
        if (raw == nullptr) {
            return PluginRejection::MissingSettingChoicesApi;
        }
        const auto* c = static_cast<const CascadeSettingChoicesApi*>(raw);
        if (c->structSize != static_cast<uint32_t>(sizeof(CascadeSettingChoicesApi))) {
            return PluginRejection::SettingChoicesStructSizeMismatch;
        }
        if (c->choices == nullptr || c->count == 0u || c->count > CASCADE_MAX_SETTING_CHOICE_LISTS) {
            return PluginRejection::SettingChoicesBadTable;
        }
    }
    // wire-c end

    // NOTICES (0.99.118): the host shows them and passes the answer back. Checked like the settings form - the table here, its entries one by one when they are
    // copied (core/plugin_notices.cpp) - and, like it, not counted toward `usable`: a notice is not, on its own, doing anything for the user.
    if ((desc->capabilities & CASCADE_CAP_NOTICES) != 0u) {
        const auto* n = cascade_plugin_notices(desc);
        if (n == nullptr) { return PluginRejection::MissingNoticesApi; }
        if (n->structSize != static_cast<uint32_t>(sizeof(CascadeNoticesApi))) { return PluginRejection::NoticesStructSizeMismatch; }
        if (n->notices == nullptr || n->count == 0u || n->count > CASCADE_MAX_NOTICES || n->get_state == nullptr || n->answer == nullptr) {
            return PluginRejection::NoticesBadTable;
        }
    }

    if ((desc->capabilities & CASCADE_CAP_BASEMAP) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_BASEMAP);
        if (raw == nullptr) {
            return PluginRejection::MissingBasemapApi;
        }
        const auto* b = static_cast<const CascadeBasemapApi*>(raw);
        if (b->structSize != static_cast<uint32_t>(sizeof(CascadeBasemapApi))) {
            return PluginRejection::BasemapStructSizeMismatch;
        }
        if (b->create == nullptr || b->get_tile == nullptr || b->release_tile == nullptr ||
            b->poll_text == nullptr || b->destroy == nullptr) {
            return PluginRejection::MissingBasemapFunction;
        }
        // REFUSED WITHOUT ATTRIBUTION, and this is the one string in the whole
        // ABI whose absence is fatal rather than cosmetic. Map imagery is
        // overwhelmingly OpenStreetMap-derived and therefore ODbL, which
        // REQUIRES attribution; a basemap that could omit it would quietly put
        // the user in breach. Putting imagery in a plugin is what keeps that
        // obligation attached to whoever supplies the tiles, so the host will
        // not draw a basemap it cannot credit.
        if (!isNonEmpty(b->attribution)) {
            return PluginRejection::MissingBasemapAttribution;
        }
        if (b->tileSize < 64u || b->tileSize > CASCADE_TILE_SIZE_MAX ||
            b->maxZoom < b->minZoom || b->maxZoom > 24u) {
            return PluginRejection::BasemapBadTileSize;
        }
        ++usable;
    }

    if ((desc->capabilities & CASCADE_CAP_TRACK_INFO) != 0u) {
        const void* raw = findCapabilityTable(desc, CASCADE_CAP_TRACK_INFO);
        if (raw == nullptr) {
            return PluginRejection::MissingTrackInfoApi;
        }
        const auto* t = static_cast<const CascadeTrackInfoApi*>(raw);
        if (t->structSize != static_cast<uint32_t>(sizeof(CascadeTrackInfoApi))) {
            return PluginRejection::TrackInfoStructSizeMismatch;
        }
        if (t->create == nullptr || t->get_info == nullptr || t->release_info == nullptr ||
            t->poll_text == nullptr || t->destroy == nullptr) {
            return PluginRejection::MissingTrackInfoFunction;
        }
        // Counted toward `usable`: enriching the targets on the map is a real
        // job on its own, unlike a preset (which only points at one) or the
        // host-client table (which is a permission, not a function).
        ++usable;
    }

    // Photos ride on the track-info instance (0.99.98), so like image input
    // they are not counted toward `usable` and are refused on their own.
    if ((desc->capabilities & CASCADE_CAP_TRACK_PHOTO) != 0u) {
        const auto* ph = cascade_plugin_track_photo(desc);
        if (ph == nullptr) { return PluginRejection::MissingTrackPhotoApi; }
        if (ph->structSize != static_cast<uint32_t>(sizeof(CascadeTrackPhotoApi))) {
            return PluginRejection::TrackPhotoStructSizeMismatch;
        }
        if (ph->get_photo == nullptr || ph->release_photo == nullptr ||
            ph->forget_photo == nullptr) {
            return PluginRejection::MissingTrackPhotoFunction;
        }
        if ((desc->capabilities & CASCADE_CAP_TRACK_INFO) == 0u) {
            return PluginRejection::TrackPhotoNeedsTrackInfo;
        }
    }

    // The track source's extra facts (0.99.121) ride on the track source's instance, so like photos they are not counted toward `usable`
    // and are refused on their own.
    if ((desc->capabilities & CASCADE_CAP_TRACK_EXTRA) != 0u) {
        const auto* x = cascade_plugin_track_extra(desc);
        if (x == nullptr) { return PluginRejection::MissingTrackExtraApi; }
        if (x->structSize != static_cast<uint32_t>(sizeof(CascadeTrackExtraApi))) {
            return PluginRejection::TrackExtraStructSizeMismatch;
        }
        if (x->poll_extras == nullptr) { return PluginRejection::MissingTrackExtraFunction; }
        if ((desc->capabilities & CASCADE_CAP_TRACK_SOURCE) == 0u) {
            return PluginRejection::TrackExtraNeedsTrackSource;
        }
    }

    // Every bit it declared is one this host has never heard of. Loading it
    // would put a plugin in the list that can never do anything, so say what
    // is actually wrong instead: it was built for a host newer than this one.
    if (usable == 0) {
        return PluginRejection::NoUsableCapability;
    }
    return PluginRejection::None;
}

const char* pluginRejectionMessage(PluginRejection r) {
    switch (r) {
        case PluginRejection::None:
            return "accepted";
        case PluginRejection::NullDescriptor:
            return "the plugin declined this host version (its query returned null)";
        case PluginRejection::AbiVersionMismatch:
            return "built against a different plugin ABI version";
        case PluginRejection::DescStructSizeMismatch:
            return "plugin descriptor size does not match this host's";
        case PluginRejection::ReservedNotZero:
            // Retained so the enum stays stable for callers; ABI 3 removed the
            // reserved field, so nothing produces this any more.
            return "reserved descriptor field is not zero";
        case PluginRejection::CapabilityCountOutOfRange:
            return "descriptor declares an implausible number of capability tables";
        case PluginRejection::MissingCapabilityTables:
            return "descriptor declares capabilities but supplies no capability table";
        case PluginRejection::NoUsableCapability:
            return "every capability it declares is one this host does not know - it was "
                   "built for a newer version of FoxSDR";
        case PluginRejection::MissingImageDecoderApi:
            return "declares CASCADE_CAP_IMAGE_DECODER but supplies no image decoder table";
        case PluginRejection::DuplicateCapabilityTable:
            return "descriptor supplies two tables for one capability";
        case PluginRejection::MissingImageInputApi:
            return "declares CASCADE_CAP_IMAGE_INPUT but supplies no image input table";
        case PluginRejection::ImageInputStructSizeMismatch:
            return "image input table size does not match this host";
        case PluginRejection::MissingImageInputFunction:
            return "image input table has no press callback";
        case PluginRejection::ImageInputNeedsDecoder:
            return "image input requires an image decoder";
        case PluginRejection::MissingTrackPhotoApi:
            return "declares CASCADE_CAP_TRACK_PHOTO but supplies no table";
        case PluginRejection::TrackPhotoStructSizeMismatch:
            return "track-photo table size does not match this host's";
        case PluginRejection::MissingTrackPhotoFunction:
            return "track-photo table has a null function pointer";
        case PluginRejection::MissingSettingChoicesApi:
            return "declares CASCADE_CAP_SETTING_CHOICES but supplies no table";
        case PluginRejection::SettingChoicesStructSizeMismatch:
            return "named-choices table size does not match this host's";
        case PluginRejection::SettingChoicesBadTable:
            return "named-choices table has no entries, too many, or a null entry list";
        case PluginRejection::MissingNoticesApi:
            return "declares CASCADE_CAP_NOTICES but supplies no table";
        case PluginRejection::NoticesStructSizeMismatch:
            return "notices table size does not match this host's";
        case PluginRejection::NoticesBadTable:
            return "notices table has no entries, too many, a null entry list or a null function pointer";
        case PluginRejection::TrackPhotoNeedsTrackInfo:
            return "track photos require CASCADE_CAP_TRACK_INFO, whose instance they use";
        case PluginRejection::MissingTrackExtraApi:
            return "declares CASCADE_CAP_TRACK_EXTRA but supplies no table";
        case PluginRejection::TrackExtraStructSizeMismatch:
            return "track-extra table size does not match this host's";
        case PluginRejection::MissingTrackExtraFunction:
            return "track-extra table has a null poll_extras";
        case PluginRejection::TrackExtraNeedsTrackSource:
            return "track extras require CASCADE_CAP_TRACK_SOURCE, whose instance they use";
        case PluginRejection::ImageDecoderStructSizeMismatch:
            return "image decoder table size does not match this host's";
        case PluginRejection::ImageDecoderBadInputKind:
            return "image decoder declares neither audio nor IQ input";
        case PluginRejection::ImageDecoderRateOutOfRange:
            return "image decoder asks for a sample rate this host cannot deliver";
        case PluginRejection::MissingImageDecoderFunction:
            return "image decoder table has a null function pointer";
        case PluginRejection::MissingTrackSourceApi:
            return "declares CASCADE_CAP_TRACK_SOURCE but supplies no track table";
        case PluginRejection::TrackSourceStructSizeMismatch:
            return "track source table size does not match this host's";
        case PluginRejection::MissingTrackSourceFunction:
            return "track source table has a null function pointer";
        case PluginRejection::MissingPanelApi:
            return "declares CASCADE_CAP_PANEL but supplies no panel table";
        case PluginRejection::PanelStructSizeMismatch:
            return "panel table size does not match this host's";
        case PluginRejection::PanelBadColumnCount:
            return "panel declares an impossible number of columns";
        case PluginRejection::MissingPanelFunction:
            return "panel table has a null function pointer or no window title";
        case PluginRejection::MissingInstrumentApi:
            return "declares CASCADE_CAP_INSTRUMENT but supplies no instrument table";
        case PluginRejection::InstrumentStructSizeMismatch:
            return "instrument table size does not match this host's";
        case PluginRejection::MissingInstrumentFunction:
            return "instrument table has a null function pointer or no window title";
        case PluginRejection::InstrumentHalfMemory:
            return "instrument supplies only one of columns and poll_rows";
        case PluginRejection::MissingAudioOutApi:
            return "declares CASCADE_CAP_AUDIO_OUT but supplies no audio table";
        case PluginRejection::AudioOutStructSizeMismatch:
            return "audio-out table size does not match this host's";
        case PluginRejection::AudioOutBadRate:
            return "audio-out declares no usable sample rate for the audio it produces";
        case PluginRejection::AudioOutBadChannels:
            return "audio-out declares neither mono nor stereo";
        case PluginRejection::MissingAudioOutFunction:
            return "audio-out table has a null function pointer";
        case PluginRejection::MissingTxAudioApi:
            return "declares CASCADE_CAP_TX_AUDIO but supplies no transmit-audio table";
        case PluginRejection::TxAudioStructSizeMismatch:
            return "transmit-audio table size does not match this host's";
        case PluginRejection::TxAudioBadRate:
            return "transmit-audio declares a sample rate this host does not take (48000 Hz only)";
        case PluginRejection::TxAudioBadChannels:
            return "transmit-audio declares a channel count this host does not take (mono only)";
        case PluginRejection::TxAudioReservedNotZero:
            return "transmit-audio sets reserved flags this host does not understand";
        case PluginRejection::MissingTxAudioFunction:
            return "transmit-audio table has a null function pointer";
        case PluginRejection::TxAudioNeedsDecoder:
            return "declares CASCADE_CAP_TX_AUDIO but no decoder capability for it to ride on "
                   "(CASCADE_CAP_DECODER, CASCADE_CAP_IQ_DECODER or CASCADE_CAP_IMAGE_DECODER)";
        case PluginRejection::MissingAudioProcessorApi:
            return "declares CASCADE_CAP_AUDIO_PROCESSOR but supplies no processor table";
        case PluginRejection::AudioProcessorStructSizeMismatch:
            return "audio processor table size does not match this host's";
        case PluginRejection::MissingAudioProcessorFunction:
            return "audio processor table has a null function pointer or no title";
        case PluginRejection::AudioProcessorReservedNotZero:
            return "audio processor sets reserved flags this host does not understand";
        case PluginRejection::MissingHostClientApi:
            return "declares CASCADE_CAP_HOST_CLIENT but supplies no table";
        case PluginRejection::HostClientStructSizeMismatch:
            return "host-client table size does not match this host's";
        case PluginRejection::MissingHostClientFunction:
            return "host-client table has a null attach pointer";
        case PluginRejection::MissingSettingsUiApi:
            return "declares CASCADE_CAP_SETTINGS_UI but supplies no table";
        case PluginRejection::SettingsUiStructSizeMismatch:
            return "settings form table size does not match this host's";
        case PluginRejection::SettingsUiBadTable:
            return "settings form table has no entries, too many, or a null entry list";
        case PluginRejection::MissingPresetApi:
            return "declares CASCADE_CAP_PRESET but supplies no table";
        case PluginRejection::PresetStructSizeMismatch:
            return "preset table size does not match this host's";
        case PluginRejection::MissingPresetFunction:
            return "preset table has a null function pointer";
        case PluginRejection::MissingBasemapApi:
            return "declares CASCADE_CAP_BASEMAP but supplies no table";
        case PluginRejection::BasemapStructSizeMismatch:
            return "basemap table size does not match this host's";
        case PluginRejection::MissingBasemapFunction:
            return "basemap table has a null function pointer";
        case PluginRejection::MissingBasemapAttribution:
            return "basemap supplies no attribution string, which map imagery "
                   "licences require";
        case PluginRejection::BasemapBadTileSize:
            return "basemap declares an unusable tile size or zoom range";
        case PluginRejection::MissingTrackInfoApi:
            return "declares CASCADE_CAP_TRACK_INFO but supplies no table";
        case PluginRejection::TrackInfoStructSizeMismatch:
            return "track-info table size does not match this host's";
        case PluginRejection::MissingTrackInfoFunction:
            return "track-info table has a null function pointer";
        case PluginRejection::MissingName:
            return "descriptor has no name";
        case PluginRejection::MissingVersion:
            return "descriptor has no version string";
        case PluginRejection::MissingAuthor:
            return "descriptor has a null author (use \"\" if unknown)";
        case PluginRejection::MissingLicence:
            return "descriptor declares no licence, which this host requires";
        case PluginRejection::NoCapabilities:
            return "descriptor declares no capabilities";
        case PluginRejection::UnknownCapability:
            return "descriptor declares a capability this host does not know";
        case PluginRejection::MissingDecoderApi:
            return "declares CASCADE_CAP_DECODER but supplies no decoder table";
        case PluginRejection::DecoderStructSizeMismatch:
            return "decoder table size does not match this host's";
        case PluginRejection::DecoderRateOutOfRange:
            return "decoder requests an implausible audio sample rate";
        case PluginRejection::MissingDecoderFunction:
            return "decoder table has a null function pointer";
        case PluginRejection::MissingIqDecoderApi:
            return "declares CASCADE_CAP_IQ_DECODER but supplies no IQ decoder table";
        case PluginRejection::IqDecoderStructSizeMismatch:
            return "IQ decoder table size does not match this host's";
        case PluginRejection::IqDecoderRateOutOfRange:
            return "IQ decoder requests a sample rate this host cannot deliver";
        case PluginRejection::MissingIqDecoderFunction:
            return "IQ decoder table has a null function pointer (only retune may be null)";
    }
    return "unknown rejection";
}

std::string describePluginRejection(PluginRejection r, const CascadePluginDesc* desc) {
    std::string s = pluginRejectionMessage(r);
    if (desc == nullptr) {
        return s;
    }
    switch (r) {
        case PluginRejection::AbiVersionMismatch:
            // BOTH numbers, spelled out. This is the message a third-party
            // author sees the day the host's ABI moves - "host requires
            // exactly 2, plugin reports 1" tells them what to do, where a
            // bare "incompatible plugin" starts a support thread.
            s += " (host requires exactly " + std::to_string(CASCADE_PLUGIN_ABI_VERSION) +
                 ", plugin reports " + std::to_string(desc->abiVersion) +
                 ") - rebuild the plugin against this host's plugin_abi.h";
            break;
        case PluginRejection::DescStructSizeMismatch:
            s += " (host " + std::to_string(sizeof(CascadePluginDesc)) + " bytes, plugin " +
                 std::to_string(desc->structSize) + ")";
            break;
        case PluginRejection::NoUsableCapability: {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "0x%08X",
                          desc->capabilities & ~static_cast<unsigned>(CASCADE_CAP_ALL_KNOWN));
            s += std::string(" (it declares only ") + buf +
                 ", and this host knows none of those)";
            break;
        }
        case PluginRejection::DecoderStructSizeMismatch: {
            const auto* d = static_cast<const CascadeDecoderApi*>(
                findCapabilityTable(desc, CASCADE_CAP_DECODER));
            if (d != nullptr) {
                s += " (host " + std::to_string(sizeof(CascadeDecoderApi)) + " bytes, plugin " +
                     std::to_string(d->structSize) + ")";
            }
            break;
        }
        case PluginRejection::IqDecoderStructSizeMismatch: {
            const auto* q = static_cast<const CascadeIqDecoderApi*>(
                findCapabilityTable(desc, CASCADE_CAP_IQ_DECODER));
            if (q != nullptr) {
                s += " (host " + std::to_string(sizeof(CascadeIqDecoderApi)) + " bytes, plugin " +
                     std::to_string(q->structSize) + ")";
            }
            break;
        }
        case PluginRejection::IqDecoderRateOutOfRange: {
            const auto* q = static_cast<const CascadeIqDecoderApi*>(
                findCapabilityTable(desc, CASCADE_CAP_IQ_DECODER));
            if (q != nullptr) {
                char buf[128];
                std::snprintf(buf, sizeof(buf),
                              " (required %.6g Hz, preferred %.6g Hz; 0 or %.6g..%.6g Hz)",
                              q->requiredRateHz, q->preferredRateHz, CASCADE_IQ_RATE_MIN_HZ,
                              CASCADE_IQ_RATE_MAX_HZ);
                s += buf;
            }
            break;
        }
        case PluginRejection::ImageDecoderStructSizeMismatch: {
            const auto* im = static_cast<const CascadeImageDecoderApi*>(
                findCapabilityTable(desc, CASCADE_CAP_IMAGE_DECODER));
            if (im != nullptr) {
                s += " (host " + std::to_string(sizeof(CascadeImageDecoderApi)) +
                     " bytes, plugin " + std::to_string(im->structSize) + ")";
            }
            break;
        }
        case PluginRejection::CapabilityCountOutOfRange:
            s += " (" + std::to_string(desc->capabilityCount) + " declared, limit " +
                 std::to_string(kMaxCapabilityEntries) + ")";
            break;
        case PluginRejection::AudioOutBadRate: {
            // The number it declared, because the commonest way to reach this
            // is a table left zero-initialised - and "0 Hz" says that where
            // "no usable sample rate" leaves the author guessing which field.
            const auto* a = static_cast<const CascadeAudioOutApi*>(
                findCapabilityTable(desc, CASCADE_CAP_AUDIO_OUT));
            if (a != nullptr) {
                s += " (declares " + std::to_string(a->sampleRateHz) + " Hz; must be " +
                     std::to_string(CASCADE_AUDIO_RATE_MIN_HZ) + ".." +
                     std::to_string(CASCADE_AUDIO_RATE_MAX_HZ) + ")";
            }
            break;
        }
        case PluginRejection::AudioOutBadChannels: {
            const auto* a = static_cast<const CascadeAudioOutApi*>(
                findCapabilityTable(desc, CASCADE_CAP_AUDIO_OUT));
            if (a != nullptr) {
                s += " (declares " + std::to_string(a->channels) + "; must be 1 or 2)";
            }
            break;
        }
        case PluginRejection::AudioOutStructSizeMismatch: {
            const auto* a = static_cast<const CascadeAudioOutApi*>(
                findCapabilityTable(desc, CASCADE_CAP_AUDIO_OUT));
            if (a != nullptr) {
                s += " (host " + std::to_string(sizeof(CascadeAudioOutApi)) +
                     " bytes, plugin " + std::to_string(a->structSize) + ")";
            }
            break;
        }
        case PluginRejection::TxAudioStructSizeMismatch: {
            const auto* t = static_cast<const CascadeTxAudioApi*>(
                findCapabilityTable(desc, CASCADE_CAP_TX_AUDIO));
            if (t != nullptr) {
                s += " (host " + std::to_string(sizeof(CascadeTxAudioApi)) + " bytes, plugin " +
                     std::to_string(t->structSize) + ")";
            }
            break;
        }
        case PluginRejection::TxAudioBadRate: {
            const auto* t = static_cast<const CascadeTxAudioApi*>(
                findCapabilityTable(desc, CASCADE_CAP_TX_AUDIO));
            if (t != nullptr) {
                s += " (declares " + std::to_string(t->sampleRateHz) + " Hz; must be " +
                     std::to_string(kTxAudioRateHz) + ")";
            }
            break;
        }
        case PluginRejection::TxAudioBadChannels: {
            const auto* t = static_cast<const CascadeTxAudioApi*>(
                findCapabilityTable(desc, CASCADE_CAP_TX_AUDIO));
            if (t != nullptr) {
                s += " (declares " + std::to_string(t->channels) + "; must be 1)";
            }
            break;
        }
        default:
            break;
    }
    return s;
}

// ---------------------------------------------------------------------------
// Per-plugin identity, and the set of plugins the user has stopped
// ---------------------------------------------------------------------------

std::size_t resolveDuplicatePlugins(std::vector<LoadedPlugin>& records) {
    // Pass one: the winner for each declared id.
    //
    // Only LOADED records take part. A refused candidate never had its
    // descriptor read, so it has no id at all, and collapsing several of them
    // would hide one broken file behind another.
    //
    // A linear scan of a handful of ids is the right data structure here: a
    // plugins directory holds a few files, and this keeps the FIRST-wins
    // tie-break obvious rather than hiding it in a map's ordering.
    //
    // A PLUGIN SITE'S MODULE DOES NOT COMPETE for a name an OFFICIAL module (an
    // install record with the FoxSDR catalogue's source) holds (0.99.74): the
    // declared name is the binary author's to write, and letting the highest
    // version win would let a site's module switch an official one off by
    // declaring its name. `heldByOfficial` is the one question, asked of the
    // LOADED records only (an official file that was refused holds nothing).
    const auto heldByOfficial = [&records](const std::string& name) {
        for (const LoadedPlugin& o : records) {
            if (o.loaded && o.origin == PluginOrigin::Official && o.name == name) { return true; }
        }
        return false;
    };
    // THE RUN ID (0.99.77), which a record's FILE NAME carries and its declared name does not: the
    // file name without its version ("tetra-decoder-0.1.2-abi3-win-x64.dll" -> "tetra-decoder"),
    // pluginRunId(), the key the DECODE bank scopes a section's widgets by and the stop set, the
    // saved presets and the dormancy clock are kept under. Two loaded files with one run id are one
    // plugin to every one of those, whatever the descriptors inside them say. EMPTY for a record
    // with no path, and an empty id matches nothing (as everywhere else it is used).
    const auto runIdOf = [](const LoadedPlugin& r) { return pluginRunId(pluginKey(r)); };
    constexpr std::size_t kNone = static_cast<std::size_t>(-1);
    // The first LOADED Official record of that run id, or kNone: the same question heldByOfficial
    // asks of the declared name, asked of the file name.
    const auto officialWithRunId = [&records, &runIdOf](const std::string& id) {
        if (id.empty()) { return kNone; }
        for (std::size_t i = 0; i < records.size(); ++i) {
            const LoadedPlugin& o = records[i];
            if (o.loaded && !o.name.empty() && o.origin == PluginOrigin::Official && runIdOf(o) == id) {
                return i;
            }
        }
        return kNone;
    };
    // Decided HERE, before pass two turns anything off: an official record that pass two
    // turns off as an older copy of an unrecorded newer one is still the reason a site's
    // module of that name does not run.
    //   1  a site's module that declares an Official's NAME;
    //   2  a site's module whose FILE NAME is an Official's run id (0.99.77): the file name is as
    //      much the publisher's to write as the declared name, and the version rule alone would
    //      let a site's `tetra-decoder-9.9.9` switch an official `tetra-decoder-0.1.2` off.
    std::vector<char> lostToOfficial(records.size(), 0);
    std::vector<std::size_t> heldBy(records.size(), kNone);  // for 2: the Official record
    std::vector<std::pair<std::string, std::size_t>> winners;  // declared name -> index
    for (std::size_t i = 0; i < records.size(); ++i) {
        const LoadedPlugin& r = records[i];
        if (!r.loaded || r.name.empty()) {
            continue;
        }
        if (r.origin == PluginOrigin::Site && heldByOfficial(r.name)) {
            lostToOfficial[i] = 1;
            continue;  // it has already lost: pass two turns it off, whatever its version
        }
        if (r.origin == PluginOrigin::Site) {
            const std::size_t o = officialWithRunId(runIdOf(r));
            if (o != kNone) {
                lostToOfficial[i] = 2;
                heldBy[i] = o;
                continue;
            }
        }
        bool seen = false;
        for (std::pair<std::string, std::size_t>& w : winners) {
            if (w.first != r.name) {
                continue;
            }
            seen = true;
            // STRICTLY greater, so an equal version leaves the incumbent in
            // place: the first record wins the tie, and scan() sorted its
            // candidates by path, so that is the same file on every run.
            if (PluginRepo::compareVersions(r.version, records[w.second].version) > 0) {
                w.second = i;
            }
            break;
        }
        if (!seen) {
            winners.emplace_back(r.name, i);
        }
    }

    // WHICH RECORD EACH ONE YIELDS TO: itself when it stays. A record that lost on its declared name
    // points at that name's winner; a site's module that lost to an Official on the file name points
    // at that Official. Pass one-b may then point a name's winner at a better one by run id, so the
    // answer for a record is the END of the chain (`finalOf`), never the first link.
    std::vector<std::size_t> yields(records.size());
    for (std::size_t i = 0; i < records.size(); ++i) {
        yields[i] = i;
        const LoadedPlugin& r = records[i];
        if (!r.loaded || r.name.empty()) {
            continue;
        }
        if (lostToOfficial[i] == 2) {
            yields[i] = heldBy[i];
            continue;
        }
        for (const std::pair<std::string, std::size_t>& w : winners) {
            if (w.first == r.name) {
                yields[i] = w.second;
                break;
            }
        }
    }

    // Pass one-b (0.99.77): ONE RUN ID IS ONE PLUGIN, WHATEVER IT CALLS ITSELF. The name winners
    // that are left share a run id when they are two files of one plugin whose declared name
    // changed between them (the tester's TETRA: "TETRA" in tetra-decoder-0.1.0, "TETRA Monitor
    // (data only, no voice)" in tetra-decoder-0.1.2), and both stayed loaded because the pass above
    // looks at names alone. The same rule decides: the HIGHEST version wins, STRICTLY, so an equal
    // version leaves the incumbent and the FIRST record wins the tie (walked in record order, which
    // scan() sorted by path). A name's losers are not walked: they are off already, and they follow
    // their winner's chain. Two different plugins never meet here - different names AND different
    // run ids - and a record with no run id meets nothing.
    std::vector<std::pair<std::string, std::size_t>> idWinners;  // run id -> index
    for (std::size_t i = 0; i < records.size(); ++i) {
        const LoadedPlugin& r = records[i];
        if (!r.loaded || r.name.empty() || yields[i] != i) {
            continue;
        }
        const std::string id = runIdOf(r);
        if (id.empty()) {
            continue;
        }
        bool seen = false;
        for (std::pair<std::string, std::size_t>& w : idWinners) {
            if (w.first != id) {
                continue;
            }
            seen = true;
            if (PluginRepo::compareVersions(r.version, records[w.second].version) > 0) {
                yields[w.second] = i;  // the incumbent yields to the newer file
                w.second = i;
            } else {
                yields[i] = w.second;
            }
            break;
        }
        if (!seen) {
            idWinners.emplace_back(id, i);
        }
    }
    // The end of a record's chain. Each link points at a record that was a winner when it was set
    // and only ever moves to a higher version, so the chain is short and cannot loop; the bound is
    // for a reader, not for a case.
    const auto finalOf = [&yields](std::size_t i) {
        for (std::size_t hops = 0; yields[i] != i && hops < yields.size(); ++hops) { i = yields[i]; }
        return i;
    };

    // Pass two: turn off every loaded record that is not its plugin's winner.
    std::size_t skipped = 0;
    for (std::size_t i = 0; i < records.size(); ++i) {
        LoadedPlugin& r = records[i];
        if (!r.loaded || r.name.empty()) {
            continue;
        }
        const std::size_t keep = finalOf(i);
        if (keep == i) {
            continue;
        }

        const LoadedPlugin& kept = records[keep];
        // SHORT AND FACTUAL, and it has to carry three things: which plugin
        // this is, which file is running instead, and what the user may do
        // about the file in front of them. The Plugins section prints this
        // under the file's own name, and offers Remove on the same row.
        if (lostToOfficial[i] == 1) {
            // A SITE'S MODULE THAT LOST A NAME TO AN OFFICIAL ONE says that, in those words
            // (0.99.74): it is not an old copy of anything, and "another copy is installed"
            // would send the user looking for a version problem that is not there.
            r.error = "Not loaded: it declares the same name as the official plugin \"" + r.name +
                      "\". Version " + kept.version + " in " + pluginKey(kept) +
                      " is loaded instead; this file, version " + r.version +
                      ", was installed from a plugin site and is not running. It can be deleted "
                      "with Remove.";
        } else if (lostToOfficial[i] == 2) {
            // ...and one whose FILE NAME is an official plugin's (0.99.77), which says that.
            r.error = "Not loaded: its file name is the official plugin \"" + records[heldBy[i]].name +
                      "\". Version " + kept.version + " in " + pluginKey(kept) +
                      " is loaded instead; this file, version " + r.version +
                      ", was installed from a plugin site and is not running. It can be deleted "
                      "with Remove.";
        } else {
            // NAMES THE WINNER, not this file (0.99.77): for two files of one name they are the
            // same word, and for a plugin whose declared name changed between two files it is the
            // name the user sees on the section that stays ("TETRA Monitor (data only, no voice)"
            // for the old "TETRA" file, whose own name is already on its row above this).
            r.error = "Ignored: another copy of \"" + kept.name + "\" is installed. Version " +
                      kept.version + " in " + pluginKey(kept) + " is loaded; this file is " +
                      r.version + " and is not running. It can be deleted with Remove.";
        }
        r.loaded = false;
        r.supersededBy = pluginKey(kept);
        // Every borrowed pointer goes: they point into an image the caller is
        // about to unmap. nativeHandle is deliberately LEFT SET - it is how
        // the caller knows there is a module here to unmap.
        r.decoder = nullptr;
        r.iqDecoder = nullptr;
        r.imageDecoder = nullptr;
        r.imageInput = nullptr;
        r.trackSource = nullptr;
        r.panel = nullptr;
        r.instrument = nullptr;
        r.hostClient = nullptr;
        r.preset = nullptr;
        r.settingsUi = nullptr;
        r.settingChoices = nullptr;   // wire-c
        r.noticesApi = nullptr;
        r.notices.clear();
        r.basemap = nullptr;
        r.trackInfo = nullptr;
        r.trackPhoto = nullptr;
        r.trackExtra = nullptr;
        r.audioOut = nullptr;
        r.audioProcessor = nullptr;
        r.txAudio = nullptr;
        ++skipped;
    }
    return skipped;
}

std::string pluginKey(const LoadedPlugin& p) {
    return fs::path(p.path).filename().string();
}

void PluginStopSet::set(std::vector<std::string> keys) {
    keys_.clear();
    for (const std::string& k : keys) {
        // An empty entry names no plugin and a duplicate names the same one twice.
        const std::string id = pluginRunId(k);
        if (id.empty()) { continue; }
        if (std::find(keys_.begin(), keys_.end(), id) != keys_.end()) { continue; }
        keys_.push_back(id);
    }
}

bool PluginStopSet::contains(const std::string& key) const {
    // An empty key is what a record with no path produces, and it must never
    // match: otherwise one stray "" in a hand-edited config would stop every
    // path-less plugin at once.
    if (key.empty()) { return false; }
    const std::string id = pluginRunId(key);
    if (id.empty()) { return false; }
    return std::find(keys_.begin(), keys_.end(), id) != keys_.end();
}

// ---------------------------------------------------------------------------
// PluginHost
// ---------------------------------------------------------------------------

PluginHost::~PluginHost() {
    releaseStaged();
    unloadAll();
}

std::string PluginHost::exePluginDir() {
#if defined(_WIN32)
    // MAX_PATH is not the limit on modern Windows; grow until it fits rather
    // than truncating an installation under a deep path.
    std::wstring buf(512, L'\0');
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) {
            return "plugins";
        }
        if (n < buf.size()) {
            buf.resize(n);
            break;
        }
        if (buf.size() > 65536) {
            return "plugins";
        }
        buf.resize(buf.size() * 2);
    }
    const fs::path exe(buf);
    return (exe.parent_path() / "plugins").string();
#else
    std::error_code ec;
    fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (ec || exe.empty()) {
        return "plugins";
    }
    return (exe.parent_path() / "plugins").string();
#endif
}

std::string PluginHost::userPluginDir() {
#if defined(_WIN32)
    // LOCALAPPDATA, not APPDATA, and the difference matters: APPDATA roams to
    // every machine the user signs in to, and a plugin is a native binary
    // built for one architecture. ConfigStore may roam its JSON; this cannot.
    const char* base = std::getenv("LOCALAPPDATA");
    if (base == nullptr || *base == '\0') {
        base = std::getenv("APPDATA");  // ancient or stripped environments
    }
    if (base == nullptr || *base == '\0') {
        return {};  // no per-user location exists; the caller keeps the exe one
    }
    return (fs::path(base) / "foxsdr" / "plugins").string();
#else
    // XDG_DATA_HOME rather than XDG_CONFIG_HOME for the same reason: this is
    // installed program data, not configuration.
    const char* xdg = std::getenv("XDG_DATA_HOME");
    if (xdg != nullptr && *xdg != '\0') {
        return (fs::path(xdg) / "foxsdr" / "plugins").string();
    }
    const char* home = std::getenv("HOME");
    if (home != nullptr && *home != '\0') {
        return (fs::path(home) / ".local" / "share" / "foxsdr" / "plugins").string();
    }
    return {};
#endif
}

bool PluginHost::directoryIsWritable(const std::string& dir) {
    std::error_code ec;
    if (dir.empty()) {
        return false;
    }
    const fs::path p(dir);

    // Probe the directory when it is there, and the parent that would have to
    // hold it when it is not. Probing the parent is what makes a FIRST run
    // answer correctly: the plugins directory does not exist yet in either the
    // portable case or the installed one, and the two must not look alike.
    fs::path probeDir = p;
    if (!fs::is_directory(probeDir, ec)) {
        probeDir = p.parent_path();
        if (probeDir.empty()) {
            probeDir = fs::path(".");
        }
        ec.clear();
        if (!fs::is_directory(probeDir, ec)) {
            return false;
        }
    }

    // THE ONLY HONEST TEST IS A WRITE. An installed program directory is
    // readable, listable and traversable, and reports itself a perfectly good
    // directory right up to the moment a file is created in it.
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    fs::path probe = probeDir / (".foxsdr-write-probe." + std::to_string(pid));
    ec.clear();
    fs::remove(probe, ec);  // debris from a killed earlier run
    bool ok = false;
    {
        std::ofstream f(probe, std::ios::binary | std::ios::trunc);
        if (f) {
            f.put('x');
            f.flush();
            ok = static_cast<bool>(f);
        }
    }
    ec.clear();
    fs::remove(probe, ec);  // leaves nothing behind either way
    return ok;
}

std::string PluginHost::choosePluginDir(const std::string& exeDir, const std::string& userDir,
                                        bool exeDirWritable, bool packaged) {
    // Checked FIRST, and it beats a writable-looking exe directory. Inside a
    // package that directory is the read-only package root; a "writable" claim
    // about it could only be wrong.
    if (packaged && !userDir.empty()) {
        return userDir;
    }
    if (exeDirWritable) {
        return exeDir;
    }
    if (userDir.empty()) {
        return exeDir;
    }
    return userDir;
}

std::string PluginHost::defaultPluginDir() {
    // THE TEST SEAM (docs/engine-stage4.md 6.49), the plugin folder's CASCADE_CONFIG_TEST: a harness that spawns the real window on a
    // scratch profile names the folder its plugins are fitted from, so a run with the 43 catalogue plugins and a run with none can sit
    // side by side under one build tree (a writable exe folder wins below, and that folder is shared by every run of the tree).
    if (const char* t = std::getenv("CASCADE_PLUGIN_DIR_TEST"); t != nullptr && *t != '\0') {
        return t;
    }
    const std::string exeDir = exePluginDir();
    const std::string userDir = userPluginDir();
    // THE PROBE IS SKIPPED, NOT IGNORED, when this process is packaged: the
    // whole point is that nothing writes into the package directory, not even
    // a probe file that is immediately removed.
    if (cascade::core::runningInPackage() && !userDir.empty()) {
        return choosePluginDir(exeDir, userDir, false, true);
    }
    return choosePluginDir(exeDir, userDir, directoryIsWritable(exeDir), false);
}

bool PluginHost::hasPluginExtension(const std::string& filename) {
    const auto endsWith = [&filename](const char* ext, bool caseInsensitive) {
        const std::size_t n = std::char_traits<char>::length(ext);
        if (filename.size() <= n) {
            return false;  // ".dll" alone is not a plugin, it is an extension
        }
        std::size_t off = filename.size() - n;
        for (std::size_t i = 0; i < n; ++i) {
            char a = filename[off + i];
            char b = ext[i];
            if (caseInsensitive) {
                if (a >= 'A' && a <= 'Z') {
                    a = static_cast<char>(a - 'A' + 'a');
                }
            }
            if (a != b) {
                return false;
            }
        }
        return true;
    };
#if defined(_WIN32)
    // Windows filenames are case-insensitive, so "MyPlugin.DLL" must match.
    return endsWith(".dll", true);
#elif defined(__APPLE__)
    return endsWith(".dylib", false) || endsWith(".so", false);
#else
    return endsWith(".so", false);
#endif
}

void PluginHost::scan(const std::string& dir, const PluginFileOrigins& origins) {
    unloadAll();
    directory_ = dir;
    // BEFORE any plugin is mapped. The per-user plugins folder is not under the program's,
    // so without this each plugin (and the DLLs it brings) would be written to the log as
    // another program's component, and every plugin load would be an "arrival". The list
    // of plugins is already in every report; this keeps them out of the other list.
    registerOwnModuleFolder(dir);

    std::error_code ec;
    // The non-throwing overloads throughout: a missing plugins directory is
    // the normal case for most users and must not cost an exception, let
    // alone escape to the caller.
    if (!fs::is_directory(dir, ec) || ec) {
        return;
    }

    // Each candidate with its SIZE, measured here and nowhere else: the entry
    // the listing just produced already carries it (on Windows the directory
    // iteration returns it with the name), so this is no further question to the
    // disk - and what it spares is the Fitted modules window asking again for
    // every module on every frame (LoadedPlugin::fileBytes).
    std::vector<std::pair<fs::path, std::uint64_t>> candidates;
    fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        return;
    }
    const fs::directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            break;  // a directory that changed under us: keep what we found
        }
        std::error_code fileEc;
        if (!it->is_regular_file(fileEc) || fileEc) {
            continue;
        }
        if (!hasPluginExtension(it->path().filename().string())) {
            continue;
        }
        // A size the listing could not give is "not measured" (0), never a
        // reason to leave the file out: it is still a candidate.
        std::error_code sizeEc;
        const std::uintmax_t bytes = it->file_size(sizeEc);
        candidates.emplace_back(it->path(), sizeEc ? std::uint64_t{0}
                                                   : static_cast<std::uint64_t>(bytes));
    }

    // Deterministic order: directory iteration order is filesystem-defined,
    // and a UI list that reshuffles between runs looks broken.
    std::sort(candidates.begin(), candidates.end());

    // THE INSTALL RECORDS' ANSWER, keyed by lower-cased file name (the names are NTFS's): what
    // the caller loaded from the manifest, stamped on each record for the one rule in
    // resolveDuplicatePlugins that reads it.
    std::map<std::string, bool> originOf;
    for (const auto& [file, fromSite] : origins) {
        std::string key = file;
        for (char& c : key) {
            if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
        }
        // A file named by two records, one of them a site's, is a site's: the stricter reading.
        const auto at = originOf.find(key);
        if (at == originOf.end()) {
            originOf.emplace(std::move(key), fromSite);
        } else {
            at->second = at->second || fromSite;
        }
    }

    plugins_.reserve(candidates.size());
    for (const auto& [path, bytes] : candidates) {
        LoadedPlugin rec;
        if (!takeStaged(path.string(), bytes, rec)) { rec = loadOne(path, loadGate_); }
        rec.fileBytes = bytes;
        const std::string leaf = lowerAscii(path.filename().string());
        const auto known = originOf.find(leaf);
        if (known != originOf.end()) {
            rec.origin = known->second ? PluginOrigin::Site : PluginOrigin::Official;
        }
        plugins_.push_back(std::move(rec));
    }
    // Whatever was staged and is not in this folder's listing (removed, replaced, another folder) is not kept.
    releaseStaged();

    // ONE VERSION OF A PLUGIN RUNS, NEVER TWO. See resolveDuplicatePlugins in
    // the header for the whole policy and for why this deletes nothing.
    if (resolveDuplicatePlugins(plugins_) > 0) {
        // Unmap what it turned off. A skipped module is exactly as unwelcome
        // in the address space as a refused one: its DllMain has already run,
        // but leaving it mapped would leave its static initialisers, threads
        // and hooks alive for no benefit - and it is the older code.
        for (LoadedPlugin& p : plugins_) {
            if (!p.loaded && p.nativeHandle != nullptr) {
                fault::clearModule(pluginKey(p));   // (a staged module was registered when it arrived; the ones staying are registered below)
                releaseModule(fault::slotFor(pluginKey(p)), static_cast<NativeModule>(p.nativeHandle));
                p.nativeHandle = nullptr;
            }
        }
    }

    // WHO IS IN THE PROCESS, for the containment: each module that is staying is registered with its run id, its version, where it came
    // from and the address range it occupies, so a crash whose stack passes through it is attributed to it (core/plugin_fault.hpp
    // attributeCrash) and the counters carry its version. Done here, after the duplicates are settled and the origins stamped.
    for (const LoadedPlugin& p : plugins_) {
        if (p.loaded && p.nativeHandle != nullptr) {
            fault::setIdentity(pluginKey(p), p.version, faultOriginOf(p.origin), p.nativeHandle,
                               moduleImageSize(static_cast<NativeModule>(p.nativeHandle)));
            marker::set(pluginKey(p), marker::Phase::Idle, p.version, faultOriginOf(p.origin));
        }
    }
}

void PluginHost::scanDefault() { scan(defaultPluginDir()); }

std::size_t PluginHost::loadedCount() const {
    std::size_t n = 0;
    for (const LoadedPlugin& p : plugins_) {
        if (p.loaded) {
            ++n;
        }
    }
    return n;
}

void PluginHost::unloadAll() {
    for (LoadedPlugin& p : plugins_) { unmapRecord(p); }
    plugins_.clear();
}

void PluginHost::stage(const std::string& path, PluginOrigin origin) {
    const fs::path p(path);
    releaseStaged(p.filename().string());
    std::error_code ec;
    if (!fs::is_regular_file(p, ec) || ec || !hasPluginExtension(p.filename().string())) { return; }
    registerOwnModuleFolder(p.parent_path().string());   // before it is mapped, as scan() does
    Staged s;
    s.folder = p.parent_path().string();
    s.leaf = lowerAscii(p.filename().string());
    s.bytes = fileSizeOf(p);
    s.written = writeTimeOf(p);
    s.rec = loadOne(p, loadGate_);
    s.rec.origin = origin;
    if (s.rec.loaded && s.rec.nativeHandle != nullptr) {
        fault::setIdentity(pluginKey(s.rec), s.rec.version, faultOriginOf(origin), s.rec.nativeHandle,
                           moduleImageSize(static_cast<NativeModule>(s.rec.nativeHandle)));
        marker::set(pluginKey(s.rec), marker::Phase::Idle, s.rec.version, faultOriginOf(origin));
    }
    staged_.push_back(std::move(s));
}

bool PluginHost::takeStaged(const std::string& path, std::uint64_t bytes, LoadedPlugin& out) {
    const fs::path p(path);
    const std::string leaf = lowerAscii(p.filename().string());
    const auto at = std::find_if(staged_.begin(), staged_.end(), [&](const Staged& s) { return s.leaf == leaf; });
    if (at == staged_.end()) { return false; }
    std::error_code ec;
    bool fits = fs::equivalent(fs::path(at->folder), p.parent_path(), ec) && !ec && at->bytes == bytes && at->written == writeTimeOf(p);
    // A decision made about the plugin since it arrived stands (the gate, the quarantine). A record that was REFUSED on arrival is kept as it
    // is: the file is not tried twice, and it says what went wrong rather than that it was switched off.
    if (fits && at->rec.loaded) {
        ModuleVerdict verdict = ModuleVerdict::Ok;
        std::string sentence;
        const std::string name = p.filename().string();
        if ((loadGate_ && loadGate_(name, verdict, sentence)) || fault::isQuarantined(fault::slotFor(name))) { fits = false; }
    }
    if (!fits) {
        unmapRecord(at->rec);
        staged_.erase(at);
        return false;
    }
    out = std::move(at->rec);
    out.path = path;
    staged_.erase(at);
    return true;
}

void PluginHost::releaseStaged(const std::string& fileName) {
    const std::string leaf = lowerAscii(fileName);
    for (auto it = staged_.begin(); it != staged_.end();) {
        if (leaf.empty() || it->leaf == leaf) {
            unmapRecord(it->rec);
            it = staged_.erase(it);
        } else {
            ++it;
        }
    }
}

}  // namespace cascade::core
