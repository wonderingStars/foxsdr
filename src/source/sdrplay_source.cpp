// SdrPlaySource - see sdrplay_source.hpp for the argument.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "source/sdrplay_source.hpp"
#include <map>
#include <utility>
#include "source/sdrplay_if_mode.hpp"   // the low-IF choice (screen lane S5b, G1-13)
#include "source/sdrplay_agc_range.hpp"   // the AGC set point the service takes at each sample rate (SQ1, spec 3.15 section 2.5.3)

#include "core/diag_log.hpp"
#include "core/radio_events.hpp"
#include "core/health_events.hpp"
#include "core/i18n.hpp"
#include "core/leak_on_purpose.hpp"
#include "core/utf8_text.hpp"
#include "source/rsp_rows.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace cascade::source {
namespace rre = ::cascade::core::radioreport;
namespace abi = sdrplay_abi;

namespace {

std::atomic<unsigned long long> g_linksStranded{0};

// A stranded Link is kept alive here for the life of the process rather than
// freed under a service thread that is still inside it. Deliberately never
// emptied: the whole point is that nothing here is safe to destroy, and a
// handful of rings is a price worth paying once per wedged teardown.
//
// ...AND NEVER DESTROYED EITHER (the 0.99.84 RSPduo report of 2026-10-23,
// signature 929BF825C4993CB3). Through 0.99.84 this was a namespace-scope
// std::vector, which the C runtime destroys when main returns - on the main
// thread, while every other thread in the process is still running; the
// operating system ends those threads only AFTER the executable's static
// destructors have finished. That report is the moment in between: a stream
// declared stalled 29 s earlier while the service in fact kept delivering
// (115296 blocks in that last window, into a ring nobody read), so stop()
// stranded the Link without Uninit, the device was closed without
// ReleaseDevice, main returned, the graveyard's destructor freed the Link -
// and the service's thread, which nothing had told to stop, took its next
// block into it: an access violation on the vendor's thread, two frames of
// ours above sdrplay_api.dll, 107 s into the session. So "for the life of
// the process" has to mean past the static destructors as well: the
// graveyard is a heap object that nothing, not even exit, ever deletes.
// tests/test_sdrplay_strand_exit.cpp holds the line from a child process.
struct Graveyard {
    std::mutex mutex;
    std::vector<std::shared_ptr<void>> links;
    std::weak_ptr<void> last;  // the most recent, for lastStrandedLinkForTest
};

Graveyard& graveyard() {
    static Graveyard* const g = core::leakOnPurpose(new Graveyard());
    return *g;
}

void strandLink(std::shared_ptr<void> link) {
    {
        Graveyard& g = graveyard();
        std::lock_guard<std::mutex> lk(g.mutex);
        g.last = link;
        g.links.push_back(std::move(link));
    }
    g_linksStranded.fetch_add(1, std::memory_order_relaxed);
}

std::string lowerCopy(std::string s) {
    for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    return s;
}

// WHAT A SETTER WROTE INTO THE PARAMETER BLOCK, SO A REFUSED UPDATE CAN PUT IT
// BACK (0.99.36, the review of 0c59853). Every setter writes its fields into
// the service's block and THEN sends the Update; on a refusal the radio stayed
// where it was but the block claimed the new value - which the unchanged-
// frequency check then trusted, and which Init programs on the next start.
// Each field is saved as it is about to be written; undo() restores them in
// reverse order. Used under devMutex_ like the block itself.
class BlockRollback {
public:
    template <typename T>
    void save(T& field) {
        T* const at = &field;
        const T was = field;
        undo_.push_back([at, was]() { *at = was; });
    }
    void undo() {
        for (auto it = undo_.rbegin(); it != undo_.rend(); ++it) { (*it)(); }
        undo_.clear();
    }
    // The whole undo as one callable, for SdrPlaySource::undoRefusedLocked -
    // which may run it now, keep it for a late answer, or drop it.
    std::function<void()> take() {
        auto list = std::make_shared<std::vector<std::function<void()>>>(std::move(undo_));
        undo_.clear();
        return [list]() {
            for (auto it = list->rbegin(); it != list->rend(); ++it) { (*it)(); }
        };
    }

private:
    std::vector<std::function<void()>> undo_;
};

// WHAT A LATE WORKER HANDS BACK (0.99.50): the vendor's answer and when it
// came, so the log can say how late - the one number the 0.99.46 RSPdx-R2
// report could not give, because nothing ever looked.
struct ControlAnswer {
    abi::ErrT err = abi::Fail;
    std::int64_t returnedNs = 0;
};

std::int64_t steadyNowNsForControl() {
    return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
}

// What the receiver says once the service has answered
// sdrplay_api_ServiceNotResponding - one string, because noteIfServiceDead
// raises the fault with it and every setter refused afterwards repeats it.
const char* const kServiceStoppedAnsweringSentence =
    "the SDRplay service stopped answering - restart the SDRplay API service, then restart "
    "FoxSDR";

// The API answers an error code; this is what goes in the log and in
// lastError(). GetErrorString is optional in the table (a fake need not have
// it), so the number is always printed and the string appended when there is
// one.
std::string errText(const abi::Api& api, abi::ErrT err) {
    char buf[128];
    const char* s = (api.GetErrorString != nullptr) ? api.GetErrorString(err) : nullptr;
    if (s != nullptr) {
        // The vendor library's own sentence, in whatever code page it was written in: made UTF-8
        // before it reaches the log (shown in the new window) or lastError() (0.99.112 crash groups
        // 6CCFD0C0E58FC30C and 104F425230C2A742).
        const std::string text = core::utf8OrAnsiToUtf8(s);
        // Built as a std::string, no fixed buffer: nothing is cut, nothing uninitialised is read (a cut would also need a
        // character-aware floor that touches the buffer's tail only when the text really was truncated).
        return text + " (" + std::to_string(static_cast<int>(err)) + ")";
    } else {
        std::snprintf(buf, sizeof(buf), "error %d", static_cast<int>(err));
    }
    return std::string(buf);
}

}  // namespace

// --- loading the API ------------------------------------------------------

const char* sdrPlayApiDllPath() {
    // SDRplay's own documented location for the 64-bit library. Their
    // installer writes it here and does NOT put it on PATH.
    return "C:\\Program Files\\SDRplay\\API\\x64\\sdrplay_api.dll";
}

#if !defined(_WIN32)
const char* sdrPlayApiSoName() {
    // SDRplay's Linux .run installer (SDRplay_RSP_API-Linux-<ver>.run) drops
    // libsdrplay_api.so.<major>.<minor> into /usr/local/lib (or /usr/local/lib64
    // on Fedora-family systems) and runs ldconfig, which is what registers
    // this SONAME - confirmed against SoapySDRPlay3, the reference open-source
    // consumer of this API, and against SDRplay's own community documentation
    // for the Linux .run installer. The "3" is the API's own major version,
    // unrelated to any FoxSDR or Ubuntu version. Unlike the Windows install,
    // this location IS on the loader's ordinary search path once ldconfig has
    // run, so - unlike sdrPlayApiDllPath() above - there is no separate
    // hardcoded directory to try first: dlopen() with the bare SONAME already
    // searches it.
    return "libsdrplay_api.so.3";
}
#endif

namespace {

#if defined(_WIN32)
template <typename Fn>
bool resolve(HMODULE mod, const char* name, Fn& out, std::string& missing) {
    FARPROC p = ::GetProcAddress(mod, name);
    if (p == nullptr) {
        if (!missing.empty()) { missing += ", "; }
        missing += name;
        return false;
    }
    out = reinterpret_cast<Fn>(reinterpret_cast<void*>(p));
    return true;
}
#else
template <typename Fn>
bool resolve(void* mod, const char* name, Fn& out, std::string& missing) {
    // dlsym's result is a void*: not implicitly convertible to a function
    // pointer under ISO C (the standard the compiler is entitled to reject
    // this on), which is why POSIX itself pushes the cast through a same-size
    // object representation rather than a direct reinterpret_cast<Fn>(void*).
    void* p = ::dlsym(mod, name);
    if (p == nullptr) {
        if (!missing.empty()) { missing += ", "; }
        missing += name;
        return false;
    }
    std::memcpy(&out, &p, sizeof(out));
    return true;
}
#endif

void loadInto(abi::Api& api) {
#if defined(_WIN32)
    HMODULE mod = ::LoadLibraryA(sdrPlayApiDllPath());
    std::string from = sdrPlayApiDllPath();
    if (mod == nullptr) {
        // Second, and only second: a user who has arranged their own copy.
        // Putting the bare name first would let a stray sdrplay_api.dll beside
        // some other application pre-empt the real install.
        mod = ::LoadLibraryA("sdrplay_api.dll");
        from = "sdrplay_api.dll (loader search path)";
    }
    if (mod == nullptr) {
        api.resolved = false;
        api.loadDetail = "sdrplay_api.dll not found";
        return;
    }

    std::string missing;
    bool ok = true;
    ok &= resolve(mod, "sdrplay_api_Open", api.Open, missing);
    ok &= resolve(mod, "sdrplay_api_Close", api.Close, missing);
    ok &= resolve(mod, "sdrplay_api_ApiVersion", api.ApiVersion, missing);
    ok &= resolve(mod, "sdrplay_api_LockDeviceApi", api.LockDeviceApi, missing);
    ok &= resolve(mod, "sdrplay_api_UnlockDeviceApi", api.UnlockDeviceApi, missing);
    ok &= resolve(mod, "sdrplay_api_GetDevices", api.GetDevices, missing);
    ok &= resolve(mod, "sdrplay_api_SelectDevice", api.SelectDevice, missing);
    ok &= resolve(mod, "sdrplay_api_ReleaseDevice", api.ReleaseDevice, missing);
    ok &= resolve(mod, "sdrplay_api_GetErrorString", api.GetErrorString, missing);
    ok &= resolve(mod, "sdrplay_api_GetLastError", api.GetLastError, missing);
    ok &= resolve(mod, "sdrplay_api_DebugEnable", api.DebugEnable, missing);
    ok &= resolve(mod, "sdrplay_api_GetDeviceParams", api.GetDeviceParams, missing);
    ok &= resolve(mod, "sdrplay_api_Init", api.Init, missing);
    ok &= resolve(mod, "sdrplay_api_Uninit", api.Uninit, missing);
    ok &= resolve(mod, "sdrplay_api_Update", api.Update, missing);
    // Only an RSPduo needs this one, so a library without it is still usable
    // for every other model - resolved, but not required.
    std::string swapMissing;
    resolve(mod, "sdrplay_api_SwapRspDuoActiveTuner", api.SwapRspDuoActiveTuner, swapMissing);

    api.resolved = ok;
    api.loadDetail = ok ? from : ("entry points missing from " + from + ": " + missing);
#else
    // RTLD_NOW rather than RTLD_LAZY: a symbol missing from an installed-but-
    // mismatched API build should surface HERE, as a load failure with a
    // reason, not later as a segfault the first time some rarely-called entry
    // point (SwapRspDuoActiveTuner, say) is finally reached.
    void* mod = ::dlopen(sdrPlayApiSoName(), RTLD_NOW);
    std::string from = sdrPlayApiSoName();
    if (mod == nullptr) {
        // Second, and only second: a dev machine with just the unversioned
        // symlink (no ldconfig run, or a hand-built API), mirroring the
        // Windows branch's own fallback order above.
        mod = ::dlopen("libsdrplay_api.so", RTLD_NOW);
        from = "libsdrplay_api.so (loader search path)";
    }
    if (mod == nullptr) {
        api.resolved = false;
        const char* err = ::dlerror();
        api.loadDetail = std::string("libsdrplay_api.so.3 not found") +
                         (err != nullptr ? (std::string(": ") + err) : std::string());
        return;
    }

    std::string missing;
    bool ok = true;
    ok &= resolve(mod, "sdrplay_api_Open", api.Open, missing);
    ok &= resolve(mod, "sdrplay_api_Close", api.Close, missing);
    ok &= resolve(mod, "sdrplay_api_ApiVersion", api.ApiVersion, missing);
    ok &= resolve(mod, "sdrplay_api_LockDeviceApi", api.LockDeviceApi, missing);
    ok &= resolve(mod, "sdrplay_api_UnlockDeviceApi", api.UnlockDeviceApi, missing);
    ok &= resolve(mod, "sdrplay_api_GetDevices", api.GetDevices, missing);
    ok &= resolve(mod, "sdrplay_api_SelectDevice", api.SelectDevice, missing);
    ok &= resolve(mod, "sdrplay_api_ReleaseDevice", api.ReleaseDevice, missing);
    ok &= resolve(mod, "sdrplay_api_GetErrorString", api.GetErrorString, missing);
    ok &= resolve(mod, "sdrplay_api_GetLastError", api.GetLastError, missing);
    ok &= resolve(mod, "sdrplay_api_DebugEnable", api.DebugEnable, missing);
    ok &= resolve(mod, "sdrplay_api_GetDeviceParams", api.GetDeviceParams, missing);
    ok &= resolve(mod, "sdrplay_api_Init", api.Init, missing);
    ok &= resolve(mod, "sdrplay_api_Uninit", api.Uninit, missing);
    ok &= resolve(mod, "sdrplay_api_Update", api.Update, missing);
    // Only an RSPduo needs this one, so a library without it is still usable
    // for every other model - resolved, but not required.
    std::string swapMissing;
    resolve(mod, "sdrplay_api_SwapRspDuoActiveTuner", api.SwapRspDuoActiveTuner, swapMissing);

    api.resolved = ok;
    api.loadDetail = ok ? from : ("entry points missing from " + from + ": " + missing);
#endif
}

}  // namespace

const sdrplay_abi::Api& processSdrPlayApi() {
    // Function-local statics: resolved on first use, never unloaded, and
    // thread-safe initialisation is the language's problem rather than ours.
    // Two of them rather than one initialised from a lambda's return value,
    // because Api carries the session mutex and is deliberately non-copyable.
    // Leaked on purpose like the claim table and the graveyard: an abandoned Close worker may still hold api.sessionMutex at exit (exit-time crash family 929BF825, 74EEC22D).
    static abi::Api& api = *core::leakOnPurpose(new abi::Api());
    static const bool once = [] {
        loadInto(api);
        core::diagLogf("source: SDRplay API - %s", api.loadDetail.c_str());
        return true;
    }();
    (void) once;
    return api;
}

namespace {
// The test override for sdrPlayApiPresent() - a mutex rather than an atomic
// because std::optional<bool> is not trivially atomic, and this is read/
// written far too rarely (once per test, once per real open) to matter.
std::mutex& apiPresentOverrideMutex() {
    static std::mutex m;
    return m;
}
std::optional<bool>& apiPresentOverrideSlot() {
    static std::optional<bool> v;
    return v;
}
}  // namespace

bool sdrPlayApiPresent() {
    {
        std::lock_guard<std::mutex> lk(apiPresentOverrideMutex());
        if (apiPresentOverrideSlot().has_value()) { return *apiPresentOverrideSlot(); }
    }
    return processSdrPlayApi().resolved;
}

void setSdrPlayApiPresentForTest(std::optional<bool> present) {
    std::lock_guard<std::mutex> lk(apiPresentOverrideMutex());
    apiPresentOverrideSlot() = present;
}

// --- one chip, one route --------------------------------------------------

SdrPlayApiState sdrPlayApiStateOf(const abi::Api& api) {
    SdrPlayApiState s;
    s.installed = api.resolved;
    // ATOMICS ONLY: an abandoned worker may be parked inside sdrplay_api_Open
    // holding sessionMutex, and this is asked from the GUI thread and from
    // every patch radio's worker.
    s.sessionLost = api.sessionLostFlag.load(std::memory_order_acquire);
    s.workerAbandoned =
        sdrPlayServiceTrouble(api) == SdrPlayServiceTrouble::EnumerationHung;
    return s;
}

namespace {
std::mutex& apiStateOverrideMutex() {
    static std::mutex m;
    return m;
}
std::optional<SdrPlayApiState>& apiStateOverrideSlot() {
    static std::optional<SdrPlayApiState> v;
    return v;
}
std::mutex& publishedRowsMutex() {
    static std::mutex m;
    return m;
}
std::vector<NativeDeviceInfo>& publishedRowsSlot() {
    static std::vector<NativeDeviceInfo> v;
    return v;
}
bool& publishedRowsFlag() {
    static bool published = false;
    return published;
}
}  // namespace

SdrPlayApiState sdrPlayApiState() {
    {
        std::lock_guard<std::mutex> lk(apiStateOverrideMutex());
        if (apiStateOverrideSlot().has_value()) { return *apiStateOverrideSlot(); }
    }
    SdrPlayApiState s = sdrPlayApiStateOf(processSdrPlayApi());
    s.installed = sdrPlayApiPresent();
    return s;
}

void setSdrPlayApiStateForTest(std::optional<SdrPlayApiState> state) {
    std::lock_guard<std::mutex> lk(apiStateOverrideMutex());
    apiStateOverrideSlot() = state;
}

void sdrPlayPublishNativeRows(std::vector<NativeDeviceInfo> rows) {
    std::lock_guard<std::mutex> lk(publishedRowsMutex());
    publishedRowsSlot() = std::move(rows);
    publishedRowsFlag() = true;
}

std::vector<NativeDeviceInfo> sdrPlayPublishedNativeRows() {
    std::lock_guard<std::mutex> lk(publishedRowsMutex());
    return publishedRowsSlot();
}

bool sdrPlayNativeRowsPublished() {
    std::lock_guard<std::mutex> lk(publishedRowsMutex());
    return publishedRowsFlag();
}

std::string soapyMiricsRefusal(const std::string& soapyArgs) {
    // A driver outside the Mirics family is nobody's chip, and must not load
    // the vendor library just to be told so.
    if (!isMiricsSoapyArgs(soapyArgs)) { return std::string(); }
    const MiricsSoapyRefusal why = miricsSoapyRouteRefusal(
        soapyArgs, sdrPlayApiState(), sdrPlayPublishedNativeRows(), kNativeMiricsOpenUnsafeWithApi);
    if (why == MiricsSoapyRefusal::None) { return std::string(); }
    // The DRIVER, never the args: a Mirics radio's args carry its serial.
    core::diagWarnf("source: refused to open a SoapySDR %s device - %s",
                    soapyDriverNameOf(soapyArgs).c_str(), miricsSoapyRefusalSentence(why));
    return std::string(miricsSoapyRefusalSentence(why));
}

// USER COPY, in the user's language: it is drawn under the Source row and
// given as the reason a device would not open. With English in force tr()
// answers the English these sentences always were.
std::string sdrPlayApiAdvice(bool resolved, float version) {
    if (!resolved) {
        return cascade::i18n::tr(
            "SDRplay radios need the SDRplay API from sdrplay.com, version 3.x - install it "
            "and restart FoxSDR.");
    }
    if (version > 0.0f && !abi::versionAtLeast(version, abi::kMinApiVersion)) {
        return cascade::core::formatText(
            cascade::i18n::tr(
                "The installed SDRplay API is version %.2f; FoxSDR needs %.2f or newer - "
                "update it from sdrplay.com and restart FoxSDR."),
            static_cast<double>(version), static_cast<double>(abi::kMinApiVersion));
    }
    return std::string();
}

namespace {

// The last enumeration's skip reason. A mutex rather than an atomic because
// it is a std::string written on whatever thread enumerated and read on the
// GUI's - the same rule the driver's own error slot follows.
std::mutex& enumSkipMutex() {
    static std::mutex m;
    return m;
}
std::string& enumSkipSlot() {
    static std::string s;
    return s;
}

void setEnumerationSkip(std::string reason) {
    std::lock_guard<std::mutex> lk(enumSkipMutex());
    enumSkipSlot() = std::move(reason);
}

}  // namespace

std::string sdrPlayLastEnumerationSkip() {
    std::lock_guard<std::mutex> lk(enumSkipMutex());
    return enumSkipSlot();
}

std::string sdrPlayPanelAdvice(bool resolved, float version, const std::string& enumerationSkip) {
    // THE ENUMERATION'S REASON WINS, because it is the only one of the two
    // that met the API. It was opened, asked its version and closed again, so
    // it knows the number; the load result on its own only knows the DLL was
    // there. When there is no reason - nothing has enumerated yet, or the
    // last one reached the device list - fall back to what the load alone can
    // say, which is what this panel showed before and is empty on a healthy
    // install.
    if (!enumerationSkip.empty()) { return enumerationSkip; }
    return sdrPlayApiAdvice(resolved, version);
}

// --- one RSP, one owner in this process (fault A) ---------------------------

namespace {
std::mutex& heldSerialsMutex() {
    static auto* const m = new std::mutex();   // leaked on purpose, like the table it guards
    return *m;
}
// (API table, lower-cased serial) -> the object that selected it. Keyed by table
// so a test's fake is its own world.
// Allocated and never freed, like the other process tables of this file: a source destroyed during exit must still find it.
std::map<std::pair<const void*, std::string>, const void*>& heldSerials() {
    static auto* const m = new std::map<std::pair<const void*, std::string>, const void*>();
    return *m;
}
// True when `serial` is free or already this owner's; claims it.
bool heldSerialClaim(const abi::Api& api, const std::string& serial, const void* owner) {
    if (serial.empty()) { return true; }
    std::lock_guard<std::mutex> lk(heldSerialsMutex());
    auto& m = heldSerials();
    const auto key = std::make_pair(static_cast<const void*>(&api), serial);
    const auto it = m.find(key);
    if (it != m.end() && it->second != owner) { return false; }
    m[key] = owner;
    return true;
}
void heldSerialRelease(const abi::Api& api, const std::string& serial, const void* owner) {
    if (serial.empty()) { return; }
    std::lock_guard<std::mutex> lk(heldSerialsMutex());
    auto& m = heldSerials();
    const auto it = m.find(std::make_pair(static_cast<const void*>(&api), serial));
    if (it != m.end() && it->second == owner) { m.erase(it); }
}
// True when ANOTHER radio of this process holds an RSP the wanted serial (a suffix, as the select matches it) names - or, with no serial
// wanted, holds any RSP at all. Asked before "no SDRplay device is connected": a service may not list an RSP that is already selected
// (API specification 3.15 sections 3.6, 3.7), and that radio is then in use here, not missing (final look of 7421b4c6, F7).
bool heldSerialByAnotherRadio(const abi::Api& api, const std::string& wantSerial, const void* self) {
    std::lock_guard<std::mutex> lk(heldSerialsMutex());
    for (const auto& kv : heldSerials()) {
        if (kv.first.first != static_cast<const void*>(&api) || kv.second == self) { continue; }
        const std::string& s = kv.first.second;
        if (wantSerial.empty() || (s.size() >= wantSerial.size() &&
                                   s.compare(s.size() - wantSerial.size(), wantSerial.size(), wantSerial) == 0)) {
            return true;
        }
    }
    return false;
}
const char* const kSerialClaimedSentence =
    "this SDRplay RSP is already open in another radio of this FoxSDR (two radios "
    "cannot share one RSP) - close that radio first, or restart FoxSDR if none is open";
}  // namespace

// --- the session ----------------------------------------------------------

namespace {

// Open the API once per process per table, check the version, and hand out a
// reference count. See sdrplay_abi::Api for why the count lives in the table.
//
// `serviceAdvice`, when given, receives the SDRplay API Service sentence
// (translated, for the screen) when Open itself failed - and nothing
// otherwise. Kept apart from `error` because `error` is what the callers log,
// and a log line is kLineBytes long: the service's state gets its own line,
// once per change, from noteSdrPlayServiceStatus.
bool sessionAcquire(const abi::Api& api, std::string& error, std::string* serviceAdvice = nullptr) {
    if (serviceAdvice != nullptr) { serviceAdvice->clear(); }
    if (!api.resolved) {
        error = sdrPlayApiAdvice(false, 0.0f);
        return false;
    }
    // THE LOCK-FREE LATCH BEFORE THE MUTEX: a bounded Close that was abandoned is parked inside the vendor DLL
    // HOLDING sessionMutex for good, and an open must be REFUSED, not queue behind it (review of 885ebd7e, item 2).
    if (api.sessionLostFlag.load(std::memory_order_acquire)) {
        error = sdrPlaySessionLostSentence();
        return false;
    }
    std::unique_lock<std::mutex> lk(api.sessionMutex);
    // A LOST SESSION IS NOT HANDED OUT AGAIN - see markSessionLost. Checked
    // before the count, because the count is exactly what keeps the stale
    // session "open": an orphaned reference is never released. THE LATCH, AGAIN, AFTER THE MUTEX: an open that was already waiting on it
    // when a hung Close was abandoned gets the mutex when that Close returns late, and the bool mirror may never have been set
    // (markSessionLost only try-locks) - review of 3813659b, S1.
    if (api.sessionLost || api.sessionLostFlag.load(std::memory_order_acquire)) {
        error = sdrPlaySessionLostSentence();
        return false;
    }
    // Held, not refused for good, while a control is waiting (0.99.50).
    if (api.controlsInFlight > 0) {
        error = sdrPlayControlPendingSentence();
        return false;
    }
    if (api.sessions > 0) {
        ++api.sessions;
        return true;
    }
    const abi::ErrT err = api.Open();
    if (err != abi::Success) {
        error = "the SDRplay service did not answer: " + errText(api, err) +
                ". Check that the SDRplay API service is running.";
        api.serviceTrouble.store(static_cast<int>(SdrPlayServiceTrouble::OpenFailed),
                                 std::memory_order_release);
        // ...AND WHAT WINDOWS SAYS THE SERVICE IS DOING (0.99.55). Asked
        // AFTER the session mutex is let go - the Service Control Manager is
        // local and fast, but it is not ours, and nothing else should queue
        // behind it. This runs on the enumeration's bounded worker or on
        // open()'s caller, never on a stream callback.
        lk.unlock();
        const SdrPlayServiceStatus service = querySdrPlayServiceAndNote();
        if (serviceAdvice != nullptr) { *serviceAdvice = sdrPlayServiceAdvice(service); }
        return false;
    }
    float ver = 0.0f;
    const abi::ErrT verr = api.ApiVersion(&ver);
    if (verr != abi::Success) {
        api.Close();
        error = "the SDRplay API would not report its version: " + errText(api, verr);
        return false;
    }
    if (!abi::versionAtLeast(ver, abi::kMinApiVersion)) {
        api.Close();
        error = sdrPlayApiAdvice(true, ver);
        return false;
    }
    api.version = ver;
    api.sessions = 1;
    // The service answered: whatever it last failed for is over.
    api.serviceTrouble.store(static_cast<int>(SdrPlayServiceTrouble::None),
                             std::memory_order_release);
    return true;
}

std::unique_lock<std::mutex> tryLockSession(const abi::Api& api, std::chrono::milliseconds bound);

void sessionRelease(const abi::Api& api) {
    // In a lost session the mutex may be held for good by an abandoned worker (inside Close): wait a bounded time and
    // leave the reference orphaned rather than hang another radio's close behind it.
    std::unique_lock<std::mutex> lk = api.sessionLostFlag.load(std::memory_order_acquire)
                                          ? tryLockSession(api, std::chrono::milliseconds(100))
                                          : std::unique_lock<std::mutex>(api.sessionMutex);
    if (!lk.owns_lock()) { return; }
    if (api.sessions <= 0) { return; }
    --api.sessions;
    if (api.sessions == 0 && api.Close != nullptr) {
        api.Close();
        api.version = 0.0f;
    }
}

// THE PROCESS'S SESSION IS FINISHED, NOT JUST THIS DEVICE'S (0.99.28).
//
// The file header has always said that once a worker is abandoned inside the
// vendor DLL, or the service declares itself gone, "this process's SDRplay
// session is finished until FoxSDR is restarted" - but only the device that saw
// it obeyed. Its session is ORPHANED rather than released (closing it would be
// another unbounded call into a DLL still holding our thread), so the process
// table's count never returns to zero and every later sessionAcquire handed
// the SAME stale session to the next scan and the next open(). The 0.99.27
// crash report is that scan: an access violation inside the vendor's own
// GetDevices copy (sdrplay_api.dll +7098 -> VCRUNTIME140), minutes after the
// log said a retune had been abandoned and the radio closed without
// ReleaseDevice. Latched on the table, so it is process-wide in the field and
// per-fake in the tests, and logged once.
void markSessionLost(const abi::Api& api, const char* why) {
    // THE LOCK-FREE LATCH FIRST (one chip, one route): the SoapySDR modules'
    // refusal reads it without the session mutex, and it must hold from this
    // instant even if taking that mutex below has to wait behind a worker
    // parked inside sdrplay_api_Open.
    const bool first = !api.sessionLostFlag.exchange(true, std::memory_order_acq_rel);
    {
        // BOUNDED: an abandoned Close worker holds this mutex for good (item 2 of the review); the lock-free latch above is what
        // every reader consults first, so the bool is only a mirror.
        std::unique_lock<std::mutex> lk = tryLockSession(api, std::chrono::milliseconds(100));
        if (lk.owns_lock()) { api.sessionLost = true; }
    }
    api.serviceTrouble.store(static_cast<int>(SdrPlayServiceTrouble::SessionLost),
                             std::memory_order_release);
    if (first) {
        core::diagWarnf("source: SDRplay API session lost - %s; no further SDRplay API calls are "
                        "made until FoxSDR is restarted",
                        why);
    }
}

// THE SESSION MUTEX IS HELD ACROSS VENDOR CALLS THAT TAKE NO TIMEOUT
// (sessionAcquire across sdrplay_api_Open, sessionRelease across
// sdrplay_api_Close), and an enumeration worker that kEnumerateWait abandons
// is parked inside one of them with the mutex STILL HELD - for good, if the
// service never answers. So no thread that must stay responsive - the GUI's
// scan, every setter - may BLOCK on it. This is the one way to ask for it:
// try, wait at most `bound` for a holder that is merely slow, and hand back an
// unlocked lock when there is none, which the caller answers from somewhere
// else (a hold-off, an atomic, "not known"). The 0.99.81 freeze was a plain
// lock_guard here; see tests/test_sdrplay_source.cpp section 12e.
std::unique_lock<std::mutex> tryLockSession(const abi::Api& api, std::chrono::milliseconds bound) {
    std::unique_lock<std::mutex> lk(api.sessionMutex, std::try_to_lock);
    const auto deadline = std::chrono::steady_clock::now() + bound;
    while (!lk.owns_lock() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        (void) lk.try_lock();
    }
    return lk;
}

// FROM THE LATCH, NOT THE MUTEX. markSessionLost sets sessionLostFlag before it
// takes the mutex to set `sessionLost`, and nothing else ever sets either, so
// the flag is the field's superset the instant it matters. This is asked by
// every control on the GUI thread (refuseIfVendorUnreachableLocked) and by
// every scan, so it must never queue behind a worker parked in Open.
bool sessionIsLost(const abi::Api& api) {
    return api.sessionLostFlag.load(std::memory_order_acquire);
}

}  // namespace

// A STOP WHOSE sdrplay_api_Uninit IS LATE (0.99.119). The stop returned at kControlWait as it always has; the answer is listened for until kControlGrace, and
// only if it never comes is the session lost. Shared by the source (which may be closed, or destroyed, in the meantime) and the thread that collects it.
struct SdrPlayLateUninit {
    std::mutex mutex;
    bool settled = false;       // answered, or given up
    bool closed = false;        // closeDevice() ran first: ReleaseDevice and the session reference are the collector's
    abi::DeviceT device{};
    bool selected = false;
    bool sessionHeld = false;
    std::string serial;
    const void* owner = nullptr;  // the source, as a key only: never dereferenced here
};

namespace {

void collectLateUninit(std::shared_ptr<SdrPlayLateUninit> late, std::future<abi::ErrT> answer, const abi::Api* table, std::chrono::milliseconds left,
                       long long graceMs) {
    const bool answered = answer.wait_for(left) == std::future_status::ready;
    if (!answered) {
        markSessionLost(*table, "a worker was abandoned inside sdrplay_api_Uninit");
        core::diagWarnf("source: SDRplay stop abandoned - the service did not answer within %lld ms; the radio is released", graceMs);
    } else {
        const abi::ErrT err = answer.get();
        if (err == abi::Success || err == abi::NotInitialised) {
            core::diagLogf("source: SDRplay stop answered late; the radio can be used again");
        } else {
            core::diagWarnf("source: SDRplay Uninit failed - %s", errText(*table, err).c_str());
            rre::noteVendorCallFault(late->owner, "sdrplay", "uninit", "Uninit failed: " + errText(*table, err), false);
            if (err == abi::ServiceNotResponding) { markSessionLost(*table, "the service answered sdrplay_api_ServiceNotResponding"); }
        }
    }

    // The hold on scans, opens and other radios is let go only after whatever this thread still has to send.
    const auto letGo = [table]() {
        std::unique_lock<std::mutex> lk = tryLockSession(*table, std::chrono::milliseconds(100));
        if (lk.owns_lock() && table->controlsInFlight > 0) { --table->controlsInFlight; }
        table->uninitsInFlight.fetch_sub(1, std::memory_order_acq_rel);
    };
    {
        std::lock_guard<std::mutex> lk(late->mutex);
        if (!late->closed) {
            letGo();
            late->settled = true;   // the source still has its device: its next start or close is an ordinary one
            return;
        }
        late->settled = true;
    }
    if (sessionIsLost(*table)) {
        core::diagWarnf("source: SDRplay closed without ReleaseDevice - the radio stays selected in the service until it is restarted");
        rre::noteVendorCallFault(late->owner, "sdrplay", "release", "closed without ReleaseDevice: the radio stays selected in the service until it is restarted", false);
    } else {
        // Bounded like every teardown of a service that has just been slow.
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> released = done->get_future();
        std::thread([done, table, late]() {
            if (late->selected && table->ReleaseDevice != nullptr) {
                const abi::ErrT err = table->ReleaseDevice(&late->device);
                if (err != abi::Success) {
                    core::diagWarnf("source: SDRplay ReleaseDevice failed - %s", errText(*table, err).c_str());
                    rre::noteVendorCallFault(late->owner, "sdrplay", "release", "ReleaseDevice failed: " + errText(*table, err), false);
                }
            }
            if (late->sessionHeld) { sessionRelease(*table); }
            done->set_value();
        }).detach();
        if (released.wait_for(SdrPlaySource::kControlWait) != std::future_status::ready) {
            markSessionLost(*table, "the radio was closed with its session orphaned");
        }
    }
    heldSerialRelease(*table, late->serial, late->owner);
    letGo();
}

}  // namespace

// --- the pure halves ------------------------------------------------------

std::string sdrPlayModelName(unsigned char hwVer) {
    switch (hwVer) {
        case abi::kRsp1: return "RSP1";
        case abi::kRsp1A: return "RSP1A";
        case abi::kRsp1B: return "RSP1B";
        case abi::kRsp2: return "RSP2";
        case abi::kRspDuo: return "RSPduo";
        case abi::kRspDx: return "RSPdx";
        case abi::kRspDxR2: return "RSPdx-R2";
        default: break;
    }
    // A number the user can quote is worth more than the word UNKNOWN: it is
    // what tells us which model SDRplay shipped after this was written.
    char buf[32];
    std::snprintf(buf, sizeof(buf), "RSP (hw %u)", static_cast<unsigned>(hwVer));
    return std::string(buf);
}

std::string sdrPlayLabel(const abi::DeviceT& dev) {
    // SerNo is a fixed-size char array the service fills; it is not promised
    // to be terminated if it were ever full, so bound the read.
    const std::size_t maxLen = sizeof(dev.SerNo);
    std::size_t len = 0;
    while (len < maxLen && dev.SerNo[len] != '\0') { ++len; }
    const std::string serial(dev.SerNo, len);
    std::string label = "SDRplay " + sdrPlayModelName(dev.hwVer);
    if (!serial.empty()) { label += " (serial " + serial + ")"; }
    return label;
}

std::vector<std::string> sdrPlayAntennas(unsigned char hwVer, abi::RspDuoModeT duoMode) {
    switch (hwVer) {
        case abi::kRsp2:
            return {"Antenna A", "Antenna B", "Hi-Z"};
        case abi::kRspDx:
        case abi::kRspDxR2:
            return {"Antenna A", "Antenna B", "Antenna C"};
        case abi::kRspDuo:
            // Single-tuner is the mode this stage selects; the dual-tuner,
            // master and slave modes are a second receiver's worth of work and
            // the Source section has one column for one radio.
            if (duoMode == abi::RspDuoMode_Single_Tuner || duoMode == abi::RspDuoMode_Unknown) {
                // "Hi-Z" is tuner 1's AM port (setRspDuoAntennaLocked).
                return {"Tuner 1", "Tuner 2", "Hi-Z"};
            }
            return {"Tuner 1"};
        default: break;
    }
    return {"RX"};
}

int sdrPlayLnaStateCount(unsigned char hwVer) {
    // SoapySDRPlay3 Settings.cpp getGainRange states the MAXIMUM LNAstate per
    // model; the count is that plus one. These are the broadest band's: what a
    // TUNED radio has is sdrPlayLnaStateCountAt's.
    switch (hwVer) {
        case abi::kRsp1: return 4;    // 0..3
        case abi::kRsp2: return 9;    // 0..8
        case abi::kRspDuo: return 10; // 0..9
        case abi::kRsp1A: return 10;  // 0..9
        case abi::kRsp1B: return 10;  // 0..9
        case abi::kRspDx: return 28;  // 0..27
        case abi::kRspDxR2: return 28;
        default: break;
    }
    return 10;
}

// LNA STATES BY BAND: SDRplay API Specification 3.15, section 5 "Gain Reduction Tables" (the same numbers as the *_NUM_LNA_STATES* constants of 2.6.1 to
// 2.9.1). THE SERVICE DOES NOT CLAMP: a state the tuned band does not have is answered sdrplay_api_OutOfRange. The tables do not say which band a boundary
// frequency belongs to, so on a boundary the smaller count is the answer.
int sdrPlayLnaStateCountAt(unsigned char hwVer, double rfHz, bool hiZ, bool hdr) {
    if (hiZ && (hwVer == abi::kRsp2 || hwVer == abi::kRspDuo)) {
        return abi::kRspDuoHiZLnaStates;  // RSPII_NUM_LNA_STATES_AMPORT and RSPDUO_NUM_LNA_STATES_AMPORT are both 5
    }
    if (hdr && (hwVer == abi::kRspDx || hwVer == abi::kRspDxR2) && rfHz < 2.0e6) { return 22; }

    struct Band {
        double topHz;
        int states;
    };
    constexpr double kAbove = std::numeric_limits<double>::infinity();
    static constexpr Band kRsp1ABands[] = {{60e6, 7}, {1000e6, 10}, {kAbove, 9}};   // the RSPduo's 50 ohm ports have the same
    static constexpr Band kRsp1BBands[] = {{50e6, 7}, {1000e6, 10}, {kAbove, 9}};
    static constexpr Band kRsp2Bands[] = {{420e6, 9}, {kAbove, 6}};
    static constexpr Band kRspDxBands[] = {{12e6, 19},  {50e6, 20},   {60e6, 25}, {250e6, 27},
                                           {420e6, 28}, {1000e6, 21}, {kAbove, 19}};
    const Band* b = nullptr;
    switch (hwVer) {
        case abi::kRsp1A:
        case abi::kRspDuo: b = kRsp1ABands; break;
        case abi::kRsp1B: b = kRsp1BBands; break;
        case abi::kRsp2: b = kRsp2Bands; break;
        case abi::kRspDx:
        case abi::kRspDxR2: b = kRspDxBands; break;
        default: return sdrPlayLnaStateCount(hwVer);  // the RSP1 has four everywhere
    }
    while (rfHz > b->topHz) { ++b; }
    return (rfHz == b->topHz) ? std::min(b[0].states, b[1].states) : b->states;
}

std::vector<double> sdrPlaySupportedRatesHz() {
    return {62500.0,  96000.0,  125000.0, 192000.0,  250000.0,  384000.0,  500000.0,
            768000.0, 1000000.0, 2000000.0, 2048000.0, 3000000.0, 4000000.0, 5000000.0,
            6000000.0, 7000000.0, 8000000.0, 9000000.0, 10000000.0};
}

abi::BwMHzT sdrPlayBwForRate(double r) {
    if (r < 300000.0) { return abi::BW_0_200; }
    if (r < 600000.0) { return abi::BW_0_300; }
    if (r < 1536000.0) { return abi::BW_0_600; }
    if (r < 5000000.0) { return abi::BW_1_536; }
    if (r < 6000000.0) { return abi::BW_5_000; }
    if (r < 7000000.0) { return abi::BW_6_000; }
    if (r < 8000000.0) { return abi::BW_7_000; }
    return abi::BW_8_000;
}

bool sdrPlayRatePlan(double outputRateHz, SdrPlayRatePlan& out) {
    // EVERY PLAN IS ZERO-IF, AND ITS OUTPUT RATE IS fsHz / decM - the only
    // arithmetic the SDRplay API specification gives (v3.15, sdrplay_api_Init:
    // of the processing chain's stages only Decimate is said to change the
    // rate). The ADC is never run below 2 MS/s, the API's own default fsHz.
    //
    // WHY NOT THE 6 MHz LOW-IF FRONT END ANY MORE (0.99.44, GitHub issue 5).
    // Through 0.99.43 the binary fractions of 2 MS/s were taken, as
    // SoapySDRPlay3's getInputSampleRateAndDecimation takes them, from a
    // 6 MHz ADC at the 1.62 MHz low IF, on the reference's assumption that
    // the service down-converts AND divides by three. Two RSP2 field logs say
    // it delivered the ADC rate: 359978976 samples in 178561 blocks of 2016
    // in a minute (0.99.27) and 168956928 samples in 83808 blocks of 2016 in
    // the 28.2 s before the stream stopped (0.99.43) - 6.0 MS/s each time,
    // while FoxSDR called the radio 2 MS/s and built its chain for that. The
    // specification says nothing about what low-IF delivers, and no RSP here
    // can say it either; zero-IF leaves no room for the disagreement. What it
    // costs is the low-IF mode's freedom from a centre spike, which the API's
    // DC correction (on, see applyKnownStateLocked) exists to remove.
    // tests/test_sdrplay_source.cpp holds every plan to fsHz / decM.
    const long long r = static_cast<long long>(std::llround(outputRateHz));
    out = SdrPlayRatePlan{};
    out.bwType = sdrPlayBwForRate(static_cast<double>(r));

    switch (r) {
        case 62500:
        case 125000:
        case 250000:
        case 500000:
        case 1000000: {
            // A 2 MS/s zero-IF front end decimated by a power of two, with
            // the wide-band decimation filter the reference pairs with every
            // zero-IF decimation (the audio rates below).
            out.ifType = abi::IF_Zero;
            out.decM = static_cast<unsigned int>(2000000 / r);  // 32, 16, 8, 4, 2
            out.decEnable = 1;
            out.wideBandSignal = 1;
            out.fsHz = 2000000.0;
            return true;
        }
        case 2000000:
            // The API's own default: 2 MHz zero-IF, nothing decimated.
            out.ifType = abi::IF_Zero;
            out.decM = 1;
            out.decEnable = 0;
            out.fsHz = 2000000.0;
            return true;
        case 96000:
        case 192000:
        case 384000:
        case 768000: {
            out.ifType = abi::IF_Zero;
            out.decM = static_cast<unsigned int>(3072000 / r);  // 32, 16, 8, 4
            out.decEnable = 1;
            out.wideBandSignal = 1;
            out.fsHz = static_cast<double>(r) * out.decM;
            return true;
        }
        default: break;
    }

    // Above 2 MS/s the ADC runs at the output rate and nothing is decimated.
    for (double supported : sdrPlaySupportedRatesHz()) {
        if (std::llround(supported) == r && r > 2000000) {
            out.ifType = abi::IF_Zero;
            out.decM = 1;
            out.decEnable = 0;
            out.fsHz = static_cast<double>(r);
            return true;
        }
    }
    return false;
}

// --- enumeration ----------------------------------------------------------

namespace {

// THE HOLD-OFF, which is process-scope for the same reason the skip sentence
// is: there is one SDRplay API per process and one Source section looking at
// it. Zero means "not held off", which is the state every process starts in -
// so clearing it in a test restores the initial state rather than destroying
// something init() built.
std::mutex& holdOffMutex() {
    static std::mutex m;
    return m;
}
std::chrono::steady_clock::time_point& holdOffUntil() {
    static std::chrono::steady_clock::time_point t{};
    return t;
}

bool enumerationHeldOffAt(std::chrono::steady_clock::time_point now) {
    std::lock_guard<std::mutex> lk(holdOffMutex());
    return holdOffUntil() != std::chrono::steady_clock::time_point{} && now < holdOffUntil();
}

void armEnumerationHoldOff(std::chrono::steady_clock::time_point now) {
    std::lock_guard<std::mutex> lk(holdOffMutex());
    holdOffUntil() = now + kEnumerateHoldOff;
}

// Back to the state every process starts in. The tests' reset, and the
// service restart's (sdrPlayApplyServiceRestart): a hold-off armed against the
// service that was just restarted guards nothing.
void clearEnumerationHoldOff() {
    std::lock_guard<std::mutex> lk(holdOffMutex());
    holdOffUntil() = std::chrono::steady_clock::time_point{};
}

// The vendor half: everything that can block forever. Runs on the caller's
// thread when the service is healthy and on an abandoned worker when it is
// not, which is why it takes nothing by reference except the table itself -
// the table is process-scope and outlives any worker left inside it.
std::vector<NativeDeviceInfo> enumerateSdrPlayVendor(const abi::Api& api, std::string& skip) {
    std::vector<NativeDeviceInfo> out;
    skip.clear();
    std::string error;
    std::string serviceAdvice;
    if (!sessionAcquire(api, error, &serviceAdvice)) {
        core::diagLogf("source: SDRplay enumeration skipped - %s", error.c_str());
        // ...AND THE SCREEN GETS THE SAME SENTENCE THE LOG JUST GOT. Kept
        // verbatim rather than re-derived in the panel: the too-old case
        // knows a version number that only this call learned, and nothing
        // above this line can find it out again without opening the API a
        // second time. See sdrPlayLastEnumerationSkip.
        //
        // Plus, when Open itself failed, what Windows says the service is
        // doing (0.99.55) - the log has that on a line of its own.
        skip = serviceAdvice.empty() ? error : (error + " " + serviceAdvice);
        return out;
    }

    abi::DeviceT devs[abi::kMaxDevices];
    std::memset(devs, 0, sizeof(devs));
    unsigned int n = 0;

    const abi::ErrT lerr = api.LockDeviceApi();
    if (lerr != abi::Success) {
        core::diagWarnf("source: SDRplay LockDeviceApi failed - %s", errText(api, lerr).c_str());
        sessionRelease(api);
        return out;
    }
    const abi::ErrT gerr = api.GetDevices(devs, &n, abi::kMaxDevices);
    api.UnlockDeviceApi();

    if (gerr != abi::Success) {
        core::diagWarnf("source: SDRplay GetDevices failed - %s", errText(api, gerr).c_str());
        sessionRelease(api);
        return out;
    }

    float ver = 0.0f;
    {
        std::lock_guard<std::mutex> lk(api.sessionMutex);
        ver = api.version;
    }
    // `valid` is padding before 3.08, so believing it on an older API would
    // hide every device behind a byte that means nothing.
    const bool trustValid = abi::versionAtLeast(ver, abi::kValidFieldSinceVersion);

    if (n > abi::kMaxDevices) { n = abi::kMaxDevices; }
    // The index counts only the devices that made it into the list, because
    // that is what open()'s "index=N" counts. Counting raw slots here and
    // valid ones there would make "index=1" mean two different radios on a bus
    // where one device is busy.
    unsigned int listed = 0;
    for (unsigned int i = 0; i < n; ++i) {
        if (trustValid && devs[i].valid == 0) { continue; }
        NativeDeviceInfo info;
        info.driver = "sdrplay";
        info.label = sdrPlayLabel(devs[i]);
        const std::size_t maxLen = sizeof(devs[i].SerNo);
        std::size_t len = 0;
        while (len < maxLen && devs[i].SerNo[len] != '\0') { ++len; }
        if (len > 0) {
            info.args = "serial=" + std::string(devs[i].SerNo, len);
        } else {
            char buf[24];
            std::snprintf(buf, sizeof(buf), "index=%u", listed);
            info.args = buf;
        }
        ++listed;
        out.push_back(std::move(info));
    }

    sessionRelease(api);
    return out;
}

// What the worker hands back. Held through a shared_ptr so that abandoning the
// worker cannot leave it writing into the caller's stack frame.
struct EnumerateResult {
    std::vector<NativeDeviceInfo> devices;
    std::string skip;
};

}  // namespace

const char* sdrPlayServiceHungSentence() {
    // The number in the sentence is kEnumerateWait, spelled out rather than
    // formatted, because this string is pinned by a test and a formatted one
    // would drift out of step with the constant silently either way.
    static_assert(kEnumerateWait == std::chrono::milliseconds(3000),
                  "the sentence below quotes three seconds");
    return "the SDRplay service did not answer within 3 s - restart the SDRplay API service";
}

const char* sdrPlayControlHungSentence() {
    // As above: the number is kControlGrace, spelled out and pinned, because
    // a formatted sentence and a changed constant drift apart in silence. It
    // was kControlWait's one second until 0.99.50; a control is now given up
    // only once the grace for a late answer has run out, so the grace is what
    // the sentence has to quote.
    static_assert(SdrPlaySource::kControlGrace == std::chrono::milliseconds(10000),
                  "the sentence below quotes ten seconds");
    // "...THEN RESTART FoxSDR", not "then open the radio again" (0.99.36):
    // an abandoned control marks the process's session lost (0.99.28), and a
    // lost session refuses every open until FoxSDR restarts - so the old
    // instruction closed the dead radio, failed to open it, and left the user
    // on the signal generator for having followed it.
    return "the SDRplay service did not answer within 10 s - restart the SDRplay API service, "
           "then restart FoxSDR";
}

const char* sdrPlayControlPendingSentence() {
    static_assert(SdrPlaySource::kControlGrace == std::chrono::milliseconds(10000),
                  "the sentence below quotes ten seconds");
    return "the SDRplay service has not yet answered the last change - FoxSDR is waiting up to "
           "10 s for it; try again in a moment";
}

void SdrPlaySource::setControlGraceForTest(std::chrono::milliseconds g) {
    controlGraceMs_.store(g.count(), std::memory_order_relaxed);
}

const char* sdrPlayStreamStalledSentence() {
    // The number is kStreamStallLimit, spelled out and pinned like the two
    // above.
    static_assert(SdrPlaySource::kStreamStallLimit == std::chrono::milliseconds(5000),
                  "the sentence below quotes five seconds");
    // After a stall START is REFUSED and never calls sdrplay_api_Init (an unbounded vendor call on a service that just went quiet; NotInitialised
    // is "Device has not been selected", API specification 3.15, sections 3.15 and 3.16), so the one step is to pick the radio again.
    // Both the stall fault and the START refusal show this one sentence. Whether the restart of FoxSDR can be skipped after a service
    // restart is UNVERIFIED. Kept under ~160 characters so the whole advice survives a prefixed log line (DiagLog::kLineBytes is 192).
    return "the SDRplay service stopped delivering (nothing for 5 s) - pick the radio again; if that fails, "
           "restart the SDRplay API service, then restart FoxSDR";
}

const char* sdrPlaySessionLostSentence() {
    return "the SDRplay service stopped answering while FoxSDR was using it, so FoxSDR will not "
           "call the SDRplay API again until it is restarted - restart the SDRplay API service, "
           "then restart FoxSDR";
}

bool sdrPlayEnumerationHeldOff() {
    return enumerationHeldOffAt(std::chrono::steady_clock::now());
}

void sdrPlayClearEnumerationHoldOffForTest() { clearEnumerationHoldOff(); }

// --- the service behind the API (0.99.55) ---------------------------------

SdrPlayServiceTrouble sdrPlayServiceTrouble(const abi::Api& api) {
    const int t = api.serviceTrouble.load(std::memory_order_acquire);
    switch (t) {
        case static_cast<int>(SdrPlayServiceTrouble::OpenFailed): return SdrPlayServiceTrouble::OpenFailed;
        case static_cast<int>(SdrPlayServiceTrouble::EnumerationHung):
            return SdrPlayServiceTrouble::EnumerationHung;
        case static_cast<int>(SdrPlayServiceTrouble::SessionLost): return SdrPlayServiceTrouble::SessionLost;
        default: break;
    }
    return SdrPlayServiceTrouble::None;
}

bool sdrPlayRestartKeyShown(bool windows, const SdrPlayServiceStatus& service,
                            SdrPlayServiceTrouble trouble, SdrPlayRestartPhase phase) {
    if (!windows || !sdrPlayServiceFound(service)) { return false; }
    return trouble != SdrPlayServiceTrouble::None || phase == SdrPlayRestartPhase::Running;
}

SdrPlayAfterRestart sdrPlayAfterServiceRestart(bool serviceRunning, bool sessionStateKnown,
                                               int sessions, bool sessionLost,
                                               int controlsInFlight) {
    // The service first: until Windows says it is running, there is nothing
    // to reopen and nothing a FoxSDR restart would fix.
    if (!serviceRunning) { return SdrPlayAfterRestart::ServiceNotRunning; }
    // A LOST SESSION IS NEVER REOPENED IN THIS PROCESS. The latch exists
    // because a thread of ours may still be parked inside the vendor DLL for
    // the orphaned device, and a restarted service does not bring it back
    // (see markSessionLost). Restarting FoxSDR is the only clean slate.
    if (sessionLost) { return SdrPlayAfterRestart::RestartFoxSdr; }
    // A state we could not read without waiting, a session still counted
    // (an abandoned scan's worker may hold it) or a control still waiting for
    // its answer: none of those is provably clear, so the same answer.
    if (!sessionStateKnown || sessions > 0 || controlsInFlight > 0) {
        return SdrPlayAfterRestart::RestartFoxSdr;
    }
    return SdrPlayAfterRestart::ReopenInProcess;
}

SdrPlayAfterRestart sdrPlayApplyServiceRestart(const abi::Api& api, bool serviceRunning) {
    bool known = false;
    int sessions = 0;
    bool lost = false;
    int inFlight = 0;
    {
        std::unique_lock<std::mutex> lk(api.sessionMutex, std::try_to_lock);
        if (lk.owns_lock()) {
            known = true;
            sessions = api.sessions;
            lost = api.sessionLost;
            inFlight = api.controlsInFlight;
        }
        // the lock-free latch is the reliable one (S1): the bool mirror is not set when markSessionLost could not take the mutex
        if (api.sessionLostFlag.load(std::memory_order_acquire)) { lost = true; known = true; }
    }
    const SdrPlayAfterRestart what =
        sdrPlayAfterServiceRestart(serviceRunning, known, sessions, lost, inFlight);
    if (what == SdrPlayAfterRestart::ReopenInProcess) {
        // The next scan asks the API again instead of repeating what the dead
        // service last said, or waiting out a hold-off armed against it.
        setEnumerationSkip(std::string());
        clearEnumerationHoldOff();
        api.serviceTrouble.store(static_cast<int>(SdrPlayServiceTrouble::None),
                                 std::memory_order_release);
    }
    return what;
}

float sdrPlayApiVersion(const abi::Api& api) {
    // NO WAIT AT ALL: this is read by AppWindow::scanNative on the GUI thread
    // to compose the panel's advice, and the answer it gives when the mutex is
    // taken - 0, "never asked" - is one that advice already handles.
    std::unique_lock<std::mutex> lk = tryLockSession(api, std::chrono::milliseconds(0));
    return lk.owns_lock() ? api.version : 0.0f;
}

std::vector<NativeDeviceInfo> enumerateSdrPlayWith(const abi::Api& api) {
    // A LOST SESSION BEFORE ANYTHING, and no worker either: nothing is going
    // to be asked, so there is nothing to bound. The 0.99.27 crash was this
    // scan's GetDevices running through a session the driver had already
    // orphaned - see markSessionLost. Unlike the hold-off this never expires.
    if (sessionIsLost(api)) {
        setEnumerationSkip(sdrPlaySessionLostSentence());
        return {};
    }
    // NO LIBRARY, NOTHING TO ASK, SO NOTHING TO WAIT FOR (CF3): no worker, no
    // peek at the session lock and no hold-off. Without this a PC that has no
    // SDRplay API at all started a worker for every listing, and was told "the
    // service did not answer" whenever an earlier worker had been abandoned
    // (the 0.99.117 listing freeze: "sdrplay_api.dll not found", and 30 s later
    // an enumeration abandoned after 3 s).
    if (!api.resolved) {
        const std::string why = sdrPlayApiAdvice(false, 0.0f);
        core::diagLogf("source: SDRplay enumeration skipped - %s", why.c_str());
        setEnumerationSkip(why);
        return {};
    }
    // ...AND A CONTROL STILL WAITING FOR ITS ANSWER (0.99.50): a worker of
    // ours is inside the service, so a scan now would queue behind it on the
    // GUI thread. Held, without a vendor call, until the answer or the grace.
    //
    // ASKED WITHOUT BLOCKING (the 0.99.81 patch-view freeze). The mutex that guards the count is
    // also held by whoever is inside sdrplay_api_Open, and the worker this
    // function abandons is exactly that: a scan after it used to queue here,
    // on the GUI thread, behind a thread nobody will ever wake. So a holder
    // that is merely slow gets kSessionPeekWait; one that is KNOWN to be the
    // abandoned worker (the trouble record is atomic, for this reason) gets
    // none, and the hold-off answers in its place. No new worker either way:
    // it would only queue behind the first, one leaked thread per scan.
    const auto now = std::chrono::steady_clock::now();
    {
        const bool wedged = sdrPlayServiceTrouble(api) == SdrPlayServiceTrouble::EnumerationHung;
        std::unique_lock<std::mutex> lk =
            tryLockSession(api, wedged ? std::chrono::milliseconds(0)
                                       : SdrPlaySource::kSessionPeekWait);
        if (!lk.owns_lock()) {
            if (wedged) {
                // The hold-off has run out but the worker is still in Open:
                // put it back, so the scans after the first minute are as
                // free as the ones before it instead of each paying a probe.
                if (!enumerationHeldOffAt(now)) { armEnumerationHoldOff(now); }
                setEnumerationSkip(sdrPlayServiceHungSentence());
            } else {
                // Someone else's vendor call is still in progress; not an
                // answer, and not a failure - the next scan asks again.
                setEnumerationSkip(sdrPlayControlPendingSentence());
            }
            return {};
        }
        if (api.controlsInFlight > 0) {
            setEnumerationSkip(sdrPlayControlPendingSentence());
            return {};
        }
    }

    // THE HOLD-OFF NEXT, and it touches the API not at all. A service that
    // wedged a moment ago is still wedged, and the source combo scans every
    // time it opens - so without this, each of those would spend another
    // kEnumerateWait of GUI thread and abandon another worker inside it.
    if (enumerationHeldOffAt(now)) {
        // The sentence is re-asserted rather than left standing, because a
        // Soapy scan or another driver's enumeration may have written over it
        // in between and the panel must still say what to do.
        setEnumerationSkip(sdrPlayServiceHungSentence());
        return {};
    }

    // THE VENDOR HALF ON A WORKER, because none of the calls it makes can be
    // cancelled or given a timeout (see the file header). What is bounded is
    // our WAIT on it; the worker itself is either joined, or abandoned and
    // never spoken to again.
    //
    // The promise is a shared_ptr, and that is load-bearing rather than tidy:
    // an abandoned worker outlives this frame, this function and possibly this
    // Source section, so anything it writes into must be owned by the worker
    // too. `api` is safe to capture because the table is process-scope and
    // never unloaded.
    auto result = std::make_shared<std::promise<EnumerateResult>>();
    std::future<EnumerateResult> done = result->get_future();
    std::thread worker([&api, result]() {
        EnumerateResult r;
        r.devices = enumerateSdrPlayVendor(api, r.skip);
        result->set_value(std::move(r));
    });

    if (done.wait_for(kEnumerateWait) != std::future_status::ready) {
        // ABANDONED. Not joined, not killed, not signalled: the thread is
        // parked inside the vendor DLL and there is no handle we can close to
        // bring it back. It holds everything it needs through the shared
        // promise, so it can finish (or not) harmlessly. What this process
        // must never do is call into that API again from here, which is what
        // the hold-off below arranges.
        worker.detach();
        armEnumerationHoldOff(now);
        // Recorded for the RESTART SDRPLAY SERVICE key (0.99.55) - atomically,
        // because the worker just abandoned may be holding the session mutex.
        api.serviceTrouble.store(static_cast<int>(SdrPlayServiceTrouble::EnumerationHung),
                                 std::memory_order_release);
        core::diagWarnf("source: SDRplay enumeration abandoned - %s",
                        sdrPlayServiceHungSentence());
        core::diagLogf("source: SDRplay scans are held off for %lld s",
                       static_cast<long long>(
                           std::chrono::duration_cast<std::chrono::seconds>(kEnumerateHoldOff)
                               .count()));
        setEnumerationSkip(sdrPlayServiceHungSentence());
        return {};
    }

    worker.join();
    EnumerateResult r = done.get();
    // The API answered - whatever it last refused for is over, including a
    // hold-off that has since expired.
    setEnumerationSkip(r.skip);
    return std::move(r.devices);
}

std::vector<NativeDeviceInfo> enumerateSdrPlay() {
    return enumerateSdrPlayWith(processSdrPlayApi());
}

// --- the driver -----------------------------------------------------------

SdrPlaySource::~SdrPlaySource() { closeDevice(); }

void SdrPlaySource::setApiForTest(const abi::Api* api) {
    std::lock_guard<std::mutex> lk(devMutex_);
    api_ = api;
}

const abi::Api& SdrPlaySource::api() const {
    return (api_ != nullptr) ? *api_ : processSdrPlayApi();
}

unsigned long long SdrPlaySource::linksStranded() {
    return g_linksStranded.load(std::memory_order_relaxed);
}

std::weak_ptr<void> SdrPlaySource::lastStrandedLinkForTest() {
    Graveyard& g = graveyard();
    std::lock_guard<std::mutex> lk(g.mutex);
    return g.last;
}

// --- errors ---------------------------------------------------------------

void SdrPlaySource::setErrorOn(Link& link, std::string msg) {
    std::lock_guard<std::mutex> lk(link.errorMutex);
    link.lastError = std::move(msg);
}

void SdrPlaySource::noteFaultOn(Link& link, const char* what, const std::string& detail,
                                bool endsWithStream) {
    {
        std::lock_guard<std::mutex> lk(link.errorMutex);
        link.lastError = std::string(what) + ": " + detail;
        link.faulted = true;
        link.deviceDead = true;
        link.deadWhat = what;
        // Assigned, not or-ed: the LATEST fault decides whether a restart may
        // lower the latch, so a removal after a failure stays a removal.
        link.faultEndsWithStream = endsWithStream;
    }
    rre::noteDeviceFault(link.owner, "sdrplay", what, detail);
    // Wake a read() that is parked: a dead device must not cost the pipeline
    // a whole kReadWait before it hears about it.
    {
        std::lock_guard<std::mutex> lk(link.waitMutex);
    }
    link.waitCv.notify_all();
}

bool SdrPlaySource::noteIfServiceDead(abi::ErrT err, const char* what) {
    if (err != abi::ServiceNotResponding) { return false; }
    // THE SERVICE HAS DECLARED ITSELF GONE, so nothing of ours enters the
    // vendor DLL for this device again - including the teardown's Uninit,
    // ReleaseDevice and Close. See vendorUnreachableLocked(). Called from
    // updateLocked for its own Update, and from stopStreamingLocked for its
    // own Uninit (0.97.1) - every caller holds devMutex_, which every
    // *Locked helper requires.
    serviceGone_ = true;
    // ...and so does nothing else in the process: this device's session is
    // about to be orphaned, and it is the process's one session.
    markSessionLost(api(), "the service answered sdrplay_api_ServiceNotResponding");
    // The same sentence the enumeration skip uses, because it is the same
    // problem and the same remedy: the service, not the radio, is what has to
    // be restarted. Said once here rather than left to the caller's generic
    // "<what> failed: ServiceNotResponding (14)", which reads as a refused
    // request rather than as a receiver that is gone. "THEN RESTART FoxSDR"
    // since 0.99.36: markSessionLost above means opening the radio again is
    // refused until then, which the old "then open the radio again" sent the
    // user straight into.
    noteFaultOn(*link_, what, kServiceStoppedAnsweringSentence);
    core::diagWarnf("source: SDRplay %s - the service stopped answering; the radio is released",
                    what);
    return true;
}

bool SdrPlaySource::teardownMustSkipVendorLocked() const {
    // A STALL IS NOT IN THIS RULE (fault B/C): the service that merely stopped
    // delivering still answered the next controls (NotInitialised, 22 Nov RSP1A), and
    // skipping Uninit/ReleaseDevice left the radio selected in the service, which then
    // reported "no SDRplay device is connected" to every later open. A stall is torn
    // down through bounded calls (teardownIsSuspectLocked). What stays skipped: a
    // thread of ours parked in the DLL, a service that ANSWERED ServiceNotResponding
    // (0.97.1: the ReleaseDevice after it never returned) and a session lost by another
    // radio.
    if (vendorUnreachableLocked()) { return true; }
    // Only for an OPEN radio, as refuseIfVendorUnreachableLocked asks it: a
    // never-opened source has nothing to tear down and must not load the
    // vendor DLL just to find that out.
    return openMirror_.load(std::memory_order_relaxed) &&
           (sessionIsLost(api()) || api().uninitsInFlight.load(std::memory_order_acquire) > 0);
}

bool SdrPlaySource::teardownIsSuspectLocked() const {
    return stalledThisOpen_.load(std::memory_order_acquire);
}

bool SdrPlaySource::refuseIfVendorUnreachableLocked(const char* what) {
    // THE SESSION TOO, not only this object's own flags (the third review of
    // fix/rsp-fallback): with radio B streaming and radio A answered
    // ServiceNotResponding, B's LNA change was taken and sent one Update into
    // the session the process had already declared lost - start() and open()
    // ask sessionIsLost, and until here no setter did. Only for an OPEN radio:
    // a closed one's setters send nothing and refuse anyway, and asking the
    // process table from one would load the vendor DLL just to find that out.
    // Such a refusal falls through to the service sentence below, which names
    // the restart that works.
    // A LATE ANSWER FIRST (0.99.50): one that has arrived gives the radio back
    // before this setter is judged, and a grace that has run out gives it up.
    reapLateControlLocked();
    const bool sessionLost = openMirror_.load(std::memory_order_relaxed) && sessionIsLost(api());
    // A late Uninit, this radio's or another's (0.99.119): held, not given up.
    const bool uninitLate = openMirror_.load(std::memory_order_relaxed) && api().uninitsInFlight.load(std::memory_order_acquire) > 0;
    if (!vendorUnreachableLocked() && !sessionLost && !uninitLate &&
        !streamStalled_.load(std::memory_order_acquire)) {
        return false;
    }
    // The same three sentences, in the same order of precedence, that
    // stopStreamingLocked names the three causes with - after the one that
    // says nothing has been given up yet.
    const char* why = (lateControl_ || (uninitLate && !sessionLost)) ? sdrPlayControlPendingSentence()
                      : controlAbandoned_ ? sdrPlayControlHungSentence()
                      : streamStalled_.load(std::memory_order_acquire)
                          ? sdrPlayStreamStalledSentence()
                          : kServiceStoppedAnsweringSentence;
    // Only the message: faulted()/deviceDead() were raised by whatever made
    // the DLL unreachable, and nothing here is new information about the radio.
    setError(rre::noteControlRefusedText(this, "sdrplay", rre::controlFromText(what), std::string(what) + " refused: " + why));
    return true;
}

void SdrPlaySource::setError(std::string msg) { setErrorOn(*link_, std::move(msg)); }

void SdrPlaySource::clearError() {
    std::lock_guard<std::mutex> lk(link_->errorMutex);
    link_->lastError.clear();
    link_->faulted = false;
    link_->deviceDead = false;
    link_->deadWhat.clear();
    link_->faultEndsWithStream = false;
}

const char* SdrPlaySource::lastError() const {
    // Returned as a pointer into the Link's own string, which outlives this
    // object; the lock makes the read safe against the service's thread.
    static thread_local std::string copy;
    std::lock_guard<std::mutex> lk(link_->errorMutex);
    copy = link_->lastError;
    return copy.c_str();
}

bool SdrPlaySource::faulted() const {
    std::lock_guard<std::mutex> lk(link_->errorMutex);
    return link_->faulted;
}

bool SdrPlaySource::deviceDead() const {
    std::lock_guard<std::mutex> lk(link_->errorMutex);
    return link_->deviceDead;
}

std::string SdrPlaySource::faultedWhile() const {
    std::lock_guard<std::mutex> lk(link_->errorMutex);
    return link_->deadWhat;
}

void SdrPlaySource::setName(std::string n) {
    std::lock_guard<std::mutex> lk(nameMutex_);
    name_ = std::move(n);
}

const char* SdrPlaySource::name() const {
    static thread_local std::string copy;
    std::lock_guard<std::mutex> lk(nameMutex_);
    copy = name_;
    return copy.c_str();
}

std::string SdrPlaySource::serialNo() const {
    std::lock_guard<std::mutex> lk(nameMutex_);
    return serial_;
}

// --- the callbacks --------------------------------------------------------

namespace {

std::int64_t steadyNowNs() {
    return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
}

// A window's two lines into the log, the service-gap line straight after the
// health line and at the same level, or nothing when the window had no line.
void writeHealthLines(const std::string& line, const std::string& gapLine, bool warn) {
    if (line.empty()) { return; }
    if (warn) {
        cascade::core::diagWarnf("%s", line.c_str());
        if (!gapLine.empty()) { cascade::core::diagWarnf("%s", gapLine.c_str()); }
    } else {
        cascade::core::diagLogf("%s", line.c_str());
        if (!gapLine.empty()) { cascade::core::diagLogf("%s", gapLine.c_str()); }
    }
}

}  // namespace

void SdrPlaySource::noteBlock(Link& link, std::size_t samples, bool dropped) {
    // THE SERVICE'S THREAD: atomics and nothing else. See Link::cbReads for
    // why this is not the StreamHealth-under-a-mutex it used to be.
    const std::int64_t now = steadyNowNs();
    std::int64_t closed = 0;
    if (link.cbWindowStartNs.compare_exchange_strong(closed, now, std::memory_order_acq_rel)) {
        // This block opens the window, so no gap is measured into it.
        link.cbLastSamplesNs.store(now, std::memory_order_relaxed);
    }
    link.cbReads.fetch_add(1, std::memory_order_relaxed);
    if (samples > 0) {
        link.cbWithSamples.fetch_add(1, std::memory_order_relaxed);
        link.cbSamples.fetch_add(samples, std::memory_order_relaxed);
        const std::int64_t prev = link.cbLastSamplesNs.exchange(now, std::memory_order_relaxed);
        if (prev != 0 && now > prev) {
            const std::int64_t gapMs = (now - prev) / 1000000;
            // The only writer apart from the reader's reset to zero, so a
            // compare-exchange loop is only ever retried against that reset.
            std::int64_t seen = link.cbLongestGapMs.load(std::memory_order_relaxed);
            while (gapMs > seen && !link.cbLongestGapMs.compare_exchange_weak(
                                       seen, gapMs, std::memory_order_relaxed)) {
            }
        }
    }
    if (dropped) { link.cbOverflows.fetch_add(1, std::memory_order_relaxed); }
}

void SdrPlaySource::noteSampleNumber(Link& link, std::uint32_t firstSampleNum,
                                     std::uint32_t numSamples) {
    // THE SERVICE'S THREAD: one load, one compare-exchange, nothing else.
    constexpr std::uint64_t kArmed = std::uint64_t{1} << 32;
    const std::uint64_t armed = link.cbSampleNumExpected.load(std::memory_order_relaxed);
    if (armed != 0) {
        const std::uint32_t expected = static_cast<std::uint32_t>(armed);
        if (firstSampleNum != expected) {
            // uint32 arithmetic, as gr-sdrplay3 does it: a gap that straddles
            // the counter's wrap comes out right, and a service that started
            // its numbering again WITHOUT raising `reset` shows as one gap of
            // nearly 2^32 samples - which is itself the evidence that it did.
            const std::uint32_t missing = firstSampleNum - expected;
            link.cbApiGaps.fetch_add(1, std::memory_order_relaxed);
            // FAULT D: a block that starts BEFORE where the next was due
            // (firstSampleNum < expected in modular terms: the service re-numbered
            // without `reset`, e.g. at a device-removed event) makes `missing` come
            // out near 2^32 - the 4,168,134,599 "samples" of the 22 Nov report.
            // That is no loss of samples; the event is counted, the samples are
            // not, and the block below re-arms the baseline.
            if (missing < 0x80000000u) {
                link.cbApiGapSamples.fetch_add(missing, std::memory_order_relaxed);
            }
        }
    }
    // Arm for the next block. A compare-exchange rather than a store so that a
    // disarm from the control thread that lands between the load above and
    // here (a rate change issued while this block was in flight) wins: the
    // next block then arms afresh instead of being judged against a number
    // from before the change.
    std::uint64_t seen = armed;
    link.cbSampleNumExpected.compare_exchange_strong(
        seen, kArmed | static_cast<std::uint32_t>(firstSampleNum + numSamples),
        std::memory_order_relaxed, std::memory_order_relaxed);
}

std::string SdrPlaySource::healthLineLocked(Link& link, std::string* rateWarning,
                                            std::string* gapLine) {
    if (rateWarning != nullptr) { rateWarning->clear(); }
    if (gapLine != nullptr) { gapLine->clear(); }
    // CLOSED FIRST, then emptied: a block the callback lands in between opens
    // the next window and is counted in one of the two, never lost and never
    // counted twice.
    const std::int64_t start = link.cbWindowStartNs.exchange(0, std::memory_order_acq_rel);
    const std::int64_t last = link.cbLastSamplesNs.exchange(0, std::memory_order_relaxed);
    const std::uint64_t reads = link.cbReads.exchange(0, std::memory_order_relaxed);
    const std::uint64_t withSamples = link.cbWithSamples.exchange(0, std::memory_order_relaxed);
    const std::uint64_t samples = link.cbSamples.exchange(0, std::memory_order_relaxed);
    const std::uint64_t overflows = link.cbOverflows.exchange(0, std::memory_order_relaxed);
    std::int64_t longestGapMs = link.cbLongestGapMs.exchange(0, std::memory_order_relaxed);
    const std::uint64_t apiGaps = link.cbApiGaps.exchange(0, std::memory_order_relaxed);
    const std::uint64_t apiGapSamples = link.cbApiGapSamples.exchange(0, std::memory_order_relaxed);
    StreamHealth& h = link.health;
    const StreamHealth mine = h;
    h = StreamHealth{};
    if (start == 0 || reads == 0) { return std::string(); }

    // WHAT THE SERVICE DELIVERED AGAINST WHAT THE RADIO WAS SET FOR (0.99.44).
    // Measured from the window's first block to its last one carrying
    // samples, so a stall at the end of the window (the 0.99.43 report's five
    // seconds before its Uninit) does not dilute it. At least a second of it,
    // and a quarter off before it is said: a healthy radio's blocks land
    // within milliseconds of their schedule, and the disagreement this exists
    // for was a factor of three.
    const double setRate = link.setRateHz.load(std::memory_order_relaxed);
    const bool rateChanged = link.rateChangedInWindow.exchange(false, std::memory_order_relaxed);
    if (rateWarning != nullptr && setRate > 0.0 && !rateChanged && last > start) {
        const double spanS = static_cast<double>(last - start) / 1e9;
        if (spanS >= 1.0) {
            const double delivered = static_cast<double>(samples) / spanS;
            if (std::fabs(delivered / setRate - 1.0) > 0.25) {
                char wbuf[160];
                std::snprintf(wbuf, sizeof(wbuf),
                              "source: SDRplay delivered %.0f S/s over %.1f s, but FoxSDR set it "
                              "for %.0f S/s",
                              delivered, spanS, setRate);
                *rateWarning = wbuf;
            }
        }
    }

    const std::int64_t now = steadyNowNs();
    if (last != 0 && now > last) {
        const std::int64_t openGap = (now - last) / 1000000;
        if (openGap > longestGapMs) { longestGapMs = openGap; }
    }
    const std::int64_t windowMs = (now > start) ? (now - start) / 1000000 : 0;
    char buf[256];
    // THE SAME FORMAT SoapySource::streamHealthLine WRITES, word for word, so
    // a reader of the diagnostic log does not have to know which driver was
    // open to parse the line. `overflows` keeps its meaning (our ring was
    // full), so a log from before 0.99.84 reads the same as one after it.
    std::snprintf(buf, sizeof(buf),
                  "source: stream health - reads %llu, with samples %llu, timeouts %llu, "
                  "overflows %llu, errors %llu, longest gap %lld ms, %llu samples in %lld s",
                  static_cast<unsigned long long>(reads),
                  static_cast<unsigned long long>(withSamples),
                  static_cast<unsigned long long>(mine.timeouts),
                  static_cast<unsigned long long>(overflows),
                  static_cast<unsigned long long>(mine.errors),
                  static_cast<long long>(longestGapMs),
                  static_cast<unsigned long long>(samples),
                  static_cast<long long>((windowMs + 500) / 1000));
    // THEN, ON A LINE OF ITS OWN, the one thing only this driver can know
    // (0.99.84): the gaps the SERVICE made in its own sample numbering, which
    // no other radio here reports. 0.99.84 put it at the end of the line
    // above, and the first field report that carried it (GitHub issue 6, an
    // RSPduo at 4 MS/s) wrote 194 characters into a log whose lines hold 191:
    // the line was cut, the upload scrub masks every number on a cut line,
    // and the count this exists for reached its reader as "service gaps #".
    // A second line is what airspy_source.cpp does for the same reason; the
    // widest line above is about 165 characters, this one under 70.
    if (gapLine != nullptr) {
        char gbuf[96];
        std::snprintf(gbuf, sizeof(gbuf), "source: SDRplay service gaps %llu (%llu samples)",
                      static_cast<unsigned long long>(apiGaps),
                      static_cast<unsigned long long>(apiGapSamples));
        *gapLine = gbuf;
    }
    return std::string(buf);
}

void SdrPlaySource::maybeWriteHealth(Link& link) {
    // THE PIPELINE'S SOURCE THREAD, from read(). Writing the log here can wait
    // behind a slow disk or another thread's line, and that is fine: this
    // thread's lateness is absorbed by the ring (a quarter of a second at the
    // fastest rate), where the SERVICE's lateness was a wedged service.
    const std::int64_t start = link.cbWindowStartNs.load(std::memory_order_acquire);
    if (start == 0) { return; }
    std::string line;
    std::string gapLine;
    std::string rateWarning;
    bool warn = false;
    {
        std::lock_guard<std::mutex> lk(link.healthMutex);
        const std::int64_t windowNs =
            std::chrono::duration_cast<std::chrono::nanoseconds>(link.healthWindow).count();
        if (steadyNowNs() - start < windowNs) { return; }
        // A SERVICE GAP IS WORRYING (0.99.84): it is exactly the click the
        // RSPduo airband report heard, so a window holding one is written,
        // and as a warning, where a clean window after the first is not. It
        // does NOT feed the rate warning above: that one exists for a plan
        // mismatch (a factor of three), and samples lost to gaps already
        // lower the delivered rate the honest way - and are now named as
        // gaps, which is the more useful word.
        warn = link.cbOverflows.load(std::memory_order_relaxed) > 0 ||
               link.cbApiGaps.load(std::memory_order_relaxed) > 0 || link.health.errors > 0;
        const bool first = !link.healthEverWritten;
        line = healthLineLocked(link, &rateWarning, &gapLine);
        // A wrong rate is said whether or not the window is otherwise worth
        // a line: it is the one thing in it that invalidates everything the
        // chain built.
        if (!rateWarning.empty()) { core::diagWarnf("%s", rateWarning.c_str()); }
        if (line.empty()) { return; }
        // A line ALWAYS for the first window after a start, so a healthy radio
        // leaves one proving it; after that only for a window with something
        // to report.
        if (!(warn || first)) { return; }
        link.healthEverWritten = true;
    }
    writeHealthLines(line, gapLine, warn);
}

void SdrPlaySource::drainEventLogs(Link& link) {
    const unsigned int bits = link.pendingEventLogs.exchange(0, std::memory_order_acq_rel);
    // THE OVERLOAD LINES ARE THROTTLED, THE COUNT AND THE ACKNOWLEDGEMENT ARE NOT (0.99.118; a user report: the service re-reported an overload many times a second
    // and the diagnostics log was nearly all of them). The first event after the radio is opened is said at once, with the corrected line when that came too; after that
    // at most one line per interval says how many more there were. Events that arrive between two lines are counted in Link::overloads by the callback as always;
    // this only decides what is WRITTEN, and it runs on the one thread that drains the event logs, so the three throttle fields need no lock.
    {
        const std::uint64_t counted = link.overloads.load(std::memory_order_relaxed);
        const std::uint64_t said = link.overloadsLogged.load(std::memory_order_relaxed);
        if (counted > said) {
            const std::int64_t now = steadyNowNs();
            const std::int64_t last = link.overloadLoggedNs.load(std::memory_order_relaxed);
            const std::int64_t interval = link.overloadLogIntervalNs.load(std::memory_order_relaxed);
            if (last == 0 || now - last >= interval) {
                if (last == 0) {
                    core::diagWarnf("source: SDRplay ADC OVERLOAD - reduce the gain or add attenuation");
                    if ((bits & kEventLogOverloadCorrected) != 0) { core::diagWarnf("source: SDRplay ADC overload corrected"); }
                } else {
                    core::diagWarnf("source: SDRplay ADC OVERLOAD continues - %llu more overload event%s in the last %lld s (reduce the gain or add attenuation)",
                                    static_cast<unsigned long long>(counted - said), counted - said == 1 ? "" : "s", static_cast<long long>((now - last + 500'000'000) / 1'000'000'000));
                }
                link.overloadLoggedNs.store(now, std::memory_order_relaxed);
                link.overloadsLogged.store(counted, std::memory_order_relaxed);
            }
        }
    }
    if (bits == 0) { return; }
    if ((bits & kEventLogRemoved) != 0) {
        core::diagWarnf("source: SDRplay device removed - stopping");
        rre::noteDeviceFault(link.owner, "sdrplay", "the service reported the device removed", "");
    }
    if ((bits & kEventLogFailure) != 0) {
        core::diagWarnf("source: SDRplay device failure - stopping");
    }
    if ((bits & kEventLogMasterLost) != 0) {
        core::diagWarnf("source: SDRplay RSPduo master disappeared - stopping");
        rre::noteDeviceFault(link.owner, "sdrplay", "the RSPduo master tuner went away", "");
    }
}

void SdrPlaySource::streamCallbackA(short* xi, short* xq, abi::StreamCbParamsT* params,
                                    unsigned int numSamples, unsigned int reset, void* ctx) {
    Link* link = static_cast<Link*>(ctx);
    if (link == nullptr) { return; }
    link->inCallback.fetch_add(1, std::memory_order_acq_rel);
    // ANY callback proves the service is still calling us - an acknowledgement
    // with no samples included. One atomic store; see kStreamStallLimit.
    link->lastCallbackNs.store(steadyNowNs(), std::memory_order_relaxed);

    if (params != nullptr) {
        // The service's acknowledgement that a queued Update has taken effect.
        // Latched rather than assigned so a waiting setter cannot miss one
        // that landed in a block it did not look at.
        if (params->grChanged != 0) { link->grChanged.store(1, std::memory_order_relaxed); }
        if (params->rfChanged != 0) { link->rfChanged.store(1, std::memory_order_relaxed); }
        if (params->fsChanged != 0) { link->fsChanged.store(1, std::memory_order_relaxed); }
    }
    // "A re-initialisation has occurred within the API and local buffering
    // should be reset" (the specification's words for `reset`): the sample
    // numbering starts again, so the block that carries it is a new baseline
    // and not a gap. Done whether or not this block has samples.
    if (reset != 0) { link->cbSampleNumExpected.store(0, std::memory_order_relaxed); }

    if (!link->accepting.load(std::memory_order_relaxed) || xi == nullptr || xq == nullptr ||
        numSamples == 0) {
        link->inCallback.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }
    // The service's own account of where this block sits in its stream - the
    // one thing that can tell a block the SERVICE lost from one we did. See
    // Link::cbSampleNumExpected.
    if (params != nullptr) { noteSampleNumber(*link, params->firstSampleNum, numSamples); }

    // Converted HERE, on the service's thread, exactly as every other driver
    // converts on its reader thread: the ring carries finished samples so the
    // pipeline's source thread does nothing but copy.
    //
    // /32768 rather than /32767 - the reference's own scaling
    // (SoapySDRPlay3 Streaming.cpp) and the one that puts the int16 range in
    // [-1, 1) with no value able to reach exactly 1.0.
    constexpr float kScale = 1.0f / 32768.0f;
    // Eight kilobytes on the SERVICE's stack, whose size is not ours to
    // choose; a block bigger than the API ever delivers at once would be a
    // gamble taken on somebody else's thread.
    std::complex<float> block[1024];
    std::size_t written = 0;
    bool dropped = false;
    unsigned int i = 0;
    while (i < numSamples) {
        const std::size_t chunk =
            std::min<std::size_t>(sizeof(block) / sizeof(block[0]), numSamples - i);
        for (std::size_t k = 0; k < chunk; ++k) {
            block[k] = std::complex<float>(static_cast<float>(xi[i + k]) * kScale,
                                           static_cast<float>(xq[i + k]) * kScale);
        }
        const std::size_t took = link->ring.write(block, chunk);
        written += took;
        if (took < chunk) {
            dropped = true;
            link->dropped.fetch_add(chunk - took, std::memory_order_relaxed);
            break;
        }
        i += static_cast<unsigned int>(chunk);
    }

    // THIS THREAD IS THE SERVICE'S, AND IT WAITS ON NOTHING OF OURS (0.99.32).
    // No lock another thread can hold, no log line, no file - the health
    // window is atomics (noteBlock) and read() writes its line. Until 0.99.32
    // the block that closed a window wrote the line from here, through the
    // diagnostic log's lock and an fflush, and two field reports (0.97.0
    // RSPdx, 0.99.27 RSP2) each show exactly ten more blocks after that write
    // and then a service that never delivered again. See
    // tests/test_sdrplay_stall.cpp.
    noteBlock(*link, written, dropped);

    if (written > 0) {
        // Notified WITHOUT waitMutex: see Link::waitCv. Taking it here was the
        // other lock this thread could be made to wait on.
        link->waitCv.notify_one();
    }
    link->inCallback.fetch_sub(1, std::memory_order_acq_rel);
}

void SdrPlaySource::streamCallbackB(short* xi, short* xq, abi::StreamCbParamsT* params,
                                    unsigned int numSamples, unsigned int reset, void* ctx) {
    // Channel B only exists in the RSPduo's dual-tuner mode, which this stage
    // does not select. Accepting its samples into the same ring would
    // interleave two receivers' signal into one stream, so it is dropped on
    // purpose rather than by omission.
    (void) xi;
    (void) xq;
    (void) params;
    (void) numSamples;
    (void) reset;
    (void) ctx;
}

void SdrPlaySource::eventCallback(abi::EventT eventId, abi::TunerSelectT tuner,
                                  abi::EventParamsT* params, void* ctx) {
    Link* linkPtr = static_cast<Link*>(ctx);
    if (linkPtr == nullptr) { return; }
    Link& link = *linkPtr;
    link.inCallback.fetch_add(1, std::memory_order_acq_rel);

    switch (eventId) {
        case abi::GainChange:
            if (params != nullptr) {
                // currGain is the service's own CALIBRATED figure, which with
                // the AGC running is the only honest answer to "what gain is
                // the radio at".
                link.currGainDb.store(params->gainParams.currGain, std::memory_order_relaxed);
                link.haveGainDb.store(true, std::memory_order_relaxed);
            }
            break;

        case abi::PowerOverloadChange: {
            const bool detected =
                params != nullptr &&
                params->powerOverloadParams.powerOverloadChangeType == abi::Overload_Detected;
            if (detected) { link.overloads.fetch_add(1, std::memory_order_relaxed); }
            // Logged by the next read(), not here: the same rule as the stream
            // callback (0.99.32) - this thread is the service's, and the log's
            // lock and file are not ours to make it wait on.
            link.pendingEventLogs.fetch_or(detected ? kEventLogOverload : kEventLogOverloadCorrected,
                                           std::memory_order_acq_rel);
            // THE ACKNOWLEDGEMENT IS NOT OPTIONAL. The service keeps
            // re-reporting an overload until it is acknowledged, so an
            // application that only logs the event gets a log full of it and
            // a service that never moves on.
            //
            // NOT SENT FROM HERE (the repair-round review, 2026-09-28). This
            // callback runs on the SERVICE'S OWN THREAD, and calling
            // sdrplay_api_Update straight from it - as this code, and the
            // vendor's own sdrplay_api_example.c, both do - is a second entry
            // into the same vendor call that every GUI-thread control goes
            // through updateLocked's single bounded worker for, from a
            // thread we neither own nor can bound. DEFENSIVE, not a
            // confirmed-bug fix: SDRplay API Specification v3.15 says
            // nothing about calling Update from inside an event callback
            // (it is simply silent on cross-thread use), and there is no
            // evidence this exact race explains the field reports'
            // sdrplay_api_Fail - see
            // scratchpad/bugs0928/sdrplay/mirics-windex.md for what the
            // field reports' own failure point actually points to instead.
            // What justifies moving it anyway is internal consistency: this
            // codebase's whole SDRplay driver assumes nothing of ours enters
            // that DLL except through one bounded, mutex-serialised path,
            // and the event callback was the one place that did not follow
            // its own rule. So only the TUNER is latched here;
            // drainPendingOverloadAcks(), called from read() on the
            // pipeline's source thread, issues the actual Update through
            // ackOverloadLocked() - bounded, and serialised against every
            // other control by devMutex_ (TRIED, never waited for, so
            // read() cannot be held up behind a control already in flight).
            //
            // ADDRESSED TO THE TUNER THE SERVICE NAMED, which is the tuner the
            // overload is about. link.tuner is the one active at Init, and an
            // RSPduo's tuner can be swapped on a live stream
            // (SwapRspDuoActiveTuner) without the Link being touched - through
            // 0.99.34 an overload on Tuner 2 after such a swap was acknowledged
            // for Tuner 1, so the real one was never cleared. link.tuner is
            // only the fallback for a service that names neither tuner.
            {
                const abi::TunerSelectT ackTuner =
                    (tuner == abi::Tuner_A || tuner == abi::Tuner_B) ? tuner : link.tuner;
                if (ackTuner == abi::Tuner_B) {
                    link.pendingOverloadAckB.store(true, std::memory_order_release);
                } else {
                    link.pendingOverloadAckA.store(true, std::memory_order_release);
                }
            }
            break;
        }

        case abi::DeviceRemoved:
            noteFaultOn(link, "device removed", "the RSP was unplugged or the service released it");
            link.pendingEventLogs.fetch_or(kEventLogRemoved, std::memory_order_acq_rel);
            break;

        case abi::DeviceFailure:
            // A fault of THIS STREAM (0.99.89): the next successful Init
            // supersedes it - see startStreamingLocked. The 0.99.88 RSP2 bundle
            // had the service go on delivering after raising it.
            noteFaultOn(link, "device failure", "the SDRplay service reported a device failure",
                        /*endsWithStream=*/true);
            // THE EARLY-WARNING COUNT (health word `devlatch`): this is the service's thread, so
            // the word is only RAISED - one relaxed atomic OR, no lock, no allocation - and the
            // window's per-frame poll turns it into a count (core/health_events.hpp).
            cascade::core::health::raiseRecovered(cascade::core::health::Recovered::DevLatch);
            link.pendingEventLogs.fetch_or(kEventLogFailure, std::memory_order_acq_rel);
            break;

        case abi::RspDuoModeChange:
            if (params != nullptr &&
                params->rspDuoModeParams.modeChangeType == abi::MasterDllDisappeared) {
                noteFaultOn(link, "master stream lost",
                            "the RSPduo master application closed");
                link.pendingEventLogs.fetch_or(kEventLogMasterLost, std::memory_order_acq_rel);
            }
            break;

        default: break;
    }

    link.inCallback.fetch_sub(1, std::memory_order_acq_rel);
}

// --- open / close ---------------------------------------------------------

abi::RxChannelParamsT* SdrPlaySource::chParamsLocked() const {
    if (deviceParams_ == nullptr) { return nullptr; }
    return (device_.tuner == abi::Tuner_B) ? deviceParams_->rxChannelB : deviceParams_->rxChannelA;
}

bool SdrPlaySource::acquireSessionLocked(std::string& error, std::string* serviceAdvice) {
    if (serviceAdvice != nullptr) { serviceAdvice->clear(); }
    if (sessionHeld_) { return true; }
    if (!sessionAcquire(api(), error, serviceAdvice)) { return false; }
    sessionHeld_ = true;
    float ver = 0.0f;
    {
        std::lock_guard<std::mutex> lk(api().sessionMutex);
        ver = api().version;
    }
    apiVersion_.store(ver, std::memory_order_relaxed);
    return true;
}

void SdrPlaySource::releaseSessionLocked() {
    if (!sessionHeld_) { return; }
    sessionRelease(api());
    sessionHeld_ = false;
    apiVersion_.store(0.0f, std::memory_order_relaxed);
}

bool SdrPlaySource::selectByArgsLocked(const std::string& args) {
    const abi::Api& a = api();
    abi::DeviceT devs[abi::kMaxDevices];
    std::memset(devs, 0, sizeof(devs));
    unsigned int n = 0;

    const abi::ErrT lerr = a.LockDeviceApi();
    if (lerr != abi::Success) {
        setError("SDRplay LockDeviceApi failed: " + errText(a, lerr));
        return false;
    }
    const abi::ErrT gerr = a.GetDevices(devs, &n, abi::kMaxDevices);
    if (gerr != abi::Success) {
        a.UnlockDeviceApi();
        setError("SDRplay GetDevices failed: " + errText(a, gerr));
        return false;
    }
    if (n > abi::kMaxDevices) { n = abi::kMaxDevices; }

    const bool trustValid =
        abi::versionAtLeast(apiVersion_.load(std::memory_order_relaxed), abi::kValidFieldSinceVersion);

    const std::string wantSerial = lowerCopy(argValue(args, "serial"));
    const std::string wantIndex = argValue(args, "index");
    const std::string wantTuner = argValue(args, "tuner");

    int chosen = -1;
    int seen = 0;
    unsigned int notReady = 0;   // listed with valid == 0: "parameter to indicate device is ready to use" (spec 3.15, section 2.1.4)
    for (unsigned int i = 0; i < n; ++i) {
        if (trustValid && devs[i].valid == 0) { ++notReady; continue; }
        const std::size_t maxLen = sizeof(devs[i].SerNo);
        std::size_t len = 0;
        while (len < maxLen && devs[i].SerNo[len] != '\0') { ++len; }
        const std::string serial = lowerCopy(std::string(devs[i].SerNo, len));
        if (!wantSerial.empty()) {
            // A SUFFIX match, not an equality: the short form a user reads off
            // another tool's listing still has to find the radio.
            const bool hit = serial.size() >= wantSerial.size() &&
                             serial.compare(serial.size() - wantSerial.size(), wantSerial.size(),
                                            wantSerial) == 0;
            if (!hit) { continue; }
            chosen = static_cast<int>(i);
            break;
        }
        if (!wantIndex.empty()) {
            if (std::to_string(seen) == wantIndex) {
                chosen = static_cast<int>(i);
                break;
            }
            ++seen;
            continue;
        }
        chosen = static_cast<int>(i);
        break;
    }

    if (chosen < 0) {
        a.UnlockDeviceApi();
        // WHAT THE SERVICE LISTED, in numbers only (0.99.121, lane SQ1, to-fix row 45): "no device matches" was 38 journal rows and nothing in them said whether the
        // service listed nothing ready, a radio that was not ready yet, or another radio's serial number. The line goes only into the report a person sends.
        if (n > 0) {
            core::diagLogf("source: SDRplay lists %u radio(s), %u ready, none of them the one asked for%s", n, n - notReady,
                           notReady > 0 ? std::string(" - ").append(std::to_string(notReady)).append(" listed but not ready yet").c_str() : "");
        }
        // NOT "not connected" for a radio another slot of THIS process holds (the service may no longer list it): say who has it.
        if (heldSerialByAnotherRadio(a, wantSerial, this) && (wantSerial.empty() ? n == 0 : true)) {
            setError(kSerialClaimedSentence);
            return false;
        }
        setError(n == 0 ? "no SDRplay device is connected"
                        : ("no SDRplay device matches '" + args + "'"));
        return false;
    }

    device_ = devs[chosen];

    if (device_.hwVer == abi::kRspDuo) {
        // SINGLE-TUNER IS WHAT THIS STAGE SELECTS, and it is chosen HERE
        // because SelectDevice is where the mode and the tuner are fixed -
        // there is no later call that can change the mode.
        if ((device_.rspDuoMode & abi::RspDuoMode_Single_Tuner) == 0) {
            a.UnlockDeviceApi();
            setError("this RSPduo is already in use by another application");
            return false;
        }
        device_.rspDuoMode = abi::RspDuoMode_Single_Tuner;
        device_.tuner = (wantTuner == "2") ? abi::Tuner_B : abi::Tuner_A;
        device_.rspDuoSampleFreq = 0.0;
    } else {
        device_.rspDuoMode = abi::RspDuoMode_Unknown;
        // A SINGLE-TUNER RSP HAS ONE TUNER, AND IT IS TUNER A (the 0.99.59
        // RSPdx-R2 report). Through 0.99.60 this said Tuner_Neither, and
        // updateLocked() puts device_.tuner into the `tuner` argument of EVERY
        // sdrplay_api_Update - so every live control of every model but the
        // RSPduo asked the service to apply a change to NO tuner. The report's
        // log line shows it ("tuner 0"), followed by a first control that was
        // never answered and a service found stopped.
        //
        // The vendor's own code never does this for a single-tuner model: the
        // example program in the SDRplay API Specification 3.15 (section 4,
        // pp34-36) assigns `tuner` and `rspDuoMode` only for an RSPduo, selects
        // every other device exactly as sdrplay_api_GetDevices listed it and
        // passes `chosenDevice->tuner` to every sdrplay_api_Update; SDRplay's
        // RSPdxR2 ExtIO and SoapySDRPlay3 do the same, and the ExtIO chooses
        // rxChannelA by `tuner == sdrplay_api_Tuner_A`. The specification
        // calls the field the tuner "to be used" (sdrplay_api_DeviceT) and the
        // Update argument the tuner "to apply the update to"; Tuner_Neither is
        // neither.
        //
        // The listed value is kept when it is Tuner_A - which is what the
        // vendor's own clients are handed - and Tuner_A is used when the
        // service lists anything else, which for a model with one tuner can
        // only mean "the one there is". What the service said is logged when
        // it was not Tuner_A, so a field log shows which of the two this was.
        if (device_.tuner != abi::Tuner_A) {
            core::diagLogf(
                "source: SDRplay listed tuner %d for a single-tuner RSP - using Tuner A, the "
                "only tuner it has",
                static_cast<int>(device_.tuner));
            device_.tuner = abi::Tuner_A;
        }
    }

    // ONE OWNER PER RSP IN THIS PROCESS (fault A, the 21 Nov RSPduo): a second radio
    // of this FoxSDR picking the RSP the first one has open got
    // "SelectDevice failed: sdrplay_api_Fail (1)" seven times. Said here, in words,
    // without a vendor call.
    {
        const std::size_t maxLen = sizeof(device_.SerNo);
        std::size_t len = 0;
        while (len < maxLen && device_.SerNo[len] != '\0') { ++len; }
        const std::string serial = lowerCopy(std::string(device_.SerNo, len));
        if (!heldSerialClaim(a, serial, this)) {
            a.UnlockDeviceApi();
            // Two radios sharing one RSP (RSPduo master/slave, API specification 3.15 section 1) is not supported today.
            setError(kSerialClaimedSentence);
            return false;
        }
        heldSerial_ = serial;
    }
    const abi::ErrT serr = a.SelectDevice(&device_);
    a.UnlockDeviceApi();
    if (serr != abi::Success) {
        heldSerialRelease(a, heldSerial_, this);
        heldSerial_.clear();
        // WHAT THE REFUSAL CAME WITH (0.99.121, lane SQ1, to-fix row 32): the specification says a selected device "is no longer available for other applications"
        // (3.7, p.22), so a Fail on a radio this program does not hold itself means another program has it or the service still has it selected. Numbers only.
        core::diagWarnf("source: SDRplay SelectDevice refused (%s) for hardware %u - the service listed %u radio(s); no other radio of this program holds it",
                        errText(a, serr).c_str(), static_cast<unsigned>(device_.hwVer), n);
        setError("SDRplay SelectDevice failed: " + errText(a, serr));
        return false;
    }
    selected_ = true;
    return true;
}

bool SdrPlaySource::getParamsLocked() {
    const abi::Api& a = api();
    if (a.DebugEnable != nullptr) {
        // Off, always. The API's own tracing is per-call and costs more than
        // it tells us; our diagnostics are in this file.
        a.DebugEnable(device_.dev, abi::DbgLvl_Disable);
    }
    deviceParams_ = nullptr;
    const abi::ErrT err = a.GetDeviceParams(device_.dev, &deviceParams_);
    if (err != abi::Success || deviceParams_ == nullptr) {
        setError(rre::noteControlRefusedText(this, "sdrplay", rre::Control::Other, "GetDeviceParams failed: " + errText(a, err)));
        return false;
    }
    if (chParamsLocked() == nullptr) {
        setError("the SDRplay API returned no channel parameters for the selected tuner");
        return false;
    }
    return true;
}

void SdrPlaySource::applyKnownStateLocked() {
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch == nullptr) { return; }

    SdrPlayRatePlan plan;
    sdrPlayRatePlan(2000000.0, plan);

    if (deviceParams_->devParams != nullptr) {
        deviceParams_->devParams->fsFreq.fsHz = plan.fsHz;
        deviceParams_->devParams->ppm = 0.0;
    }
    ch->tunerParams.ifType = plan.ifType;
    ch->tunerParams.bwType = plan.bwType;
    ch->tunerParams.loMode = abi::LO_Auto;
    ch->tunerParams.rfFreq.rfHz = 100000000.0;
    ch->tunerParams.gain.gRdB = 40;
    ch->tunerParams.gain.LNAstate = 0;
    ch->tunerParams.gain.minGr = abi::NORMAL_MIN_GR;
    ch->ctrlParams.decimation.enable = static_cast<unsigned char>(plan.decEnable);
    ch->ctrlParams.decimation.decimationFactor = static_cast<unsigned char>(plan.decM);
    ch->ctrlParams.decimation.wideBandSignal = static_cast<unsigned char>(plan.wideBandSignal);
    ch->ctrlParams.agc.enable = abi::AGC_DISABLE;
    ch->ctrlParams.agc.setPoint_dBfs = -60;
    // Both corrections ON: a zero-IF front end without DC and IQ correction
    // puts a carrier in the middle of the display and its own image beside
    // every signal. The API does them in the service; there is nothing to gain
    // by doing them again here.
    ch->ctrlParams.dcOffset.DCenable = 1;
    ch->ctrlParams.dcOffset.IQenable = 1;
    // The tuner's own DC tracking, at the settings the reference uses while
    // streaming (SoapySDRPlay3 activateStream).
    ch->tunerParams.dcOffsetTuner.dcCal = 4;
    ch->tunerParams.dcOffsetTuner.speedUp = 0;
    ch->tunerParams.dcOffsetTuner.trackTime = 63;

    ch->rsp1aTunerParams.biasTEnable = 0;
    ch->rsp2TunerParams.biasTEnable = 0;
    ch->rsp2TunerParams.amPortSel = abi::Rsp2_AMPORT_2;
    ch->rsp2TunerParams.antennaSel = abi::Rsp2_ANTENNA_A;
    ch->rsp2TunerParams.rfNotchEnable = 0;
    ch->rspDuoTunerParams.biasTEnable = 0;
    ch->rspDuoTunerParams.tuner1AmPortSel = abi::RspDuo_AMPORT_2;
    ch->rspDuoTunerParams.tuner1AmNotchEnable = 0;
    ch->rspDuoTunerParams.rfNotchEnable = 0;
    ch->rspDuoTunerParams.rfDabNotchEnable = 0;

    if (deviceParams_->devParams != nullptr) {
        deviceParams_->devParams->rsp1aParams.rfNotchEnable = 0;
        deviceParams_->devParams->rsp1aParams.rfDabNotchEnable = 0;
        deviceParams_->devParams->rspDxParams.hdrEnable = 0;
        deviceParams_->devParams->rspDxParams.biasTEnable = 0;
        deviceParams_->devParams->rspDxParams.antennaSel = abi::RspDx_ANTENNA_A;
        deviceParams_->devParams->rspDxParams.rfNotchEnable = 0;
        deviceParams_->devParams->rspDxParams.rfDabNotchEnable = 0;
    }

    sampleRateHz_.store(2000000.0, std::memory_order_relaxed);
    centerFrequencyHz_.store(100000000.0, std::memory_order_relaxed);
    ifReductionDb_.store(40, std::memory_order_relaxed);
    lnaState_.store(0, std::memory_order_relaxed);
    autoGain_.store(false, std::memory_order_relaxed);
    agcSetPoint_.store(-60, std::memory_order_relaxed);
    biasT_.store(false, std::memory_order_relaxed);
    rfNotch_.store(false, std::memory_order_relaxed);
    dabNotch_.store(false, std::memory_order_relaxed);
    hdrMode_.store(false, std::memory_order_relaxed);
}

bool SdrPlaySource::open(const std::string& args) {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (openMirror_.load(std::memory_order_relaxed)) {
        setError("this SDRplay source is already open");
        return false;
    }
    clearError();
    // A fresh session is a fresh device: the same judgement clearError() makes
    // about deviceDead, applied to the control seam. Whatever we abandoned
    // belongs to the device that was open before this one.
    controlAbandoned_ = false;
    serviceGone_ = false;
    streamStalled_.store(false, std::memory_order_release);
    stalledThisOpen_.store(false, std::memory_order_release);

    std::string error;
    std::string serviceAdvice;
    if (!acquireSessionLocked(error, &serviceAdvice)) {
        // The panel gets the service's state as well (0.99.55); the log line
        // below keeps the driver's own sentence, and the state is logged on a
        // line of its own, once per change (noteSdrPlayServiceStatus).
        setError(serviceAdvice.empty() ? error : (error + " " + serviceAdvice));
        if (error == sdrPlaySessionLostSentence()) {
            // SHORTER THAN THE SENTENCE, as start()'s refusal is (0.99.44,
            // GitHub issue 5): prefixed, the sentence is wider than a log line
            // (DiagLog::kLineBytes), and the 0.99.43 report's copy of it ended
            // "...until it is restarted - restart " - the instruction cut off.
            // The panel still gets the whole sentence through lastError().
            core::diagWarnf("source: SDRplay open refused - the SDRplay session was lost earlier; "
                            "restart the SDRplay API service, then FoxSDR");
        } else {
            core::diagWarnf("source: SDRplay open failed - %s", error.c_str());
        }
        return false;
    }

    if (!selectByArgsLocked(args)) {
        releaseSessionLocked();
        core::diagWarnf("source: SDRplay open failed - %s", lastError());
        return false;
    }
    if (!getParamsLocked()) {
        api().ReleaseDevice(&device_);
        selected_ = false;
        heldSerialRelease(api(), heldSerial_, this);
        heldSerial_.clear();
        releaseSessionLocked();
        core::diagWarnf("source: SDRplay open failed - %s", lastError());
        return false;
    }

    applyKnownStateLocked();

    hwVer_.store(device_.hwVer, std::memory_order_relaxed);
    {
        const std::size_t maxLen = sizeof(device_.SerNo);
        std::size_t len = 0;
        while (len < maxLen && device_.SerNo[len] != '\0') { ++len; }
        std::lock_guard<std::mutex> nlk(nameMutex_);
        serial_ = std::string(device_.SerNo, len);
        name_ = "SDRplay " + sdrPlayModelName(device_.hwVer);
        antenna_ = sdrPlayAntennas(device_.hwVer, device_.rspDuoMode).front();
        if (device_.hwVer == abi::kRspDuo) {
            antenna_ = (device_.tuner == abi::Tuner_B) ? "Tuner 2" : "Tuner 1";
        }
    }

    openMirror_.store(true, std::memory_order_relaxed);
    core::diagLogf("source: SDRplay opened %s, API %.2f, tuner %d",
                   sdrPlayModelName(device_.hwVer).c_str(),
                   static_cast<double>(apiVersion_.load(std::memory_order_relaxed)),
                   static_cast<int>(device_.tuner));
    return true;
}

void SdrPlaySource::closeDevice() {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (initialised_) { stopStreamingLocked(); }
    // Never pending past a stop; said anyway, so a close can never leave a
    // worker's grace running on a device that no longer exists (0.99.50).
    reapLateControlLocked();
    giveUpLateControlLocked("the radio was closed while a control was still inside "
                            "sdrplay_api_Update");
    if (handCloseToLateUninitLocked()) { return; }
    // THE SAME RULE AS THE TEARDOWN ABOVE, AND FOR THE SAME REASON:
    // sdrplay_api_ReleaseDevice and sdrplay_api_Close are two more calls into
    // a DLL that is holding a thread of ours, and the 0.96.4 stack is what one
    // such call looks like from the outside.
    // The wider question (0.99.44): a session another radio lost is as
    // finished for this one's ReleaseDevice and Close as its own would be.
    bool unreachable = teardownMustSkipVendorLocked();
    // THE SOFT CASE (fault B/C): the stream went quiet. Release and Close are TRIED
    // on bounded workers instead of skipped (ServiceNotResponding is the HARD case:
    // it stays skipped); only a call that does not return within kControlWait makes
    // this the hard case. Skipping them left the radio selected in the service, which
    // then answered "no SDRplay device is connected" to every later open.
    // THE SOFT CASE IS "THIS OPEN HAS STALLED" (stalledThisOpen_, cleared only by open()), NOT streamStalled_, which a clean Uninit
    // lowers before this line runs (review of 885ebd7e, item 1): a stalled radio's ReleaseDevice and Close are never made unbounded.
    const bool suspect = !unreachable && teardownIsSuspectLocked();
    if (selected_) {
        const abi::Api& a = api();
        if (suspect && a.ReleaseDevice != nullptr) {
            abi::ErrT rerr = abi::Success;
            abi::DeviceT copy = device_;
            const abi::Api* const tbl = &a;
            if (!boundedVendorCallLocked("ReleaseDevice",
                                         [tbl, copy]() mutable { return tbl->ReleaseDevice(&copy); },
                                         rerr)) {
                unreachable = true;
                core::diagWarnf("source: SDRplay closed without ReleaseDevice - the service did not "
                                "answer it; the radio stays selected in the service until it is "
                                "restarted");
                rre::noteVendorCallFault(this, "sdrplay", "release", "closed without ReleaseDevice: the radio stays selected in the service until it is restarted", false);
            } else if (rerr != abi::Success) {
                core::diagWarnf("source: SDRplay ReleaseDevice failed - %s", errText(a, rerr).c_str());
                rre::noteVendorCallFault(this, "sdrplay", "release", "ReleaseDevice failed: " + errText(a, rerr), false);
            } else {
                core::diagLogf("source: SDRplay released the radio after the service went quiet");
            }
        } else if (unreachable) {
            core::diagWarnf(
                "source: SDRplay closed without ReleaseDevice - the radio stays selected in the "
                "service until it is restarted");
            rre::noteVendorCallFault(this, "sdrplay", "release", "closed without ReleaseDevice: the radio stays selected in the service until it is restarted", false);
        } else if (a.ReleaseDevice != nullptr) {
            const abi::ErrT err = a.ReleaseDevice(&device_);
            if (err != abi::Success) {
                core::diagWarnf("source: SDRplay ReleaseDevice failed - %s",
                                errText(a, err).c_str());
                rre::noteVendorCallFault(this, "sdrplay", "release", "ReleaseDevice failed: " + errText(a, err), false);
            }
        }
        selected_ = false;
    }
    deviceParams_ = nullptr;
    device_ = abi::DeviceT{};
    // (not for a source that was never opened: api() would load the vendor DLL just to find nothing to release)
    if (!heldSerial_.empty()) {
        heldSerialRelease(api(), heldSerial_, this);
        heldSerial_.clear();
    }
    if (unreachable) {
        // THE SESSION IS ORPHANED, NOT RELEASED. Letting go of the last
        // reference is what calls sdrplay_api_Close, which is the third
        // unbounded call into the wedged DLL; the reference is therefore
        // dropped from THIS object and left standing in the process's table.
        // The cost is that the process never closes its connection to the
        // service - which is exactly what the abandoned worker means anyway,
        // and the reason the log above says this process cannot use the radio
        // again. The TABLE is told so as well (normally already, by the
        // abandonment or the refusal that set `unreachable`): an orphaned
        // reference means the count never reaches zero, and without the latch
        // the next scan or open() would be handed this same dead session.
        markSessionLost(api(), "the radio was closed with its session orphaned");
        sessionHeld_ = false;
        apiVersion_.store(0.0f, std::memory_order_relaxed);
    } else if (suspect && sessionHeld_) {
        // Close can be the call that never returns; try it bounded.
        abi::ErrT ignored = abi::Success;
        const abi::Api* const tbl = &api();
        if (boundedVendorCallLocked("Close", [tbl]() { sessionRelease(*tbl); return abi::Success; },
                                    ignored)) {
            sessionHeld_ = false;
            apiVersion_.store(0.0f, std::memory_order_relaxed);
        } else {
            sessionHeld_ = false;   // orphaned: the worker holds the reference for good
            apiVersion_.store(0.0f, std::memory_order_relaxed);
        }
    } else {
        releaseSessionLocked();
    }
    openMirror_.store(false, std::memory_order_relaxed);
    hwVer_.store(0, std::memory_order_relaxed);
}

bool SdrPlaySource::boundedVendorCallLocked(const char* what, std::function<abi::ErrT()> call,
                                            abi::ErrT& result) {
    auto done = std::make_shared<std::promise<abi::ErrT>>();
    std::future<abi::ErrT> fut = done->get_future();
    const auto t0 = std::chrono::steady_clock::now();
    std::thread worker([done, call = std::move(call)]() mutable { done->set_value(call()); });
    const bool answered = fut.wait_for(kControlWait) == std::future_status::ready;
    // THE MEASURED DURATION, every time: the 1 s bound is a judgement (a healthy Update once took 1.28 s, 0.99.46) and the field log answers it.
    core::diagLogf("source: SDRplay %s %s after %lld ms (bound %lld ms)", what, answered ? "answered" : "did not answer",
                   static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()),
                   static_cast<long long>(kControlWait.count()));
    if (!answered) {
        worker.detach();
        controlAbandoned_ = true;
        markSessionLost(api(), what);   // hard: a thread of ours is parked in the DLL
        core::diagWarnf("source: SDRplay %s abandoned - the service did not answer within %lld ms",
                        what, static_cast<long long>(kControlWait.count()));
        return false;
    }
    worker.join();
    result = fut.get();
    return true;
}

// --- streaming ------------------------------------------------------------

// THE LATE ANSWER OF A CONTROL, or of the START's sdrplay_api_Init (review of 0.99.118, drivers finding 4). Defined here, ahead of startStreamingLocked, which hands
// an Init that missed the caller's wait to it instead of giving the radio up at once; the machinery below it is described at "the late answer".
struct SdrPlaySource::LateControl {
    std::future<ControlAnswer> answer;
    std::string what;
    abi::ReasonForUpdateT reason = abi::Update_None;
    abi::ReasonForUpdateExt1T ext1 = abi::Update_Ext1_None;
    std::int64_t issuedNs = 0;
    const abi::Api* table = nullptr;
    // The setter's BlockRollback, handed over by undoRefusedLocked: applied
    // on a late REFUSAL, discarded on a late success or a give-up.
    std::function<void()> undo;
    // AN Init (what == "start"): its answer starts the stream (finishInitLocked) instead of syncing a parameter block, and a give-up also strands the Link,
    // because a stream Init starts late calls into it.
    bool isInit = false;
    bool supersededFault = false;
    std::string supersededWhat;
};

bool SdrPlaySource::startStreamingLocked() {
    const abi::Api& a = api();
    link_->accepting.store(true, std::memory_order_relaxed);
    link_->grChanged.store(0, std::memory_order_relaxed);
    link_->rfChanged.store(0, std::memory_order_relaxed);
    link_->fsChanged.store(0, std::memory_order_relaxed);

    // What the event callback will need to acknowledge an overload, copied in
    // BEFORE Init so nothing writes it while the service is calling.
    link_->api = &a;
    link_->dev = device_.dev;
    link_->tuner = device_.tuner;
    // The stall clock is cleared here and STARTED when Init returns (below):
    // Init is unbounded and nothing can be delivered before it returns, so
    // time spent inside it is not silence (the 0c59853 review).
    link_->lastCallbackNs.store(0, std::memory_order_relaxed);
    link_->streamStartNs.store(0, std::memory_order_relaxed);
    link_->emptySinceNs.store(0, std::memory_order_relaxed);
    link_->lastEmptyReadNs.store(0, std::memory_order_relaxed);
    // A NEW STREAM NUMBERS ITS SAMPLES FROM WHEREVER THE SERVICE LIKES
    // (0.99.84): the first block after Init is a baseline, never a gap from
    // the last block of the previous session, and that session's gaps are
    // not this one's to report.
    link_->cbSampleNumExpected.store(0, std::memory_order_relaxed);
    link_->cbApiGaps.store(0, std::memory_order_relaxed);
    link_->cbApiGapSamples.store(0, std::memory_order_relaxed);
    // A STALE ACK MUST NOT SURVIVE INTO A NEW SESSION (round 3, measured): an
    // overload that fired and was never drained (no read() between it and
    // stop()) left these flags set, and the very first read() of the NEXT
    // start() sent an acknowledgement for an overload that never happened
    // this time. Harmless to the service (an extra OverloadMsgAck with
    // nothing overloaded is a no-op there), but a spurious vendor call this
    // driver's whole design tries to avoid making without a reason.
    link_->pendingOverloadAckA.store(false, std::memory_order_relaxed);
    link_->pendingOverloadAckB.store(false, std::memory_order_relaxed);

    abi::CallbackFnsT cbs{};
    cbs.StreamACbFn = &SdrPlaySource::streamCallbackA;
    cbs.StreamBCbFn = &SdrPlaySource::streamCallbackB;
    cbs.EventCbFn = &SdrPlaySource::eventCallback;

    // A FAULT THE LAST STREAM RAISED ABOUT ITSELF ENDS WITH IT (0.99.89).
    //
    // The 0.99.88 RSP2 bundle: the service raised DeviceFailure during an
    // ADC-overload storm and went on delivering. Every START after it made a
    // successful Init, but the latch from the old stream was still up, so the
    // pipeline's source thread read one chunk, saw faulted() and left - and
    // each following stop's health line said "with samples 20, timeouts 0",
    // the rest overflows. Only open() lowered the latch.
    //
    // Lowered HERE, BEFORE Init, not after it: once Init returns, the new
    // stream's own event callback may already have raised a fault of its own,
    // and that one must never be erased. Nothing of the old stream can still
    // write the slot: start() reaches this only with initialised_ false after
    // an Uninit that answered (a refused or abandoned one strands the Link and
    // makes the vendor unreachable, which start() refuses before this). Only
    // a stream fault (Link::faultEndsWithStream) is lowered - a removal, a lost
    // master, a stall or a dead service still needs the radio picked again or
    // the service restarted.
    bool supersededFault = false;
    std::string supersededWhat;
    {
        std::lock_guard<std::mutex> ek(link_->errorMutex);
        if (link_->faulted && link_->faultEndsWithStream) {
            supersededFault = true;
            supersededWhat = link_->deadWhat;
            link_->lastError.clear();
            link_->faulted = false;
            link_->deviceDead = false;
            link_->deadWhat.clear();
            link_->faultEndsWithStream = false;
        }
    }

    // The one cbContext the API takes is the LINK - see the header. `cbs`
    // itself is a stack local because the API copies the table; the reference
    // does the same.
    // ON A WORKER, WITH THE CALLER'S WAIT BOUNDED (CF3): see kStartWait. The
    // worker owns what it touches - the callbacks' table and the Link, which an
    // abandoned Init (or a stream it starts late) may go on using for ever.
    auto initResult = std::make_shared<std::promise<ControlAnswer>>();
    std::future<ControlAnswer> initDone = initResult->get_future();
    auto callbacks = std::make_shared<abi::CallbackFnsT>(cbs);
    const std::int64_t initIssuedNs = steadyNowNsForControl();
    std::thread initWorker([table = &a, initResult, callbacks, link = link_, dev = device_.dev]() {
        ControlAnswer answer;
        answer.err = table->Init(dev, callbacks.get(), link.get());
        answer.returnedNs = steadyNowNsForControl();
        initResult->set_value(answer);
    });
    if (initDone.wait_for(std::chrono::milliseconds(startWaitMs_.load())) != std::future_status::ready) {
        // AN Init THAT IS SLOW IS NOT AN Init THAT IS LOST (review of 0.99.118, drivers finding 4). The caller's wait is bounded so that the control thread is
        // never held for ever; the RADIO is not given up for it. The worker is left to answer, as a late control is (kControlGrace, counted from the call):
        // the pipeline's own read() collects the answer, and the radio then runs. Only a grace that runs out, or a stop() that cancels it, gives the radio
        // up as before (strands the Link, marks the session lost), because only then is a thread of ours parked in the vendor library for good.
        initWorker.detach();
        auto late = std::make_shared<LateControl>();
        late->answer = std::move(initDone);
        late->what = "start";
        late->issuedNs = initIssuedNs;
        late->table = &a;
        late->isInit = true;
        late->supersededFault = supersededFault;
        late->supersededWhat = supersededWhat;
        beginLateControlLocked(late);
        return false;
    }
    initWorker.join();
    const ControlAnswer initAnswer = initDone.get();
    return finishInitLocked(initAnswer.err, supersededFault, supersededWhat);
}

// WHAT FOLLOWS AN Init'S ANSWER, whether it came inside the caller's wait or late (review of 0.99.118, drivers finding 4).
bool SdrPlaySource::finishInitLocked(abi::ErrT err, bool supersededFault, const std::string& supersededWhat) {
    const abi::Api& a = api();
    if (err != abi::Success) {
        link_->accepting.store(false, std::memory_order_relaxed);
        link_->dev = nullptr;
        // A REFUSED Init has not replaced the stream that failed, so its fault
        // goes back up: the pipeline then shows FAIL rather than a receiver
        // that calls itself running on nothing. The message below is the newer
        // truth and is the one shown.
        if (supersededFault) {
            std::lock_guard<std::mutex> ek(link_->errorMutex);
            link_->faulted = true;
            link_->deviceDead = true;
            link_->deadWhat = supersededWhat;
            link_->faultEndsWithStream = true;
        }
        setError("SDRplay Init failed: " + errText(a, err));
        core::diagWarnf("source: SDRplay start failed - %s", lastError());
        return false;
    }
    // A service that never delivers a first block is caught from here.
    link_->streamStartNs.store(steadyNowNs(), std::memory_order_relaxed);
    // What the health window will hold the delivered rate to (0.99.44).
    link_->rateChangedInWindow.store(false, std::memory_order_relaxed);
    link_->setRateHz.store(sampleRateHz_.load(std::memory_order_relaxed),
                           std::memory_order_relaxed);
    if (lowIfWanted_.load(std::memory_order_relaxed)) {   // a restart is a new stream: held to the plan again (S5b, G1-13)
        std::lock_guard<std::mutex> ll(lowIfMutex_);
        lowIfStartNs_ = 0;
        lowIfSamples_ = 0;
        lowIfCheckPending_.store(true, std::memory_order_relaxed);
    }
    initialised_ = true;
    running_.store(true, std::memory_order_relaxed);
    if (supersededFault) {
        // Said, so a field log shows the radio coming back and why it may.
        core::diagLogf("source: SDRplay started again after a %s - the new stream starts clean",
                       supersededWhat.c_str());
    }
    return true;
}

void SdrPlaySource::stopStreamingLocked() {
    // Whatever the event callback left unlogged goes in before the stop's own
    // lines, in the order it happened.
    drainEventLogs(*link_);
    // A LATE ANSWER THAT HAS ARRIVED gives the radio back and this is an
    // ordinary stop; one still awaited is given up here, because the Uninit
    // below would queue behind the worker (the 0.96.4 hang report) - and the
    // unreachable branch then strands the Link exactly as after an
    // abandonment (0.99.50).
    reapLateControlLocked();
    giveUpLateControlLocked("the radio was stopped while a control was still inside "
                            "sdrplay_api_Update");
    if (!initialised_) {
        link_->accepting.store(false, std::memory_order_relaxed);
        running_.store(false, std::memory_order_relaxed);
        return;
    }
    const abi::Api& a = api();
    link_->accepting.store(false, std::memory_order_relaxed);

    // A TEARDOWN DOES NOT ENTER A VENDOR DLL WE HAVE ALREADY LOST A THREAD IN.
    //
    // THE 0.96.4 REPORT, IN ONE BRANCH. The abandonment of a control raises
    // the fault; the fault stops the pipeline; stopping the pipeline calls
    // stop() - on the GUI thread, in the same frame, straight into the Uninit
    // below, which the abandoned worker's device is already holding. The
    // captured stack is ntdll <- KERNELBASE <- sdrplay_api.dll <- this
    // function, and the user's window never came back.
    //
    // There is nothing to wait for and nothing to wait ON. Not the worker: it
    // is detached by definition and joining it is the freeze we are removing.
    // Not a callback drain either: we have not called Uninit, so the service
    // has not been told to stop calling us and no bound could make freeing the
    // Link safe. So the accounting is honest instead - accepting is cleared so
    // a callback that arrives drops its block, the Link is STRANDED, the
    // device handle stays in it for the thread that may still be inside, and
    // this returns. See the file header for what that costs.
    // ...AND NOR DOES ONE WHOSE SESSION ANOTHER RADIO HAS LOST (0.99.44): see
    // teardownMustSkipVendorLocked.
    if (teardownMustSkipVendorLocked()) {
        initialised_ = false;
        running_.store(false, std::memory_order_relaxed);
        // The tail is kept short enough for the longest reason to fit a log
        // line (DiagLog::kLineBytes): "...left to the worker still inside the
        // API; this process cannot use it again" cut the abandoned-control
        // variant off by four bytes.
        core::diagWarnf(
            "source: SDRplay stopped without Uninit - %s; this process cannot use the radio "
            "again",
            controlAbandoned_ ? "a control was abandoned inside the vendor DLL"
            : streamStalled_.load(std::memory_order_acquire)
                ? "the stream stopped delivering samples"
            : serviceGone_ ? "the service stopped answering"
            : sessionIsLost(a) ? "the SDRplay session was lost by another radio"
                           : "another radio's stop is still unanswered");
        rre::noteVendorCallFault(this, "sdrplay", "uninit", "stopped without Uninit: this process cannot use the radio again", false);
        strandLink(link_);
        std::string line;
        std::string gapLine;
        std::string rateWarning;
        {
            std::lock_guard<std::mutex> hl(link_->healthMutex);
            line = healthLineLocked(*link_, &rateWarning, &gapLine);
        }
        writeHealthLines(line, gapLine, /*warn=*/false);
        if (!rateWarning.empty()) { core::diagWarnf("%s", rateWarning.c_str()); }
        link_->setRateHz.store(0.0, std::memory_order_relaxed);
        return;
    }

    // BOUNDED THE SAME WAY EVERY OTHER LIVE CALL INTO THIS VENDOR DLL IS
    // (updateLocked, ackOverloadLocked): sdrplay_api_Uninit takes no timeout
    // and offers no cancellation of its own, so ours is on the WAIT, not the
    // call - run on a worker and abandoned at kControlWait, exactly like
    // sdrplay_api_Update. The 2026-09-28 RSP2 report is this call blocking
    // the GUI thread for about ten seconds before answering
    // sdrplay_api_ServiceNotResponding: every other vendor call this driver
    // makes was already held to kControlWait, and this was the one still made
    // directly.
    auto stopResult = std::make_shared<std::promise<abi::ErrT>>();
    std::future<abi::ErrT> stopDone = stopResult->get_future();
    const abi::Api* const stopTable = &a;
    void* const stopDev = device_.dev;
    std::thread stopWorker(
        [stopTable, stopResult, stopDev]() { stopResult->set_value(stopTable->Uninit(stopDev)); });

    if (stopDone.wait_for(kControlWait) != std::future_status::ready) {
        // ABANDONED, exactly as updateLocked: a thread of ours is inside the
        // vendor DLL for good, so treat the whole session as gone rather than
        // wait on it further. There is no handle we can close to bring it
        // back, and the Link is stranded for whatever is still inside -
        // nothing has told the service to stop calling our callbacks.
        stopWorker.detach();
        // LATE IS NOT NEVER (0.99.119): the answer is listened for up to the grace, with nothing else of ours entering the service, and the session is lost only if
        // it does not come. A radio whose stream had already stalled is given up at once, as before: it is declared dead already.
        const long long grace = controlGraceMs_.load(std::memory_order_relaxed);
        if (!teardownIsSuspectLocked() && grace > kControlWait.count()) {
            beginLateUninitLocked(std::move(stopDone), grace);
        } else {
            controlAbandoned_ = true;
            markSessionLost(a, "a worker was abandoned inside sdrplay_api_Uninit");
            core::diagWarnf(
                "source: SDRplay stop abandoned - the service did not answer within %lld ms; the "
                "radio is released",
                static_cast<long long>(kControlWait.count()));
        }
        link_->accepting.store(false, std::memory_order_relaxed);
        strandLink(link_);
        initialised_ = false;
        running_.store(false, std::memory_order_relaxed);
        std::string abandonedLine;
        std::string abandonedGapLine;
        std::string abandonedRateWarning;
        {
            std::lock_guard<std::mutex> hl(link_->healthMutex);
            abandonedLine = healthLineLocked(*link_, &abandonedRateWarning, &abandonedGapLine);
        }
        writeHealthLines(abandonedLine, abandonedGapLine, /*warn=*/false);
        if (!abandonedRateWarning.empty()) { core::diagWarnf("%s", abandonedRateWarning.c_str()); }
        link_->setRateHz.store(0.0, std::memory_order_relaxed);
        return;
    }
    stopWorker.join();
    const abi::ErrT err = stopDone.get();
    if (err != abi::Success && err != abi::NotInitialised) {
        core::diagWarnf("source: SDRplay Uninit failed - %s", errText(a, err).c_str());
        rre::noteVendorCallFault(this, "sdrplay", "uninit", "Uninit failed: " + errText(a, err), false);
        // THE SAME RULE updateLocked ALREADY FOLLOWS FOR ITS OWN FAILURES
        // (0.96.1), applied to this call too (0.97.1's hang report).
        // sdrplay_api_ServiceNotResponding means the thing holding the USB
        // handle is gone NO MATTER WHICH CALL SAYS SO, and until this line
        // only updateLocked's own failures ever reached noteIfServiceDead -
        // stop()'s own Uninit answering it here left serviceGone_ false, so
        // vendorUnreachableLocked() stayed false and the very next thing that
        // touched this device (closeDevice()'s ReleaseDevice below, called
        // moments later when the user picked a different source) walked
        // straight into the vendor DLL with no guard at all. The report's log
        // is exactly that order: "SDRplay Uninit failed -
        // sdrplay_api_ServiceNotResponding (14)", then two refused/abandoned
        // calls, then "closing SDRplay RSPdx before opening another device" -
        // and the GUI thread never came back from that ReleaseDevice.
        noteIfServiceDead(err, "stop");

        // A REFUSED UNINIT HAS STOPPED NOTHING (the 0.97.1 crash report,
        // 2026-09-17). The drain below asks "is a callback inside us right
        // now", which is the right question only when Uninit SUCCEEDED and the
        // library has promised no more are coming. When it refused, the stream
        // is still running on the service's side - the same report's next line
        // is the library saying so itself, "Init failed:
        // sdrplay_api_AlreadyInitialised" - and it still holds our callback
        // and the address of this Link. With no callback inside at that
        // instant the Link was not stranded, so it died with this source when
        // the device was closed, and the next block the service delivered was
        // copied into a freed ring: an access violation in memcpy, on the
        // vendor's own thread, where nothing of ours can catch it.
        //
        // So a refusal is treated exactly as the unreachable branch above
        // treats it: accepting is cleared so a late block is dropped, the Link
        // is stranded for the life of the process, and it KEEPS its device
        // handle for whatever is still inside. A leaked ring is survivable; a
        // use-after-free on somebody else's thread is not.
        link_->accepting.store(false, std::memory_order_relaxed);
        strandLink(link_);
        initialised_ = false;
        running_.store(false, std::memory_order_relaxed);
        std::string refusedLine;
        std::string refusedGapLine;
        std::string rateWarning;
        {
            std::lock_guard<std::mutex> hl(link_->healthMutex);
            refusedLine = healthLineLocked(*link_, &rateWarning, &refusedGapLine);
        }
        writeHealthLines(refusedLine, refusedGapLine, /*warn=*/false);
        // The 0.99.43 report's own window would have said it here: 168956928
        // samples in the 28.2 s before the stall, against 2 MS/s set.
        if (!rateWarning.empty()) { core::diagWarnf("%s", rateWarning.c_str()); }
        link_->setRateHz.store(0.0, std::memory_order_relaxed);
        return;
    }
    initialised_ = false;
    running_.store(false, std::memory_order_relaxed);
    // A STALL ENDS WITH A CLEAN UNINIT (fault B): the service answered, so the
    // next START may run Init again instead of being refused for the whole session.
    if (streamStalled_.exchange(false, std::memory_order_acq_rel)) {
        core::diagLogf("source: SDRplay stalled stream stopped cleanly - START may try again");
    }

    // The bounded half: if a callback is somehow still inside us, wait a
    // little, then strand the Link rather than free it under the service's
    // thread.
    const auto deadline = std::chrono::steady_clock::now() + kCallbackDrainWait;
    while (link_->inCallback.load(std::memory_order_acquire) > 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::unique_lock<std::mutex> wl(link_->waitMutex);
        link_->waitCv.wait_for(wl, std::chrono::milliseconds(1));
    }
    if (link_->inCallback.load(std::memory_order_acquire) > 0) {
        core::health::raiseRecovered(core::health::Recovered::LinkStranded);
        core::diagWarnf(
            "source: SDRplay callback still running %lld ms after Uninit - stranding the link",
            static_cast<long long>(kCallbackDrainWait.count()));
        strandLink(link_);
    } else {
        // Nothing is inside the callbacks any more, so the device handle can
        // be forgotten. A stranded Link deliberately KEEPS its copy: the
        // thread still inside it needs somewhere valid to finish.
        link_->dev = nullptr;
    }

    // The stream-health line for whatever the window holds, so a session that
    // was too short to trip the window still leaves its numbers.
    std::string line;
    std::string gapLine;
    std::string rateWarning;
    {
        std::lock_guard<std::mutex> hl(link_->healthMutex);
        line = healthLineLocked(*link_, &rateWarning, &gapLine);
    }
    writeHealthLines(line, gapLine, /*warn=*/false);
    if (!rateWarning.empty()) { core::diagWarnf("%s", rateWarning.c_str()); }
    link_->setRateHz.store(0.0, std::memory_order_relaxed);
}

bool SdrPlaySource::start() {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (!openMirror_.load(std::memory_order_relaxed)) {
        setError("no SDRplay device is open");
        return false;
    }
    // A START WHOSE Init IS STILL UNANSWERED (review of 0.99.118, drivers finding 4): collected if it has come, and otherwise not repeated (a second Init would
    // queue behind the first); the radio is neither faulted nor lost while the grace for its answer runs.
    if (lateControl_ && lateControl_->isInit) {
        reapLateControlLocked();
        if (lateControl_) {
            setError(std::string("start not confirmed yet: ") + sdrPlayControlPendingSentence());
            return false;
        }
    }
    if (initialised_) { return true; }
    // NOR WHILE A STOP'S Uninit IS STILL INSIDE THE SERVICE (0.99.119): Init would be a second call beside it. Try again once it has answered.
    if (api().uninitsInFlight.load(std::memory_order_acquire) > 0 && !sessionIsLost(api())) {
        setError(sdrPlayControlPendingSentence());
        return false;
    }
    // A START AFTER THE SERVICE STOPPED ANSWERING NEVER ENTERS Init (0.99.32).
    //
    // 0.99.28's latch refuses open() and the scan once the session is lost,
    // but a radio that is still OPEN is started with neither: the user's STOP
    // after a dead stream is stop()'s Uninit answering
    // sdrplay_api_ServiceNotResponding, and every START after it went
    // straight into sdrplay_api_Init on the same dead service - an unbounded
    // call like every other into that DLL - and was told
    // sdrplay_api_AlreadyInitialised. That is the tail of the 0.97.0 RSPdx log
    // and of the 0.99.27 RSP2 log, and the user read "Init failed:
    // AlreadyInitialised (9)" where the one thing that helps is restarting the
    // service. The radio stays dead (faulted, so the pipeline says so) and
    // the sentence it gives is the one that says what to do.
    // A STALL THE LAST STOP DID NOT END CLEANLY (its Uninit answered Fail): the service still holds the old stream, and Init
    // would run with every control refused and the stall watchdog off (review of 885ebd7e, item 3). A clean Uninit lowered the flag.
    // NOW EVERY STALL (clean Uninit or not) REFUSES START (final look of 7421b4c6, F1/F2): Init would be an unbounded vendor call on a
    // service that just went quiet, and a failed one replaced the advice with a bare "Init failed". The lost-session case below says more,
    // so it goes first.
    if (stalledThisOpen_.load(std::memory_order_acquire) && !vendorUnreachableLocked() && !sessionIsLost(api())) {
        setError(sdrPlayStreamStalledSentence());
        core::diagWarnf("source: SDRplay start refused - the stream stalled on this open; pick the radio again");
        return false;
    }
    if (vendorUnreachableLocked() || sessionIsLost(api())) {
        {
            std::lock_guard<std::mutex> ek(link_->errorMutex);
            link_->lastError = sdrPlaySessionLostSentence();
            link_->faulted = true;
            link_->deviceDead = true;
            // A lost session is never lowered by a restart, whatever came first.
            link_->faultEndsWithStream = false;
            if (link_->deadWhat.empty()) { link_->deadWhat = "start"; }
        }
        // Shorter than the sentence: a log line is cut at 191 bytes.
        core::diagWarnf("source: SDRplay start refused - the service stopped answering; restart "
                        "the SDRplay API service, then FoxSDR");
        return false;
    }
    return startStreamingLocked();
}

void SdrPlaySource::stop() {
    std::lock_guard<std::mutex> lk(devMutex_);
    stopStreamingLocked();
}

void SdrPlaySource::beginLateUninitLocked(std::future<abi::ErrT> answer, long long graceMs) {
    const abi::Api* const table = &api();
    {
        std::lock_guard<std::mutex> lk(table->sessionMutex);
        ++table->controlsInFlight;
    }
    table->uninitsInFlight.fetch_add(1, std::memory_order_acq_rel);
    lateUninit_ = std::make_shared<SdrPlayLateUninit>();
    lateUninit_->owner = this;
    core::diagWarnf("source: SDRplay stop not answered within %lld ms - waiting up to %lld ms in all for the service",
                    static_cast<long long>(kControlWait.count()), graceMs);
    std::thread(collectLateUninit, lateUninit_, std::move(answer), table, std::chrono::milliseconds(graceMs) - kControlWait, graceMs).detach();
}

// A CLOSE WHILE THE Uninit IS STILL INSIDE sends nothing: what it would have sent goes to the thread collecting the answer. False once that has settled.
bool SdrPlaySource::handCloseToLateUninitLocked() {
    if (!lateUninit_) { return false; }
    std::shared_ptr<SdrPlayLateUninit> late = std::move(lateUninit_);
    lateUninit_.reset();
    std::lock_guard<std::mutex> lk(late->mutex);
    if (late->settled) { return false; }
    late->closed = true;
    late->device = device_;
    late->selected = selected_;
    late->sessionHeld = sessionHeld_;
    late->serial = heldSerial_;
    selected_ = false;
    sessionHeld_ = false;
    heldSerial_.clear();
    deviceParams_ = nullptr;
    device_ = abi::DeviceT{};
    apiVersion_.store(0.0f, std::memory_order_relaxed);
    openMirror_.store(false, std::memory_order_relaxed);
    hwVer_.store(0, std::memory_order_relaxed);
    return true;
}

std::size_t SdrPlaySource::read(std::complex<float>* dst, std::size_t n) {
    if (dst == nullptr || n == 0) { return 0; }
    // What the service's thread may not do itself (0.99.32): the log lines
    // its callbacks left, and closing a health window that has run out -
    // here, on the pipeline's source thread, whose lateness the ring absorbs.
    drainEventLogs(*link_);
    maybeWriteHealth(*link_);
    // A control waiting for a late answer (0.99.50): acted on from here as
    // well as from the next control, so a user who touches nothing still gets
    // the radio back - or the fault - when it is due.
    drainLateControl();
    // ...AND THE OVERLOAD ACKNOWLEDGEMENT ITSELF (2026-09-28): also not the
    // service thread's to send - see eventCallback's PowerOverloadChange
    // case. This takes devMutex_ (the common case, no ack pending, is two
    // relaxed atomic loads and nothing else), so it runs after the lock-free
    // ring read below would rather than before, except that an ack must not
    // wait behind a slow ring read either - ordering here does not matter to
    // correctness (the flags persist until drained), so it goes first,
    // beside the other two things the service's callbacks left for this
    // thread to finish.
    drainPendingOverloadAcks();
    std::size_t got = link_->ring.read(dst, n);
    if (got > 0) {
        link_->emptySinceNs.store(0, std::memory_order_relaxed);  // the empty run is over
        if (lowIfCheckPending_.load(std::memory_order_relaxed)) { lowIfObserve(got); }   // low-IF only (S5b, G1-13)
        return got;
    }
    if (faulted()) { return 0; }
    {
        // Bounded and short: the pipeline's self-paced loop treats a zero as
        // "nothing yet" and backs off a millisecond of its own.
        std::unique_lock<std::mutex> wl(link_->waitMutex);
        link_->waitCv.wait_for(wl, kReadWait);
    }
    got = link_->ring.read(dst, n);
    if (got == 0) {
        {
            std::lock_guard<std::mutex> hl(link_->healthMutex);
            if (link_->cbWindowStartNs.load(std::memory_order_acquire) != 0) {
                ++link_->health.timeouts;
            }
        }
        checkForStallFromRead();
    } else {
        link_->emptySinceNs.store(0, std::memory_order_relaxed);
        if (lowIfCheckPending_.load(std::memory_order_relaxed)) { lowIfObserve(got); }   // low-IF only (S5b, G1-13)
    }
    return got;
}

// --- updates --------------------------------------------------------------

// --- the late answer (kControlGrace, 0.99.50) -----------------------------

void SdrPlaySource::beginLateControlLocked(std::shared_ptr<LateControl> late) {
    // controlAbandoned_ is what keeps every other call of ours out of the DLL
    // while the worker is in it: every setter, start(), the teardown and the
    // overload acknowledgement already refuse on it. The grace does not
    // loosen that rule; it only stops treating "not yet" as "never".
    controlAbandoned_ = true;
    const abi::Api* table = late->table;
    const std::string what = late->what;
    lateControl_ = std::move(late);
    lateControlOk_.store(false, std::memory_order_release);
    controlGraceExtraMs_.store(0, std::memory_order_relaxed);
    lateControlPending_.store(true, std::memory_order_release);
    if (table != nullptr) {
        std::lock_guard<std::mutex> lk(table->sessionMutex);
        ++table->controlsInFlight;
    }
    const long long grace = controlGraceMs_.load(std::memory_order_relaxed);
    const bool isInit = lateControl_ && lateControl_->isInit;
    const long long waited = isInit ? startWaitMs_.load() : static_cast<long long>(kControlWait.count());
    setError(what + " not confirmed yet: " + sdrPlayControlPendingSentence());
    if (grace > waited) {
        core::diagWarnf(
            "source: SDRplay %s not answered within %lld ms - waiting up to %lld ms in all for "
            "the service; other controls are held until it answers",
            what.c_str(), waited, grace);
    }
    // THE ONE FACT THE 0.99.46 REPORT COULD NOT SETTLE, recorded where it
    // happens: whether an ADC overload was waiting to be acknowledged behind
    // this control. The acknowledgement is deferred while devMutex_ is held
    // (drainPendingOverloadAcks), so if the service were to finish nothing
    // until an overload is acknowledged - which the specification neither
    // says nor rules out - the two would wait on each other until the grace
    // ran out. One line decides it in the next report.
    const bool ackWaiting = link_->pendingOverloadAckA.load(std::memory_order_acquire) ||
                            link_->pendingOverloadAckB.load(std::memory_order_acquire);
    const unsigned long long overloads = link_->overloads.load(std::memory_order_relaxed);
    if (ackWaiting || overloads > 0) {
        core::diagLogf("source: SDRplay %llu ADC overload event(s) so far; an acknowledgement is %s",
                       overloads, ackWaiting ? "waiting behind this control" : "not waiting");
    }
    // A grace no longer than the caller's own wait (a test's zero) gives up
    // here and now - the pre-0.99.50 behaviour, through the same path.
    reapLateControlLocked();
}

void SdrPlaySource::endLateControlLocked() {
    if (!lateControl_) { return; }
    const abi::Api* table = lateControl_->table;
    if (table != nullptr) {
        std::lock_guard<std::mutex> lk(table->sessionMutex);
        if (table->controlsInFlight > 0) { --table->controlsInFlight; }
    }
    lateControl_.reset();
    lateControlPending_.store(false, std::memory_order_release);
}

void SdrPlaySource::giveUpLateControlLocked(const char* why) {
    if (!lateControl_) { return; }
    const bool graceRanOut = lateControlGraceRanOut_;
    lateControlGraceRanOut_ = false;
    const abi::Api* table = lateControl_->table;
    const std::string what = lateControl_->what;
    const bool isInit = lateControl_->isInit;
    // controlAbandoned_ STAYS true: the worker is in the DLL for good as far
    // as this process is concerned, and everything the file header says about
    // an abandoned control now applies.
    endLateControlLocked();
    if (isInit) {
        // AN Init ABANDONED: nothing has told the service to stop calling us and a stream it starts late calls into the Link, so the Link is stranded and
        // accepts nothing, as the first version of this give-up did at the caller's wait.
        link_->accepting.store(false, std::memory_order_relaxed);
        strandLink(link_);
        why = graceRanOut ? "a worker was abandoned inside sdrplay_api_Init" : "the radio was stopped while sdrplay_api_Init was still unanswered";
    }
    if (table != nullptr) { markSessionLost(*table, why); }
    const long long grace =
        std::max<long long>(controlGraceMs_.load(std::memory_order_relaxed), kControlWait.count());
    noteFaultOn(*link_, what.c_str(), sdrPlayControlHungSentence());
    if (graceRanOut) {
        core::diagWarnf(
            "source: SDRplay %s abandoned - the service did not answer within %lld ms; the radio "
            "is released",
            what.c_str(), grace);
    } else {
        core::diagWarnf(
            "source: SDRplay %s still unanswered when the radio was stopped - it is given up; the "
            "radio is released",
            what.c_str());
    }
    if (isInit) {
        setError(std::string("SDRplay Init was not answered: ") + sdrPlayControlHungSentence());
        core::diagLogf(
            "source: SDRplay controls are refused for this device from here - a worker is still "
            "inside sdrplay_api_Init");
        rre::noteVendorCallFault(this, "sdrplay", "init", "Init was not answered in time", false);
        return;
    }
    core::diagLogf(
        "source: SDRplay controls are refused for this device from here - a worker is still "
        "inside sdrplay_api_Update");
    rre::noteControlRefused(this, "sdrplay", rre::Control::Other, "controls are refused for this device from here: a worker is still inside the vendor update call");
}

void SdrPlaySource::reapLateControlLocked() {
    if (!lateControl_) { return; }
    LateControl& late = *lateControl_;
    const std::int64_t now = steadyNowNsForControl();

    if (late.answer.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
        const std::int64_t graceNs =
            (controlGraceMs_.load(std::memory_order_relaxed) +
             controlGraceExtraMs_.load(std::memory_order_relaxed)) *
            1000000LL;
        if (now - late.issuedNs >= graceNs) {
            lateControlGraceRanOut_ = true;
            giveUpLateControlLocked("a control was abandoned inside sdrplay_api_Update");
        }
        return;
    }

    // THE ANSWER ARRIVED. The worker has left the DLL, so the block is ours
    // to write again and a vendor call no longer queues behind anything.
    const ControlAnswer answer = late.answer.get();
    const std::string what = late.what;
    const abi::ReasonForUpdateT reason = late.reason;
    const abi::ReasonForUpdateExt1T ext1 = late.ext1;
    std::function<void()> undo = std::move(late.undo);
    const bool isInit = late.isInit;
    const bool initSupersededFault = late.supersededFault;
    const std::string initSupersededWhat = late.supersededWhat;
    const long long lateMs = (answer.returnedNs > late.issuedNs)
                                 ? static_cast<long long>((answer.returnedNs - late.issuedNs) / 1000000)
                                 : 0LL;
    const abi::Api& a = api();
    lateControlOk_.store(answer.err == abi::Success, std::memory_order_release);  // before "not pending", which readers check first
    endLateControlLocked();
    controlAbandoned_ = false;
    core::health::raiseRecovered(core::health::Recovered::LateCall);
    core::diagWarnf("source: SDRplay %s answered after %lld ms - %s", what.c_str(), lateMs,
                    errText(a, answer.err).c_str());

    if (isInit) {
        // THE START'S OWN Init: the radio runs from here (or says why it does not), exactly as when the answer came inside the caller's wait.
        const bool started = finishInitLocked(answer.err, initSupersededFault, initSupersededWhat);
        if (started) {
            std::lock_guard<std::mutex> ek(link_->errorMutex);
            if (!link_->faulted) { link_->lastError.clear(); }   // "not confirmed yet" is over
        }
        return;
    }

    if (answer.err == abi::Success) {
        syncMirrorsAfterLateSuccessLocked(reason, ext1);
        // The stall clock starts again from here: a control that stopped and
        // restarted the stream was silent by design (see kControlGrace).
        link_->emptySinceNs.store(0, std::memory_order_relaxed);
        link_->lastEmptyReadNs.store(0, std::memory_order_relaxed);
        if (initialised_) { link_->streamStartNs.store(now, std::memory_order_relaxed); }
        bool faultedNow = false;
        {
            std::lock_guard<std::mutex> ek(link_->errorMutex);
            faultedNow = link_->faulted;
            if (!faultedNow) { link_->lastError.clear(); }
        }
        core::diagLogf("source: SDRplay %s took effect late; the radio is usable again",
                       what.c_str());
        return;
    }
    // A LATE sdrplay_api_ServiceNotResponding is a service that took its time
    // to say it is gone. Named as that, not as a hang.
    if (noteIfServiceDead(answer.err, what.c_str())) { return; }
    // ANY OTHER LATE REFUSAL: the service is alive and said no. The call is
    // over, so the block is put back to where the radio is, as a prompt
    // refusal's is, and the radio is kept.
    if (undo) { undo(); }
    setError(what + " failed: " + errText(a, answer.err));
}

void SdrPlaySource::undoRefusedLocked(std::function<void()> undo) {
    // A WORKER OF OURS MAY STILL BE READING THE BLOCK: the change it carries
    // stays where it is, and the undo waits for its answer.
    if (lateControl_) {
        if (!lateControl_->undo) { lateControl_->undo = std::move(undo); }
        return;
    }
    // ...AND AFTER A GIVE-UP, nothing: the device is dead for good and nothing
    // will be sent for it again, so the fields that control was sent with are
    // left as they are rather than written under that thread. Every setter's
    // first line is refuseIfVendorUnreachableLocked, ahead of any write, so
    // from then on the block really is left alone.
    if (controlAbandoned_) { return; }
    if (undo) { undo(); }
}

void SdrPlaySource::syncMirrorsAfterLateSuccessLocked(abi::ReasonForUpdateT reason,
                                                     abi::ReasonForUpdateExt1T ext1) {
    abi::RxChannelParamsT* ch = chParamsLocked();
    abi::DevParamsT* dp = (deviceParams_ != nullptr) ? deviceParams_->devParams : nullptr;
    if (ch == nullptr) { return; }
    const auto has = [reason](abi::ReasonForUpdateT r) { return (reason & r) != 0; };
    const auto hasExt = [ext1](abi::ReasonForUpdateExt1T r) { return (ext1 & r) != 0; };

    if (has(abi::Update_Tuner_Frf)) {
        centerFrequencyHz_.store(ch->tunerParams.rfFreq.rfHz, std::memory_order_relaxed);
    }
    if (has(abi::Update_Tuner_Gr)) {
        lnaState_.store(ch->tunerParams.gain.LNAstate, std::memory_order_relaxed);
        if (!autoGain_.load(std::memory_order_relaxed)) {
            ifReductionDb_.store(ch->tunerParams.gain.gRdB, std::memory_order_relaxed);
        }
    }
    if (has(abi::Update_Ctrl_Agc)) {
        autoGain_.store(ch->ctrlParams.agc.enable != abi::AGC_DISABLE, std::memory_order_relaxed);
        agcSetPoint_.store(ch->ctrlParams.agc.setPoint_dBfs, std::memory_order_relaxed);
    }
    if (dp != nullptr && (has(abi::Update_Dev_Fs) || has(abi::Update_Ctrl_Decimation))) {
        const unsigned int m = ch->ctrlParams.decimation.enable != 0
                                   ? std::max<unsigned int>(1u, ch->ctrlParams.decimation.decimationFactor)
                                   : 1u;
        const double out = dp->fsFreq.fsHz / static_cast<double>(m);
        sampleRateHz_.store(out, std::memory_order_relaxed);
        if (initialised_) {
            link_->rateChangedInWindow.store(true, std::memory_order_relaxed);
            link_->setRateHz.store(out, std::memory_order_relaxed);
            // The numbering may start again with the rate; the next block is
            // a baseline (see Link::cbSampleNumExpected).
            link_->cbSampleNumExpected.store(0, std::memory_order_relaxed);
        }
    }
    if (has(abi::Update_Rsp1a_BiasTControl)) {
        biasT_.store(ch->rsp1aTunerParams.biasTEnable != 0, std::memory_order_relaxed);
    }
    if (has(abi::Update_Rsp2_BiasTControl)) {
        biasT_.store(ch->rsp2TunerParams.biasTEnable != 0, std::memory_order_relaxed);
    }
    if (has(abi::Update_RspDuo_BiasTControl)) {
        biasT_.store(ch->rspDuoTunerParams.biasTEnable != 0, std::memory_order_relaxed);
    }
    if (has(abi::Update_Rsp2_RfNotchControl)) {
        rfNotch_.store(ch->rsp2TunerParams.rfNotchEnable != 0, std::memory_order_relaxed);
    }
    if (has(abi::Update_RspDuo_RfNotchControl)) {
        rfNotch_.store(ch->rspDuoTunerParams.rfNotchEnable != 0, std::memory_order_relaxed);
    }
    if (has(abi::Update_RspDuo_RfDabNotchControl)) {
        dabNotch_.store(ch->rspDuoTunerParams.rfDabNotchEnable != 0, std::memory_order_relaxed);
    }
    if (dp != nullptr) {
        if (has(abi::Update_Rsp1a_RfNotchControl)) {
            rfNotch_.store(dp->rsp1aParams.rfNotchEnable != 0, std::memory_order_relaxed);
        }
        if (has(abi::Update_Rsp1a_RfDabNotchControl)) {
            dabNotch_.store(dp->rsp1aParams.rfDabNotchEnable != 0, std::memory_order_relaxed);
        }
        if (hasExt(abi::Update_RspDx_BiasTControl)) {
            biasT_.store(dp->rspDxParams.biasTEnable != 0, std::memory_order_relaxed);
        }
        if (hasExt(abi::Update_RspDx_RfNotchControl)) {
            rfNotch_.store(dp->rspDxParams.rfNotchEnable != 0, std::memory_order_relaxed);
        }
        if (hasExt(abi::Update_RspDx_RfDabNotchControl)) {
            dabNotch_.store(dp->rspDxParams.rfDabNotchEnable != 0, std::memory_order_relaxed);
        }
        if (hasExt(abi::Update_RspDx_HdrEnable)) {
            hdrMode_.store(dp->rspDxParams.hdrEnable != 0, std::memory_order_relaxed);
        }
        if (hasExt(abi::Update_RspDx_AntennaControl)) {
            std::lock_guard<std::mutex> nlk(nameMutex_);
            antenna_ = (dp->rspDxParams.antennaSel == abi::RspDx_ANTENNA_B)   ? "Antenna B"
                       : (dp->rspDxParams.antennaSel == abi::RspDx_ANTENNA_C) ? "Antenna C"
                                                                              : "Antenna A";
        }
    }
    if (has(abi::Update_Rsp2_AntennaControl) || has(abi::Update_Rsp2_AmPortSelect)) {
        std::lock_guard<std::mutex> nlk(nameMutex_);
        antenna_ = (ch->rsp2TunerParams.amPortSel == abi::Rsp2_AMPORT_1) ? "Hi-Z"
                   : (ch->rsp2TunerParams.antennaSel == abi::Rsp2_ANTENNA_B) ? "Antenna B"
                                                                              : "Antenna A";
    }
    if (has(abi::Update_RspDuo_AmPortSelect)) {
        std::lock_guard<std::mutex> nlk(nameMutex_);
        antenna_ = rspDuoAntennaLocked();
    }
}

void SdrPlaySource::drainLateControl() {
    if (!lateControlPending_.load(std::memory_order_acquire)) { return; }
    // TRIED, never waited for - the rule drainPendingOverloadAcks and
    // checkForStallFromRead already follow on this thread. While a control is
    // waiting, every setter refuses at once, so the lock is free within a read
    // or two.
    std::unique_lock<std::mutex> lk(devMutex_, std::try_to_lock);
    if (!lk.owns_lock()) { return; }
    reapLateControlLocked();
}

bool SdrPlaySource::updateLocked(abi::ReasonForUpdateT reason, abi::ReasonForUpdateExt1T ext1,
                                 const char* what) {
    if (reason == abi::Update_None && ext1 == abi::Update_Ext1_None) { return true; }
    if (!initialised_) {
        // Not streaming: the parameter block IS the device's state and the
        // service reads it at Init. Nothing to send and nothing to wait for.
        return true;
    }

    // A DEVICE WE HAVE ALREADY ABANDONED A THREAD INSIDE gets no further
    // calls, ever. See controlAbandoned_: the first one is parked in the
    // vendor DLL with no way to recall it, and a panel whose sliders keep
    // working would park one per click.
    if (controlAbandoned_) {
        setError(rre::noteControlRefusedText(this, "sdrplay", rre::controlFromText(what), std::string(what) + " refused: " +
                 (lateControl_ ? sdrPlayControlPendingSentence() : sdrPlayControlHungSentence())));
        return false;
    }
    // ...AND NEITHER DOES A STREAM THAT HAS BEEN DECLARED STALLED (0.99.36):
    // the service stopped calling us without a word, which is the same
    // service a control would now walk into for kControlWait and abandon a
    // worker inside.
    if (streamStalled_.load(std::memory_order_acquire)) {
        setError(rre::noteControlRefusedText(this, "sdrplay", rre::controlFromText(what), std::string(what) + " refused: " + sdrPlayStreamStalledSentence()));
        return false;
    }

    const abi::Api& a = api();

    const bool wantGr = (reason & abi::Update_Tuner_Gr) != 0;
    const bool wantRf = (reason & abi::Update_Tuner_Frf) != 0;
    const bool wantFs = (reason & abi::Update_Dev_Fs) != 0;
    if (wantGr) { link_->grChanged.store(0, std::memory_order_relaxed); }
    if (wantRf) { link_->rfChanged.store(0, std::memory_order_relaxed); }
    if (wantFs) { link_->fsChanged.store(0, std::memory_order_relaxed); }

    // THE VENDOR CALL ON A WORKER, and the caller's WAIT is what is bounded -
    // sdrplay_api_Update takes no timeout and cannot be cancelled, exactly
    // like the enumeration calls above. The 0.96.2 report is this call taking
    // five seconds to answer ServiceNotResponding on the GUI thread, which is
    // the hang watchdog's entire frame threshold. See kControlWait.
    //
    // The promise is a shared_ptr and the device handle and tuner are copied
    // in, and that is load-bearing rather than tidy: an abandoned worker
    // outlives this frame and this function, so everything it writes into
    // must be owned by the worker - INCLUDING the table, which is captured as
    // a POINTER BY VALUE rather than as this frame's reference to it: the
    // table itself is process-scope and never unloaded (and a test's fake
    // outlives the worker it abandons deliberately), but the local reference
    // naming it dies with this frame and an abandoned worker does not.
    auto result = std::make_shared<std::promise<ControlAnswer>>();
    std::future<ControlAnswer> done = result->get_future();
    const abi::Api* const table = &a;
    void* const dev = device_.dev;
    const abi::TunerSelectT tuner = device_.tuner;
    const std::int64_t issuedNs = steadyNowNsForControl();
    std::thread worker([table, result, dev, tuner, reason, ext1]() {
        ControlAnswer answer;
        answer.err = table->Update(dev, tuner, reason, ext1);
        answer.returnedNs = steadyNowNsForControl();
        result->set_value(answer);
    });

    if (done.wait_for(kControlWait) != std::future_status::ready) {
        // NOT ANSWERED IN THE CALLER'S BUDGET - AND NOT YET GIVEN UP (0.99.50).
        // Detached, not joined, not killed, not signalled: the thread is
        // inside the vendor DLL and there is no handle we can close to bring
        // it back. It holds everything it needs, so it can finish - or not -
        // harmlessly. What changed is that its answer is now LISTENED FOR, for
        // up to kControlGrace: see beginLateControlLocked. Until then
        // controlAbandoned_ keeps every other call of ours out of the DLL.
        worker.detach();
        auto late = std::make_shared<LateControl>();
        late->answer = std::move(done);
        late->what = what;
        late->reason = reason;
        late->ext1 = ext1;
        late->issuedNs = issuedNs;
        late->table = table;
        beginLateControlLocked(std::move(late));
        return false;
    }

    worker.join();
    const abi::ErrT err = done.get().err;
    if (err != abi::Success) {
        setError(rre::noteControlRefusedText(this, "sdrplay", rre::controlFromText(what), std::string(what) + " failed: " + errText(a, err)));
        core::diagWarnf("source: SDRplay %s failed - %s", what, errText(a, err).c_str());
        // ONE REFUSAL IS A REFUSAL; ServiceNotResponding IS A DEAD RECEIVER.
        // Every live control the panel offers - retune, LNA state, IF gain,
        // AGC, rate - comes through here, so this is the one place that has to
        // tell the two apart. The 0.95.0 report is what happens when it does
        // not: four of those in a row answered 14 and the pipeline kept
        // reading a service that was gone, 1910 timeouts deep.
        noteIfServiceDead(err, what);
        return false;
    }

    if (!(wantGr || wantRf || wantFs)) { return true; }

    // The acknowledgement, bounded. The parameter is already programmed; this
    // is the service telling us it has taken effect, and a missing one is a
    // warning rather than a failure - see kUpdateWait.
    const auto deadline = std::chrono::steady_clock::now() + kUpdateWait;
    for (;;) {
        const bool done = (!wantGr || link_->grChanged.load(std::memory_order_relaxed) != 0) &&
                          (!wantRf || link_->rfChanged.load(std::memory_order_relaxed) != 0) &&
                          (!wantFs || link_->fsChanged.load(std::memory_order_relaxed) != 0);
        if (done) { return true; }
        if (std::chrono::steady_clock::now() >= deadline) { break; }
        if (faulted()) { return false; }
        std::unique_lock<std::mutex> wl(link_->waitMutex);
        link_->waitCv.wait_for(wl, std::chrono::milliseconds(1));
    }
    core::diagWarnf("source: SDRplay %s - no acknowledgement within %lld ms", what,
                    static_cast<long long>(kUpdateWait.count()));
    rre::noteControlRefused(this, "sdrplay", rre::controlFromText(what), "the service did not acknowledge it in time");
    return true;
}

// THE OVERLOAD ACKNOWLEDGEMENT'S OWN BOUNDED CALL (the repair-round review,
// 2026-09-28). Structurally the same worker-and-timeout shape as
// updateLocked immediately above - a thread of ours must never sit inside
// sdrplay_api_Update unbounded, whichever caller sent it there - but kept
// separate rather than folded into updateLocked because it takes an
// EXPLICIT tuner (an RSPduo's overload names its own tuner, independent of
// device_.tuner - the 0.99.34 fix) and there is no acknowledgement flag to
// wait for afterwards: OverloadMsgAck sets none of grChanged/rfChanged/
// fsChanged, so updateLocked's tail would just spin until kUpdateWait for
// nothing. Silent on the ordinary refusal paths (not initialised, already
// abandoned, already stalled) rather than calling setError: this runs off
// the service's own event, not a user action, and overwriting whatever
// error the panel is already showing with "overload acknowledgement
// refused" would only be noise on a device already known to be in trouble.
void SdrPlaySource::ackOverloadLocked(abi::TunerSelectT tuner) {
    if (!initialised_) { return; }
    if (controlAbandoned_ || streamStalled_.load(std::memory_order_acquire)) { return; }
    // Nor into a service that has answered (14), this radio's or another's
    // (0.99.44): an acknowledgement is a vendor call like any other.
    if (teardownMustSkipVendorLocked()) { return; }

    const abi::Api& a = api();
    auto result = std::make_shared<std::promise<ControlAnswer>>();
    std::future<ControlAnswer> done = result->get_future();
    const abi::Api* const table = &a;
    void* const dev = device_.dev;
    const std::int64_t issuedNs = steadyNowNsForControl();
    std::thread worker([table, result, dev, tuner]() {
        ControlAnswer answer;
        answer.err =
            table->Update(dev, tuner, abi::Update_Ctrl_OverloadMsgAck, abi::Update_Ext1_None);
        answer.returnedNs = steadyNowNsForControl();
        result->set_value(answer);
    });

    if (done.wait_for(kControlWait) != std::future_status::ready) {
        // NOT ANSWERED IN kControlWait, exactly as updateLocked, and treated
        // the same way since 0.99.50: listened for until kControlGrace, and
        // only then given up.
        worker.detach();
        auto late = std::make_shared<LateControl>();
        late->answer = std::move(done);
        late->what = "overload acknowledgement";
        late->reason = abi::Update_Ctrl_OverloadMsgAck;
        late->ext1 = abi::Update_Ext1_None;
        late->issuedNs = issuedNs;
        late->table = table;
        beginLateControlLocked(std::move(late));
        return;
    }

    worker.join();
    const abi::ErrT err = done.get().err;
    if (err != abi::Success) {
        core::diagWarnf("source: SDRplay overload acknowledgement failed - %s",
                        errText(a, err).c_str());
        rre::noteControlRefused(this, "sdrplay", rre::Control::Other, "the overload acknowledgement failed: " + errText(a, err));
        noteIfServiceDead(err, "overload acknowledgement");
    }
}

void SdrPlaySource::drainPendingOverloadAcks() {
    // Read without the lock first - the common case (no overload pending) is
    // then two relaxed loads and nothing else, off the pipeline's source
    // thread on every single read() call.
    const bool wantA = link_->pendingOverloadAckA.load(std::memory_order_acquire);
    const bool wantB = link_->pendingOverloadAckB.load(std::memory_order_acquire);
    if (!wantA && !wantB) { return; }
    // TRY, NEVER WAIT (round 3 of the same review - measured: a blocking
    // lock here made read() take 2453 ms behind a single slow GUI-thread
    // control, because devMutex_ is held for that control's WHOLE bounded
    // wait, not just the vendor call itself). read() is the pipeline's
    // source thread - the driver's own rule everywhere else in this file is
    // that nothing on that thread waits on a GUI-thread control in flight
    // (see checkForStallFromRead's comment), and an acknowledgement is no
    // exception. If devMutex_ is busy, the flags are left set exactly as
    // they were and retried on the NEXT read() - a few milliseconds later,
    // not a correctness issue, since the service keeps re-reporting an
    // un-acknowledged overload until it succeeds.
    std::unique_lock<std::mutex> lk(devMutex_, std::try_to_lock);
    if (!lk.owns_lock()) { return; }
    // WHILE A CONTROL IS WAITING FOR ITS LATE ANSWER (0.99.50) the flags are
    // LEFT SET: the acknowledgement is a vendor call and is refused like any
    // other then, and clearing the flag for a refused one would lose it for
    // good. It goes out on the first read() after the radio is given back.
    reapLateControlLocked();
    if (lateControl_) { return; }
    if (wantA && link_->pendingOverloadAckA.exchange(false, std::memory_order_acq_rel)) {
        ackOverloadLocked(abi::Tuner_A);
    }
    if (wantB && link_->pendingOverloadAckB.exchange(false, std::memory_order_acq_rel)) {
        ackOverloadLocked(abi::Tuner_B);
    }
}

// --- frequency ------------------------------------------------------------

bool SdrPlaySource::frequencyRangeHz(double& loHz, double& hiHz) const {
    loHz = 1000.0;
    hiHz = 2000000000.0;
    return true;
}

bool SdrPlaySource::setCenterFrequencyHz(double hz) {
    std::lock_guard<std::mutex> lk(devMutex_);
    // FIRST, before the unchanged-frequency shortcut below: after an abandoned
    // retune the block holds the frequency the radio never reached.
    if (refuseIfVendorUnreachableLocked("retune")) { return false; }
    double lo = 0.0;
    double hi = 0.0;
    frequencyRangeHz(lo, hi);
    if (!(hz >= lo && hz <= hi)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%.0f Hz is outside the RSP's %.0f Hz to %.0f Hz range", hz,
                      lo, hi);
        rre::noteControlRefused(this, "sdrplay", rre::Control::Frequency, "outside the range this radio can tune", /*userRange=*/true);
        setError(buf);
        return false;
    }
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch == nullptr) {
        setError("no SDRplay device is open");
        return false;
    }
    // NOTHING TO SEND WHEN NOTHING CHANGES (0.99.36). The radio is already
    // programmed with this frequency - by Init, if it was written before
    // start(), or by an earlier Update - so a live Update would only ask the
    // service to redo work. The one that mattered is the carry-across tune
    // AppWindow makes the instant a radio is installed: three field logs
    // (0.95.0, 0.96.2, 0.99.27) show the service never answering the first
    // Update sent that soon after Init. The reference makes the same check
    // (SoapySDRPlay3 setFrequency compares rfHz before updating).
    //
    // THAT CHECK IS ONLY AS TRUE AS THE BLOCK, so a refused retune puts the
    // old frequency back (BlockRollback): the 0c59853 review's probe was a
    // refused retune followed by the same request, answered true with nothing
    // sent and a readback the radio had never reached.
    if (ch->tunerParams.rfFreq.rfHz == hz) {
        centerFrequencyHz_.store(hz, std::memory_order_relaxed);
        return true;
    }
    // THE NEW BAND MAY HAVE FEWER LNA STATES (0.99.119): the state is brought into
    // range first, and the person is told nothing - the control's top moves with it.
    if (!lowerLnaToLocked(lnaStatesAt(hz, hdrMode_.load(std::memory_order_relaxed)), "retune")) {
        return false;
    }
    BlockRollback rb;
    rb.save(ch->tunerParams.rfFreq.rfHz);
    ch->tunerParams.rfFreq.rfHz = hz;
    if (!updateLocked(abi::Update_Tuner_Frf, abi::Update_Ext1_None, "retune")) {
        undoRefusedLocked(rb.take());
        return false;
    }
    centerFrequencyHz_.store(hz, std::memory_order_relaxed);
    return true;
}

// --- rate -----------------------------------------------------------------

std::vector<double> SdrPlaySource::supportedSampleRatesHz() const {
    return sdrPlaySupportedRatesHz();
}

bool SdrPlaySource::setSampleRateHz(double hz) {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (refuseIfVendorUnreachableLocked("sample rate change")) { return false; }
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch == nullptr || deviceParams_ == nullptr) {
        setError("no SDRplay device is open");
        return false;
    }

    // Coerced to the nearest supported rate, as the Soapy path does, so a
    // config that asked for something plausible still opens.
    // (The low-IF choice, screen lane S5b: OFF unless the person switched it on; with it off these two lines are the ones that were here.)
    const bool lowIf = lowIfWanted_.load(std::memory_order_relaxed);
    const std::vector<double> rates = lowIf ? sdrPlaySupportedRatesForMode(SdrPlayIfMode::LowIf) : sdrPlaySupportedRatesHz();
    double best = rates.front();
    double bestErr = std::numeric_limits<double>::max();
    for (double r : rates) {
        const double e = std::fabs(r - hz);
        if (e < bestErr) {
            bestErr = e;
            best = r;
        }
    }

    SdrPlayRatePlan plan;
    if (!(lowIf ? sdrPlayRatePlanForMode(best, SdrPlayIfMode::LowIf, plan) : sdrPlayRatePlan(best, plan))) {
        setError("no SDRplay front-end plan for that rate");
        return false;
    }

    abi::ReasonForUpdateT reason = abi::Update_None;
    BlockRollback rb;  // see the class: a refused Update puts every field back
    if (deviceParams_->devParams != nullptr &&
        deviceParams_->devParams->fsFreq.fsHz != plan.fsHz) {
        rb.save(deviceParams_->devParams->fsFreq.fsHz);
        deviceParams_->devParams->fsFreq.fsHz = plan.fsHz;
        reason = static_cast<abi::ReasonForUpdateT>(reason | abi::Update_Dev_Fs);
    }
    if (ch->tunerParams.ifType != plan.ifType) {
        rb.save(ch->tunerParams.ifType);
        ch->tunerParams.ifType = plan.ifType;
        reason = static_cast<abi::ReasonForUpdateT>(reason | abi::Update_Tuner_IfType);
    }
    if (ch->ctrlParams.decimation.decimationFactor != static_cast<unsigned char>(plan.decM) ||
        ch->ctrlParams.decimation.enable != static_cast<unsigned char>(plan.decEnable)) {
        rb.save(ch->ctrlParams.decimation.enable);
        rb.save(ch->ctrlParams.decimation.decimationFactor);
        rb.save(ch->ctrlParams.decimation.wideBandSignal);
        ch->ctrlParams.decimation.enable = static_cast<unsigned char>(plan.decEnable);
        ch->ctrlParams.decimation.decimationFactor = static_cast<unsigned char>(plan.decM);
        ch->ctrlParams.decimation.wideBandSignal = static_cast<unsigned char>(plan.wideBandSignal);
        reason = static_cast<abi::ReasonForUpdateT>(reason | abi::Update_Ctrl_Decimation);
    }
    if (ch->tunerParams.bwType != plan.bwType) {
        rb.save(ch->tunerParams.bwType);
        ch->tunerParams.bwType = plan.bwType;
        reason = static_cast<abi::ReasonForUpdateT>(reason | abi::Update_Tuner_BwType);
    }

    // THE AGC SET POINT FOLLOWS THE RATE (0.99.121, lane SQ1; spec 3.15 section 2.5.3): the range the service takes narrows above 8.064 MSPS and above 9.216
    // MSPS, and a set point left outside it is answered OutOfRange (the field's "AGC change failed" after the person chose 10 MS/s). The one the person asked for
    // is brought into range for the NEW rate and goes in the same Update as the rate when the AGC is on (nothing else is sent when it is off: the block holds
    // the right number for the next time it is switched on).
    {
        const double newFs = plan.fsHz > 0.0 ? plan.fsHz : 2000000.0;
        const int want = sdrPlayAgcSetPointForRate(agcWish_.load(std::memory_order_relaxed), newFs);
        if (ch->ctrlParams.agc.setPoint_dBfs != want) {
            rb.save(ch->ctrlParams.agc.setPoint_dBfs);
            ch->ctrlParams.agc.setPoint_dBfs = want;
            if (ch->ctrlParams.agc.enable != abi::AGC_DISABLE) { reason = static_cast<abi::ReasonForUpdateT>(reason | abi::Update_Ctrl_Agc); }
        }
    }

    // ONE Update carrying every reason that changed. Three separate ones would
    // be three separate disturbances to a live stream for what the API is
    // perfectly happy to do at once.
    if (!updateLocked(reason, abi::Update_Ext1_None, "sample rate change")) {
        undoRefusedLocked(rb.take());
        return false;
    }
    sampleRateHz_.store(best, std::memory_order_relaxed);
    agcSetPoint_.store(ch->ctrlParams.agc.setPoint_dBfs, std::memory_order_relaxed);   // what the block holds now (it follows the rate)
    if (initialised_) {
        link_->rateChangedInWindow.store(true, std::memory_order_relaxed);
        link_->setRateHz.store(best, std::memory_order_relaxed);
        // The numbering may start again with the rate; the next block is a
        // baseline (see Link::cbSampleNumExpected).
        link_->cbSampleNumExpected.store(0, std::memory_order_relaxed);
    }
    if (lowIf) {
        // The first-stream check is armed for the plan just written (G1-13): the next stream is held to it.
        std::lock_guard<std::mutex> ll(lowIfMutex_);
        lowIfPlan_ = plan;
        lowIfOutputRateHz_ = best;
        lowIfStartNs_ = 0;
        lowIfSamples_ = 0;
        lowIfCheckPending_.store(true, std::memory_order_relaxed);
    } else if (lowIfCheckPending_.load(std::memory_order_relaxed)) {
        lowIfCheckPending_.store(false, std::memory_order_relaxed);
    }
    return true;
}

// --- the low-IF choice (screen lane S5b, row G1-13) ------------------------

std::string SdrPlaySource::lowIfNote() const {
    std::lock_guard<std::mutex> lk(lowIfMutex_);
    return lowIfNote_;
}

bool SdrPlaySource::setLowIf(bool on) {
    const bool was = lowIfWanted_.load(std::memory_order_relaxed);
    if (on == was) { return true; }
    if (!openMirror_.load(std::memory_order_relaxed)) {
        setError("no SDRplay device is open");
        return false;
    }
    const double rate = sampleRateHz_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(lowIfMutex_);
        lowIfNote_.clear();
    }
    lowIfWanted_.store(on, std::memory_order_relaxed);
    // The same output rate under the other plan (the nearest the mode has): ONE Update, refused or not like any rate change.
    if (!setSampleRateHz(rate)) {
        const std::string why = lastError();
        lowIfWanted_.store(was, std::memory_order_relaxed);
        lowIfCheckPending_.store(false, std::memory_order_relaxed);
        setSampleRateHz(rate);   // the radio was left where it was by the refused Update; this puts the plan of the old mode back in the driver's own state
        std::lock_guard<std::mutex> lk(lowIfMutex_);
        lowIfNote_ = why;
        return false;
    }
    return true;
}

void SdrPlaySource::lowIfObserve(std::size_t got) {
    if (got == 0) { return; }
    std::unique_lock<std::mutex> lk(lowIfMutex_);
    if (!lowIfCheckPending_.load(std::memory_order_relaxed)) { return; }
    const std::int64_t now = steadyNowNs();
    if (lowIfStartNs_ == 0) {   // the first block opens the window; its own samples are not counted
        lowIfStartNs_ = now;
        lowIfSamples_ = 0;
        return;
    }
    lowIfSamples_ += got;
    const double spanS = static_cast<double>(now - lowIfStartNs_) / 1e9;
    if (spanS < lowIfCheckS_) { return; }
    const double measured = static_cast<double>(lowIfSamples_) / spanS;
    const SdrPlayRatePlan plan = lowIfPlan_;
    lowIfCheckPending_.store(false, std::memory_order_relaxed);
    lk.unlock();
    const LowIfRateVerdict v = sdrPlayLowIfRateVerdict(plan, measured);
    if (v == LowIfRateVerdict::AsPlanned) { return; }   // the radio delivers what the plan says: low-IF stays
    char buf[320];
    std::snprintf(buf, sizeof(buf), "%s (measured %.0f S/s over %.1f s, planned %.0f S/s). Low-IF is switched off and the radio is back on zero-IF.",
                  sdrPlayLowIfRateVerdictSentence(v), measured, spanS, plan.fsHz / static_cast<double>(plan.decM));
    lowIfFallBack(buf);
}

void SdrPlaySource::lowIfFallBack(const std::string& why) {
    double rate = 0.0;
    {
        std::lock_guard<std::mutex> lk(lowIfMutex_);
        lowIfNote_ = why;
        rate = lowIfOutputRateHz_;
    }
    core::diagWarnf("source: SDRplay low-IF fell back to zero-IF: %s", why.c_str());
    // A SETTING THE RADIO DID NOT DELIVER is a report (the owner's rule: every handled fault of a radio): the person switched low-IF on and the radio's first stream did not carry the
    // planned rate, so the radio is back on zero-IF. Said through the one helper for a setting the radio refuses, after the driver's own lock is released (the sentence is scrubbed there).
    rre::noteControlRefused(this, "sdrplay", rre::Control::Other, std::string("low-IF fell back to zero-IF: ") + why);
    lowIfWanted_.store(false, std::memory_order_relaxed);
    setSampleRateHz(rate);   // the zero-IF plan, written to the radio (the output rate where zero-IF has it, else the nearest)
}

// --- gains ----------------------------------------------------------------

std::vector<GainInfo> SdrPlaySource::gains() const {
    std::vector<GainInfo> g;
    // The sign is turned over here and nowhere else - see the header.
    g.push_back(GainInfo{"IF", -59.0, -20.0, 1.0, GainUnit::Decibels});
    const int states = lnaStatesNow();
    g.push_back(GainInfo{"LNA", 0.0, static_cast<double>(states - 1), 1.0, GainUnit::Steps});
    return g;
}

int SdrPlaySource::lnaStatesNow() const {
    return lnaStatesAt(centerFrequencyHz_.load(std::memory_order_relaxed), hdrMode_.load(std::memory_order_relaxed));
}

// What the radio would have at `rfHz`, on the input it is on.
int SdrPlaySource::lnaStatesAt(double rfHz, bool hdr) const {
    bool hiZ = false;
    {
        std::lock_guard<std::mutex> nlk(nameMutex_);
        hiZ = (antenna_ == "Hi-Z");
    }
    return sdrPlayLnaStateCountAt(hwVer_.load(std::memory_order_relaxed), rfHz, hiZ, hdr);
}

// BEFORE A CHANGE THAT LEAVES FEWER LNA STATES: lowering is always valid where the
// radio is now, so it is never asked to be somewhere with a state it does not have.
bool SdrPlaySource::lowerLnaToLocked(int states, const char* what) {
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch == nullptr || ch->tunerParams.gain.LNAstate < states) { return true; }
    BlockRollback rb;
    rb.save(ch->tunerParams.gain.LNAstate);
    ch->tunerParams.gain.LNAstate = static_cast<unsigned char>(states - 1);
    if (!updateLocked(abi::Update_Tuner_Gr, abi::Update_Ext1_None, what)) {
        undoRefusedLocked(rb.take());
        return false;
    }
    lnaState_.store(states - 1, std::memory_order_relaxed);
    return true;
}

double SdrPlaySource::gainDb(const std::string& name) const {
    if (name == "IF") {
        return -static_cast<double>(ifReductionDb_.load(std::memory_order_relaxed));
    }
    if (name == "LNA") { return static_cast<double>(lnaState_.load(std::memory_order_relaxed)); }
    return 0.0;
}

bool SdrPlaySource::setGainDb(const std::string& name, double db) {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (refuseIfVendorUnreachableLocked((name == "LNA") ? "LNA state change" : "IF gain change")) {
        return false;
    }
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch == nullptr) {
        setError("no SDRplay device is open");
        return false;
    }

    if (name == "IF") {
        if (autoGain_.load(std::memory_order_relaxed)) {
            // The API refuses a gRdB write while its AGC owns the field, and
            // pretending otherwise would leave the panel showing a number the
            // radio is not at.
            setError("the IF gain is under the RSP's AGC - turn the AGC off to set it by hand");
            return false;
        }
        // CLAMPED, not refused: the DeviceSource contract, and gainDb reports
        // what was actually programmed.
        const int reduction = std::clamp(static_cast<int>(std::llround(-db)), 20, 59);
        if (ch->tunerParams.gain.gRdB != reduction) {
            BlockRollback rb;
            rb.save(ch->tunerParams.gain.gRdB);
            ch->tunerParams.gain.gRdB = reduction;
            if (!updateLocked(abi::Update_Tuner_Gr, abi::Update_Ext1_None, "IF gain change")) {
                undoRefusedLocked(rb.take());
                return false;
            }
        }
        ifReductionDb_.store(reduction, std::memory_order_relaxed);
        return true;
    }

    if (name == "LNA") {
        const int states = lnaStatesNow();
        const int state = std::clamp(static_cast<int>(std::llround(db)), 0, states - 1);
        if (ch->tunerParams.gain.LNAstate != static_cast<unsigned char>(state)) {
            BlockRollback rb;
            rb.save(ch->tunerParams.gain.LNAstate);
            ch->tunerParams.gain.LNAstate = static_cast<unsigned char>(state);
            if (!updateLocked(abi::Update_Tuner_Gr, abi::Update_Ext1_None, "LNA state change")) {
                undoRefusedLocked(rb.take());
                return false;
            }
        }
        lnaState_.store(state, std::memory_order_relaxed);
        return true;
    }

    setError("the RSP has no gain called '" + name + "'");
    return false;
}

// THE SET POINT THE SERVICE TAKES AT THE RATE THE BLOCK HOLDS (0.99.121, lane SQ1; SDRplay API Specification 3.15, section 2.5.3). The range narrows with the ADC rate
// (below 8.064 MSPS -72, up to 9.216 -60, above -48; the top is -20 with the normal minimum gain reduction this driver sets), and the service answers OutOfRange
// outside it - so the number the person asked for is kept (agcWish_) and what is SENT is that number brought into range.
int SdrPlaySource::agcSetPointForBlockLocked(int wanted) const {
    double fs = 2000000.0;
    if (deviceParams_ != nullptr && deviceParams_->devParams != nullptr && deviceParams_->devParams->fsFreq.fsHz > 0.0) { fs = deviceParams_->devParams->fsFreq.fsHz; }
    return sdrPlayAgcSetPointForRate(wanted, fs);
}

bool SdrPlaySource::setAutoGain(bool on) {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (refuseIfVendorUnreachableLocked("AGC change")) { return false; }
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch == nullptr) {
        setError("no SDRplay device is open");
        return false;
    }
    const abi::AgcControlT want = on ? abi::AGC_CTRL_EN : abi::AGC_DISABLE;
    if (ch->ctrlParams.agc.enable != want) {
        BlockRollback rb;
        rb.save(ch->ctrlParams.agc.enable);
        rb.save(ch->ctrlParams.agc.setPoint_dBfs);
        ch->ctrlParams.agc.enable = want;
        ch->ctrlParams.agc.setPoint_dBfs = agcSetPointForBlockLocked(agcWish_.load(std::memory_order_relaxed));
        if (!updateLocked(abi::Update_Ctrl_Agc, abi::Update_Ext1_None, "AGC change")) {
            undoRefusedLocked(rb.take());
            return false;
        }
    }
    autoGain_.store(on, std::memory_order_relaxed);
    if (!on) {
        // Coming off the AGC, the field holds whatever the loop last wrote.
        // Put our own number back so the panel and the radio agree - and if
        // the service refuses that, leave the field saying what the radio IS
        // at, so the next IF change is not taken for "nothing to send".
        BlockRollback rb;
        const int loopLeft = ch->tunerParams.gain.gRdB;
        rb.save(ch->tunerParams.gain.gRdB);
        ch->tunerParams.gain.gRdB = ifReductionDb_.load(std::memory_order_relaxed);
        if (!updateLocked(abi::Update_Tuner_Gr, abi::Update_Ext1_None, "IF gain restore")) {
            undoRefusedLocked(rb.take());
            // HALF OF THIS WAS TAKEN (the review of 6e308c3). The AGC is off -
            // that Update was accepted, and autoGain() says so - but the radio
            // kept the reduction the loop left, so gainDb("IF") reports THAT
            // rather than our number, and the caller hears false: until then
            // this answered true with a gain the radio was not at.
            ifReductionDb_.store(loopLeft, std::memory_order_relaxed);
            return false;
        }
    }
    return true;
}

bool SdrPlaySource::setAgcSetPointDbfs(int dbfs) {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (refuseIfVendorUnreachableLocked("AGC set point change")) { return false; }
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch == nullptr) {
        setError("no SDRplay device is open");
        return false;
    }
    // WHAT WAS ASKED (kept, and gone back to when the rate comes down) AND WHAT IS SENT (that, in the range the service takes at this rate; 0.99.121).
    const int wished = std::clamp(dbfs, -72, 0);
    const int clamped = agcSetPointForBlockLocked(wished);
    BlockRollback rb;
    rb.save(ch->ctrlParams.agc.setPoint_dBfs);
    ch->ctrlParams.agc.setPoint_dBfs = clamped;
    if (autoGain_.load(std::memory_order_relaxed) &&
        !updateLocked(abi::Update_Ctrl_Agc, abi::Update_Ext1_None, "AGC set point change")) {
        // The mirror is written only once the radio took it (0.99.36).
        undoRefusedLocked(rb.take());
        return false;
    }
    agcWish_.store(wished, std::memory_order_relaxed);
    agcSetPoint_.store(clamped, std::memory_order_relaxed);
    return true;
}

// --- antennas -------------------------------------------------------------

std::vector<std::string> SdrPlaySource::antennas() const {
    const unsigned char hw = hwVer_.load(std::memory_order_relaxed);
    abi::RspDuoModeT mode = abi::RspDuoMode_Unknown;
    {
        std::lock_guard<std::mutex> lk(devMutex_);
        mode = device_.rspDuoMode;
    }
    return sdrPlayAntennas(hw, mode);
}

std::string SdrPlaySource::antenna() const {
    std::lock_guard<std::mutex> lk(nameMutex_);
    return antenna_;
}

bool SdrPlaySource::reselectTunerLocked(abi::TunerSelectT tuner) {
    const abi::Api& a = api();
    // A STALLED OPEN makes no unbounded vendor call (review of 3813659b, S3): the re-select is a ReleaseDevice and a SelectDevice, so it is refused.
    if (stalledThisOpen_.load(std::memory_order_acquire)) {
        setError("the SDRplay stream stalled - pick the radio again before changing the tuner");
        return false;
    }
    // Everything we have programmed lives in memory the service owns and will
    // free at ReleaseDevice, so it has to be COPIED OUT before the release and
    // written back after the new select - the reference does exactly this
    // (SoapySDRPlay3 selectDevice's save/restore).
    abi::DevParamsT savedDev{};
    abi::RxChannelParamsT savedCh{};
    bool haveDev = false;
    if (deviceParams_ != nullptr) {
        if (deviceParams_->devParams != nullptr) {
            savedDev = *deviceParams_->devParams;
            haveDev = true;
        }
        abi::RxChannelParamsT* ch = chParamsLocked();
        if (ch != nullptr) { savedCh = *ch; }
    }

    // API specification 3.15, section 3.4: LockDeviceApi "may also be used prior to calling sdrplay_api_ReleaseDevice() if it is
    // necessary to reselect the same device" - so the lock is taken BEFORE the release and held through SelectDevice, which leaves no
    // window for another application to take the RSPduo in between. Unlocked on every exit.
    const abi::ErrT lerr = a.LockDeviceApi();
    if (lerr != abi::Success) {
        setError("SDRplay LockDeviceApi failed: " + errText(a, lerr));
        return false;
    }
    const abi::ErrT rerr = a.ReleaseDevice(&device_);
    selected_ = false;
    deviceParams_ = nullptr;
    if (rerr != abi::Success) {
        a.UnlockDeviceApi();
        rre::noteVendorCallFault(this, "sdrplay", "release", "ReleaseDevice failed: " + errText(a, rerr), false);
        setError("SDRplay ReleaseDevice failed: " + errText(a, rerr));
        return false;
    }

    device_.tuner = tuner;
    device_.rspDuoMode = abi::RspDuoMode_Single_Tuner;
    const abi::ErrT serr = a.SelectDevice(&device_);
    a.UnlockDeviceApi();
    if (serr != abi::Success) {
        setError("SDRplay SelectDevice failed: " + errText(a, serr));
        return false;
    }
    selected_ = true;
    if (!getParamsLocked()) { return false; }

    if (haveDev && deviceParams_->devParams != nullptr) { *deviceParams_->devParams = savedDev; }
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch != nullptr) { *ch = savedCh; }
    return true;
}

bool SdrPlaySource::setAntenna(const std::string& name) {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (refuseIfVendorUnreachableLocked("antenna change")) { return false; }
    const unsigned char hw = hwVer_.load(std::memory_order_relaxed);
    const std::vector<std::string> list = sdrPlayAntennas(hw, device_.rspDuoMode);
    if (std::find(list.begin(), list.end(), name) == list.end()) {
        setError("this RSP has no antenna called '" + name + "'");
        return false;
    }
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch == nullptr) {
        setError("no SDRplay device is open");
        return false;
    }

    if (hw == abi::kRspDx || hw == abi::kRspDxR2) {
        if (deviceParams_->devParams == nullptr) {
            setError("no SDRplay device parameters");
            return false;
        }
        // Each field put back if its own Update is refused (BlockRollback).
        BlockRollback rb;
        rb.save(deviceParams_->devParams->rspDxParams.antennaSel);
        deviceParams_->devParams->rspDxParams.antennaSel =
            (name == "Antenna B")   ? abi::RspDx_ANTENNA_B
            : (name == "Antenna C") ? abi::RspDx_ANTENNA_C
                                    : abi::RspDx_ANTENNA_A;
        // The RSPdx's controls are ALL in the extension-1 word, which is why
        // this is the one Update in the driver whose first reason is None.
        if (!updateLocked(abi::Update_None, abi::Update_RspDx_AntennaControl, "antenna change")) {
            undoRefusedLocked(rb.take());
            return false;
        }
    } else if (hw == abi::kRsp2) {
        if (name == "Hi-Z") {
            if (!lowerLnaToLocked(sdrPlayLnaStateCountAt(hw, centerFrequencyHz_.load(std::memory_order_relaxed), /*hiZ=*/true, /*hdr=*/false),
                                  "antenna change")) {
                return false;
            }
            BlockRollback rb;
            rb.save(ch->rsp2TunerParams.amPortSel);
            ch->rsp2TunerParams.amPortSel = abi::Rsp2_AMPORT_1;
            if (!updateLocked(abi::Update_Rsp2_AmPortSelect, abi::Update_Ext1_None,
                              "antenna change")) {
                undoRefusedLocked(rb.take());
                return false;
            }
        } else {
            bool cameOffHiZ = false;
            if (ch->rsp2TunerParams.amPortSel == abi::Rsp2_AMPORT_1) {
                // Come off Hi-Z FIRST: the antenna switch means nothing while
                // the AM port owns the input.
                BlockRollback rbPort;
                rbPort.save(ch->rsp2TunerParams.amPortSel);
                ch->rsp2TunerParams.amPortSel = abi::Rsp2_AMPORT_2;
                if (!updateLocked(abi::Update_Rsp2_AmPortSelect, abi::Update_Ext1_None,
                                  "antenna change")) {
                    undoRefusedLocked(rbPort.take());
                    return false;
                }
                cameOffHiZ = true;
            }
            // The port change above was TAKEN if we got here, so only the
            // antenna switch is put back on a refusal of this one.
            BlockRollback rb;
            const abi::Rsp2AntennaSelectT switchWas = ch->rsp2TunerParams.antennaSel;
            rb.save(ch->rsp2TunerParams.antennaSel);
            ch->rsp2TunerParams.antennaSel =
                (name == "Antenna B") ? abi::Rsp2_ANTENNA_B : abi::Rsp2_ANTENNA_A;
            if (!updateLocked(abi::Update_Rsp2_AntennaControl, abi::Update_Ext1_None,
                              "antenna change")) {
                undoRefusedLocked(rb.take());
                if (cameOffHiZ) {
                    // ...AND THE RADIO IS NO LONGER ON Hi-Z (the review of
                    // 6e308c3): it is on port 2 with the switch where it was,
                    // so that is what antenna() says - it used to go on
                    // saying "Hi-Z". Still false: the request was not met.
                    std::lock_guard<std::mutex> nlk(nameMutex_);
                    antenna_ = (switchWas == abi::Rsp2_ANTENNA_B) ? "Antenna B" : "Antenna A";
                }
                return false;
            }
        }
    } else if (hw == abi::kRspDuo) {
        return setRspDuoAntennaLocked(name);
    }
    // Everything else has one antenna and accepting its own name is the
    // DeviceSource contract.

    {
        std::lock_guard<std::mutex> nlk(nameMutex_);
        antenna_ = name;
    }
    return true;
}

std::string SdrPlaySource::rspDuoAntennaLocked() const {
    if (device_.tuner == abi::Tuner_B) { return "Tuner 2"; }
    const abi::RxChannelParamsT* ch = chParamsLocked();
    return (ch != nullptr && ch->rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_1)
               ? "Hi-Z"
               : "Tuner 1";
}

// THE RSPduo's THREE INPUTS. "Hi-Z" is tuner A with tuner1AmPortSel on AMPORT_1
// (API specification 3.15: sdrplay_api_Update_RspDuo_AmPortSelect applies that
// field, and SwapRspDuoActiveTuner takes it for the move to tuner A). Every
// Update here is sent only while streaming (updateLocked); on a stopped radio
// the block is written and Init programs it.
bool SdrPlaySource::setRspDuoAntennaLocked(const std::string& name) {
    const bool wantHiZ = (name == "Hi-Z");
    const abi::TunerSelectT want = (name == "Tuner 2") ? abi::Tuner_B : abi::Tuner_A;
    const abi::RspDuoAmPortSelectT wantPort = wantHiZ ? abi::RspDuo_AMPORT_1 : abi::RspDuo_AMPORT_2;
    abi::RxChannelParamsT* ch = chParamsLocked();

    const auto noteWhereItIs = [this]() {
        std::lock_guard<std::mutex> nlk(nameMutex_);
        antenna_ = rspDuoAntennaLocked();
    };
    const auto sendPort = [this, &ch, &noteWhereItIs](abi::RspDuoAmPortSelectT port) {
        BlockRollback rb;
        rb.save(ch->rspDuoTunerParams.tuner1AmPortSel);
        ch->rspDuoTunerParams.tuner1AmPortSel = port;
        if (!updateLocked(abi::Update_RspDuo_AmPortSelect, abi::Update_Ext1_None,
                          "antenna change")) {
            undoRefusedLocked(rb.take());
            return false;
        }
        noteWhereItIs();
        return true;
    };

    // Come off Hi-Z FIRST, as the RSP2 does, before anything else is moved.
    if (!wantHiZ && device_.tuner == abi::Tuner_A &&
        ch->rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_1) {
        if (!sendPort(abi::RspDuo_AMPORT_2)) { return false; }
    }

    // The Hi-Z port has fewer LNA states than the other inputs: brought into
    // range BEFORE the radio is on it.
    constexpr int kTop = abi::kRspDuoHiZLnaStates - 1;
    if (wantHiZ && ch->tunerParams.gain.LNAstate > kTop) {
        BlockRollback rb;
        rb.save(ch->tunerParams.gain.LNAstate);
        ch->tunerParams.gain.LNAstate = static_cast<unsigned char>(kTop);
        if (!updateLocked(abi::Update_Tuner_Gr, abi::Update_Ext1_None, "antenna change")) {
            undoRefusedLocked(rb.take());
            return false;
        }
        lnaState_.store(kTop, std::memory_order_relaxed);
    }

    if (want != device_.tuner) {
        if (initialised_) {
            // Live: the API has a call for exactly this and it is the only
            // way to move the tuner without dropping the stream.
            const abi::Api& a = api();
            if (a.SwapRspDuoActiveTuner == nullptr) {
                setError("this SDRplay API has no SwapRspDuoActiveTuner");
                return false;
            }
            const abi::ErrT err = a.SwapRspDuoActiveTuner(device_.dev, &device_.tuner, wantPort);
            if (err != abi::Success) {
                setError(rre::noteControlRefusedText(this, "sdrplay", rre::Control::Antenna, "SwapRspDuoActiveTuner failed: " + errText(a, err)));
                return false;
            }
            device_.tuner = want;
        } else {
            // Stopped: the tuner is fixed at SelectDevice, so there is
            // nothing for it but a release and a re-select.
            if (!reselectTunerLocked(want)) { return false; }
        }
        ch = chParamsLocked();
        if (ch == nullptr) {
            setError("no SDRplay device is open");
            return false;
        }
        noteWhereItIs();
    }

    // The port itself, on tuner A: the one thing "Hi-Z" and "Tuner 1" differ in.
    if (device_.tuner == abi::Tuner_A && ch->rspDuoTunerParams.tuner1AmPortSel != wantPort) {
        if (!sendPort(wantPort)) { return false; }
    }

    std::lock_guard<std::mutex> nlk(nameMutex_);
    antenna_ = name;
    return true;
}

// --- the switches ---------------------------------------------------------

bool SdrPlaySource::biasTeeSupported() const {
    switch (hwVer_.load(std::memory_order_relaxed)) {
        case abi::kRsp1A:
        case abi::kRsp1B:
        case abi::kRsp2:
        case abi::kRspDuo:
        case abi::kRspDx:
        case abi::kRspDxR2: return true;
        default: break;
    }
    // The original RSP1 has no bias tee at all.
    return false;
}

bool SdrPlaySource::setBiasT(bool on) {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (refuseIfVendorUnreachableLocked("bias tee change")) { return false; }
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch == nullptr) {
        setError("no SDRplay device is open");
        return false;
    }
    const unsigned char hw = hwVer_.load(std::memory_order_relaxed);
    const unsigned char v = on ? 1 : 0;
    abi::ReasonForUpdateT reason = abi::Update_None;
    abi::ReasonForUpdateExt1T ext1 = abi::Update_Ext1_None;
    BlockRollback rb;  // a refused switch is put back (see the class)

    switch (hw) {
        case abi::kRsp1A:
        case abi::kRsp1B:
            rb.save(ch->rsp1aTunerParams.biasTEnable);
            ch->rsp1aTunerParams.biasTEnable = v;
            reason = abi::Update_Rsp1a_BiasTControl;
            break;
        case abi::kRsp2:
            rb.save(ch->rsp2TunerParams.biasTEnable);
            ch->rsp2TunerParams.biasTEnable = v;
            reason = abi::Update_Rsp2_BiasTControl;
            break;
        case abi::kRspDuo:
            rb.save(ch->rspDuoTunerParams.biasTEnable);
            ch->rspDuoTunerParams.biasTEnable = v;
            reason = abi::Update_RspDuo_BiasTControl;
            break;
        case abi::kRspDx:
        case abi::kRspDxR2:
            if (deviceParams_->devParams == nullptr) {
                setError("no SDRplay device parameters");
                return false;
            }
            rb.save(deviceParams_->devParams->rspDxParams.biasTEnable);
            deviceParams_->devParams->rspDxParams.biasTEnable = v;
            ext1 = abi::Update_RspDx_BiasTControl;
            break;
        default:
            setError("this RSP has no bias tee");
            return false;
    }
    if (!updateLocked(reason, ext1, "bias tee change")) {
        undoRefusedLocked(rb.take());
        return false;
    }
    biasT_.store(on, std::memory_order_relaxed);
    core::diagLogf("source: SDRplay bias tee %s", on ? "ON" : "off");
    return true;
}

bool SdrPlaySource::rfNotchSupported() const {
    switch (hwVer_.load(std::memory_order_relaxed)) {
        case abi::kRsp1A:
        case abi::kRsp1B:
        case abi::kRsp2:
        case abi::kRspDuo:
        case abi::kRspDx:
        case abi::kRspDxR2: return true;
        default: break;
    }
    return false;
}

bool SdrPlaySource::setRfNotch(bool on) {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (refuseIfVendorUnreachableLocked("FM notch change")) { return false; }
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch == nullptr) {
        setError("no SDRplay device is open");
        return false;
    }
    const unsigned char hw = hwVer_.load(std::memory_order_relaxed);
    const unsigned char v = on ? 1 : 0;
    abi::ReasonForUpdateT reason = abi::Update_None;
    abi::ReasonForUpdateExt1T ext1 = abi::Update_Ext1_None;
    BlockRollback rb;  // a refused switch is put back (see the class)

    switch (hw) {
        case abi::kRsp1A:
        case abi::kRsp1B:
            if (deviceParams_->devParams == nullptr) {
                setError("no SDRplay device parameters");
                return false;
            }
            // NOT in the channel block on an RSP1A/1B: the notch is in front
            // of the whole front end, so the API puts it in DevParams.
            rb.save(deviceParams_->devParams->rsp1aParams.rfNotchEnable);
            deviceParams_->devParams->rsp1aParams.rfNotchEnable = v;
            reason = abi::Update_Rsp1a_RfNotchControl;
            break;
        case abi::kRsp2:
            rb.save(ch->rsp2TunerParams.rfNotchEnable);
            ch->rsp2TunerParams.rfNotchEnable = v;
            reason = abi::Update_Rsp2_RfNotchControl;
            break;
        case abi::kRspDuo:
            rb.save(ch->rspDuoTunerParams.rfNotchEnable);
            ch->rspDuoTunerParams.rfNotchEnable = v;
            reason = abi::Update_RspDuo_RfNotchControl;
            break;
        case abi::kRspDx:
        case abi::kRspDxR2:
            if (deviceParams_->devParams == nullptr) {
                setError("no SDRplay device parameters");
                return false;
            }
            rb.save(deviceParams_->devParams->rspDxParams.rfNotchEnable);
            deviceParams_->devParams->rspDxParams.rfNotchEnable = v;
            ext1 = abi::Update_RspDx_RfNotchControl;
            break;
        default:
            setError("this RSP has no broadcast FM notch");
            return false;
    }
    if (!updateLocked(reason, ext1, "FM notch change")) {
        undoRefusedLocked(rb.take());
        return false;
    }
    rfNotch_.store(on, std::memory_order_relaxed);
    return true;
}

bool SdrPlaySource::dabNotchSupported() const {
    switch (hwVer_.load(std::memory_order_relaxed)) {
        case abi::kRsp1A:
        case abi::kRsp1B:
        case abi::kRspDuo:
        case abi::kRspDx:
        case abi::kRspDxR2: return true;
        default: break;
    }
    // The RSP2 has an FM notch and no DAB one.
    return false;
}

bool SdrPlaySource::setDabNotch(bool on) {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (refuseIfVendorUnreachableLocked("DAB notch change")) { return false; }
    abi::RxChannelParamsT* ch = chParamsLocked();
    if (ch == nullptr) {
        setError("no SDRplay device is open");
        return false;
    }
    const unsigned char hw = hwVer_.load(std::memory_order_relaxed);
    const unsigned char v = on ? 1 : 0;
    abi::ReasonForUpdateT reason = abi::Update_None;
    abi::ReasonForUpdateExt1T ext1 = abi::Update_Ext1_None;
    BlockRollback rb;  // a refused switch is put back (see the class)

    switch (hw) {
        case abi::kRsp1A:
        case abi::kRsp1B:
            if (deviceParams_->devParams == nullptr) {
                setError("no SDRplay device parameters");
                return false;
            }
            rb.save(deviceParams_->devParams->rsp1aParams.rfDabNotchEnable);
            deviceParams_->devParams->rsp1aParams.rfDabNotchEnable = v;
            reason = abi::Update_Rsp1a_RfDabNotchControl;
            break;
        case abi::kRspDuo:
            rb.save(ch->rspDuoTunerParams.rfDabNotchEnable);
            ch->rspDuoTunerParams.rfDabNotchEnable = v;
            reason = abi::Update_RspDuo_RfDabNotchControl;
            break;
        case abi::kRspDx:
        case abi::kRspDxR2:
            if (deviceParams_->devParams == nullptr) {
                setError("no SDRplay device parameters");
                return false;
            }
            rb.save(deviceParams_->devParams->rspDxParams.rfDabNotchEnable);
            deviceParams_->devParams->rspDxParams.rfDabNotchEnable = v;
            ext1 = abi::Update_RspDx_RfDabNotchControl;
            break;
        default:
            setError("this RSP has no DAB notch");
            return false;
    }
    if (!updateLocked(reason, ext1, "DAB notch change")) {
        undoRefusedLocked(rb.take());
        return false;
    }
    dabNotch_.store(on, std::memory_order_relaxed);
    return true;
}

bool SdrPlaySource::hdrModeSupported() const {
    const unsigned char hw = hwVer_.load(std::memory_order_relaxed);
    return hw == abi::kRspDx || hw == abi::kRspDxR2;
}

bool SdrPlaySource::setHdrMode(bool on) {
    std::lock_guard<std::mutex> lk(devMutex_);
    if (refuseIfVendorUnreachableLocked("HDR mode change")) { return false; }
    if (!hdrModeSupported()) {
        setError("HDR mode is an RSPdx feature");
        return false;
    }
    if (deviceParams_ == nullptr || deviceParams_->devParams == nullptr) {
        setError("no SDRplay device is open");
        return false;
    }
    if (!lowerLnaToLocked(lnaStatesAt(centerFrequencyHz_.load(std::memory_order_relaxed), on), "HDR mode change")) {
        return false;
    }
    BlockRollback rb;
    rb.save(deviceParams_->devParams->rspDxParams.hdrEnable);
    deviceParams_->devParams->rspDxParams.hdrEnable = on ? 1 : 0;
    if (!updateLocked(abi::Update_None, abi::Update_RspDx_HdrEnable, "HDR mode change")) {
        undoRefusedLocked(rb.take());
        return false;
    }

    // THE HDR BANDWIDTH IS THE ONE FIELD WHOSE OFFSET MOVED BETWEEN API
    // VERSIONS (sdrplay_api_decl.hpp, kRspDxTunerLayoutVersion): at 3.07 and
    // 3.11 it sits four bytes lower inside the channel block. Writing it
    // against an older service would land on padding at best and on the
    // neighbouring member at worst, so below 3.15 we leave the API's own
    // default (1.7 MHz) alone and say so once.
    const float ver = apiVersion_.load(std::memory_order_relaxed);
    if (on && !abi::versionAtLeast(ver, abi::kRspDxTunerLayoutVersion)) {
        core::diagLogf(
            "source: SDRplay HDR bandwidth left at the API default - it moved in the parameter "
            "block after 3.11 and this service reports %.2f",
            static_cast<double>(ver));
        rre::noteControlRefused(this, "sdrplay", rre::Control::Bandwidth, "the HDR bandwidth could not be set: this service's parameter block has no field for it");
    } else if (on) {
        abi::RxChannelParamsT* ch = chParamsLocked();
        if (ch != nullptr) {
            ch->rspDxTunerParams.hdrBw = abi::RspDx_HDRMODE_BW_1_700;
            updateLocked(abi::Update_None, abi::Update_RspDx_HdrBw, "HDR bandwidth change");
        }
    }

    hdrMode_.store(on, std::memory_order_relaxed);
    return true;
}

// --- health ---------------------------------------------------------------

std::string SdrPlaySource::streamHealthLine() {
    // The test seam: both of the window's lines, the health line and then the
    // service-gap line on a line of its own, exactly as the log receives them
    // - or nothing, when the window has nothing.
    std::lock_guard<std::mutex> lk(link_->healthMutex);
    std::string gapLine;
    std::string line = healthLineLocked(*link_, nullptr, &gapLine);
    if (!line.empty() && !gapLine.empty()) {
        line += '\n';
        line += gapLine;
    }
    return line;
}

void SdrPlaySource::setStreamHealthWindowForTest(std::chrono::milliseconds w) {
    std::lock_guard<std::mutex> lk(link_->healthMutex);
    link_->healthWindow = w;
}

void SdrPlaySource::setStreamStallLimitForTest(std::chrono::milliseconds w) {
    link_->stallLimitNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(w).count(),
                              std::memory_order_relaxed);
}

void SdrPlaySource::checkForStallFromRead() {
    // THE PIPELINE'S SOURCE THREAD, on a read that came back empty. No
    // devMutex_: a GUI-thread control can hold it for up to kControlWait +
    // kUpdateWait, and the reader must not queue behind that. Everything read
    // here is atomic, and the one thing raised (streamStalled_) is read by
    // vendorUnreachableLocked() as an atomic too.
    if (!link_->accepting.load(std::memory_order_relaxed)) { return; }
    if (streamStalled_.load(std::memory_order_acquire)) { return; }
    // A CONTROL IS WAITING FOR ITS ANSWER (0.99.50): the specification says an
    // Update may stop the stream, change the values and start it again, so
    // silence now is not evidence of a dead service. kControlGrace bounds it
    // instead, and the clocks restart when the answer comes.
    if (lateControlPending_.load(std::memory_order_acquire)) { return; }
    const std::int64_t start = link_->streamStartNs.load(std::memory_order_relaxed);
    if (start == 0) { return; }
    const std::int64_t now = steadyNowNs();
    const std::int64_t limit = link_->stallLimitNs.load(std::memory_order_relaxed);

    // THE READER MUST HAVE BEEN SEEING NOTHING, READ AFTER READ, FOR THE WHOLE
    // LIMIT (the 0c59853 review). A healthy pipeline's empty reads are about
    // 46 ms apart on this Windows desk, not the ~20 ms kReadWait suggests:
    // measured by testAStallIsStillNamedWhenTheReaderIsSlow, and consistent
    // with the 20 ms wait and the pipeline's 1 ms back-off each being rounded
    // up to the 15.6 ms timer tick. A gap far longer than that between two
    // empty reads means THIS process was not running - laptop sleep, a paused
    // VM, a debugger - and then the service's callback thread, which lives in
    // this process too, was not running either. Such a gap starts a new run
    // instead of counting as silence.
    //
    // "FAR LONGER" IS max(1 s, limit / 4) - 1.25 s at the real limit (the
    // review of 6e308c3). It was a fixed 250 ms, and a busy machine's reader
    // is later than that on its own: every late read restarted the run, so a
    // real stall was declared after 14.4 s at 4x CPU oversubscription and not
    // at all in 20 s at 8x, against a 5 s limit - the rule that keeps a freeze
    // from being called a stall hid the stall. A second and more is still a
    // freeze by any measure (a healthy read is twenty-odd times sooner), and a
    // shorter freeze counted as silence can only matter if the reader AND the
    // callback clock below then both see nothing for the rest of the limit.
    const std::int64_t readerGapNs = std::max<std::int64_t>(1000LL * 1000000LL, limit / 4);
    const std::int64_t prevEmpty = link_->lastEmptyReadNs.exchange(now, std::memory_order_relaxed);
    std::int64_t emptySince = link_->emptySinceNs.load(std::memory_order_relaxed);
    if (prevEmpty == 0 || now - prevEmpty > readerGapNs || emptySince == 0) {
        link_->emptySinceNs.store(now, std::memory_order_relaxed);
        return;
    }
    if (now - emptySince < limit) { return; }

    // ...AND THE SERVICE MUST NOT HAVE CALLED US FOR IT EITHER.
    const std::int64_t last = link_->lastCallbackNs.load(std::memory_order_relaxed);
    const std::int64_t since = (last > start) ? last : start;
    if (now - since < limit) { return; }
    stalledThisOpen_.store(true, std::memory_order_release);   // before streamStalled_, so a close never sees one without the other
    if (streamStalled_.exchange(true, std::memory_order_acq_rel)) { return; }

    // (Until 0.99.112 a stall was treated like a service that answered 14: the
    // session was latched and nothing of ours entered the vendor DLL again - the
    // 0.97.0 RSPdx hang report is a teardown walking into a wedged service.)
    // FAULT B: a quiet stream is NOT proof the service is gone (the RSP1A of
    // 22 Nov answered NotInitialised to its next two controls, so it was alive).
    // The session is no longer declared lost here: the pipeline stops, the
    // teardown tries Uninit/ReleaseDevice through bounded calls, and a clean Uninit
    // lets the user's next START run Init again. Only a call that really does not
    // answer (or ServiceNotResponding) latches the session, as before.
    noteFaultOn(*link_, "stream", sdrPlayStreamStalledSentence(), /*endsWithStream=*/true);
    core::diagWarnf("source: SDRplay stream stalled - no callback for %lld ms; the stream is "
                    "stopped, the radio is released on STOP or when another is picked",
                    static_cast<long long>((now - since) / 1000000));
    rre::noteStreamTrouble(this, "sdrplay", {static_cast<double>((now - since) / 1000000000), 0, 0, 0, 0, static_cast<long long>((now - since) / 1000000)});
}

std::uint64_t SdrPlaySource::droppedSamples() const {
    return link_->dropped.load(std::memory_order_relaxed);
}

std::uint64_t SdrPlaySource::overloadEvents() const {
    return link_->overloads.load(std::memory_order_relaxed);
}

void SdrPlaySource::setOverloadLogIntervalForTest(std::chrono::milliseconds interval) {
    link_->overloadLogIntervalNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count(), std::memory_order_relaxed);
}

double SdrPlaySource::currentGainDb() const {
    return link_->currGainDb.load(std::memory_order_relaxed);
}

bool SdrPlaySource::haveCurrentGainDb() const {
    return link_->haveGainDb.load(std::memory_order_relaxed);
}

}  // namespace cascade::source
