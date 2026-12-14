// updater.hpp - "there is a newer FoxSDR, and here is what it fixes".
//
// WHY THIS EXISTS. Nothing ever told an installed copy that a newer one
// existed. When 0.55.0 fixed a fault that stopped EVERY earlier build from
// detecting any radio at all, there was no way to reach the people running
// one: downloads are anonymous by design, and of 49 people who took a broken
// build, 46 never came back to the site. They are still running it. This is
// how that stops being true for the next fault.
//
// WHAT IT IS NOT. It does not update anything by itself. The check is a GET
// that returns a version and some text; downloading and installing happen only
// when the user presses a button, and the same rules the plugin catalogue
// follows apply to the download: https only, a size cap, no cross-host
// redirect, and the bytes become an executable ONLY after their sha256 matches
// the digest the server published. An updater that skipped that would be a
// remote code execution feature with a friendly name.
//
// WHAT IT SENDS. The version currently running, as a query parameter, so the
// server can say what changed since. Nothing else - no install id, no
// identifier of any kind, and no cookie is kept. The usage report is a
// separate, disclosed thing (see telemetry.hpp); this is not it, and the two
// share nothing.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_UPDATER_HPP
#define CASCADE_CORE_UPDATER_HPP

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "core/radio_message.hpp"

namespace cascade::core {

// One release's worth of "what changed", as the server published it.
struct ReleaseNote {
    std::string version;
    std::string date;
    std::vector<std::string> notes;
    bool critical = false;
};

// A SHORT MESSAGE FROM THE TEAM (0.99.79), shown whether or not there is an update.
//
// WHY. The website's "broadcast" - a few lines the owner writes when something is wrong
// or he is away - used to ride inside the release notes of an update, so an installed
// copy showed it only in the update banner, which is drawn only when a newer build
// exists. The owner's request (2026-10-14): "the broadcast system for the software should
// send the broadcast out even if there isn't an update; it should post to the user, then
// they click Seen and it doesn't show up again". From site 2.77.0 the answer carries the
// broadcasts as their own `messages` array, for a caller on 0.99.79 or newer, and this is
// one element of it.
struct TeamMessage {
    std::string id;                  // the server's id for this message; what "Seen" remembers
    std::string date;                // as published, informational only
    std::vector<std::string> lines;  // at least one
    bool important = false;          // the owner's "Important" tick: drawn in the alert colour
    // THE SAME TEXT IN OTHER LANGUAGES (site 2.134.0, `tr`): language code -> that language's lines, each list with at least one line. Absent from an answer of an older site
    // and from a broadcast nobody translated. The codes are the catalogues' own (core/i18n: "de", "pt-BR"); what a card shows is picked by teamMessageLines below. The id is the
    // one message's in every language, so Seen and the saved Seen list do not change.
    std::map<std::string, std::vector<std::string>> translations;
};

// What a parsed manifest may carry of team messages, so the parser and its tests share
// the numbers. A hostile or broken answer cannot make the window draw a wall of text or
// make the settings file grow without bound.
inline constexpr std::size_t kMaxTeamMessages = 10;          // the first ten are kept
inline constexpr std::size_t kMaxTeamMessageLines = 20;      // per message
inline constexpr std::size_t kMaxTeamMessageLineBytes = 1000;
inline constexpr std::size_t kMaxTeamMessageDateBytes = 32;
inline constexpr std::size_t kMaxTeamMessageIdBytes = 40;
inline constexpr std::size_t kMaxTeamMessageLanguages = 40;      // translations kept per message (the site sends 33)
inline constexpr std::size_t kMaxLanguageCodeBytes = 12;         // "pt-BR" is 5

// Is this a plausible language code of a translation (`tr`'s key)? ASCII letters and digits with at most one hyphen between them, 1 to kMaxLanguageCodeBytes bytes.
// The parser drops a key that is not, alone.
bool wellFormedLanguageCode(const std::string& code);

// WHAT A MESSAGE CARD SHOWS, in the one place both windows ask: the lines of the translation whose code is EXACTLY `language` (the catalogue in use,
// cascade::i18n::current()) when it has at least one line, otherwise the message's own `lines` (the text as the owner typed it). Never a mix of two languages in one card, never a
// guess between codes ("pt-BR" is not "pt-PT" and neither is "pt"). English ("en") and an empty code show `lines`: they are the English.
const std::vector<std::string>& teamMessageLines(const TeamMessage& m, const std::string& language);

// The answer to "is there a newer build".
struct UpdateInfo {
    bool newer = false;       // strictly newer than what is running
    bool critical = false;    // fixes something that made this build not work
    std::string version;      // the version offered
    std::string url;          // https link to its installer
    std::string sha256;       // what the download must hash to
    std::uint64_t sizeBytes = 0;
    std::vector<ReleaseNote> notes;  // newest first, only what this build has not seen
    // Messages from the team, newest first. Present whether or not `newer`: that is the
    // point of them (0.99.79).
    std::vector<TeamMessage> messages;
    // MESSAGES FOR ONE RADIO (0.99.110, core/radio_message.hpp): each names its radio only by a keyed hash, which the window matches against the radios this copy
    // has found. A key 0.99.109 and older never read.
    std::vector<RadioMessage> radioMessages;

    // THE KILL SWITCH (field-early-warning). The service can WITHDRAW a release: it stops offering
    // it, lists it here, and says when the version asking is one of them.
    //   withdrawn         the versions the service has withdrawn (well-formed ones only, at most
    //                     kMaxWithdrawn); a stale or mistaken answer therefore cannot talk this
    //                     copy into a version the service has pulled - the list is checked HERE as
    //                     well as at the service;
    //   offerWithdrawn    the version offered is on that list. `newer` is then false whatever the
    //                     service said: a withdrawn version is not offered, no banner, no download;
    //   runningWithdrawn  the version RUNNING is on that list (or the service said so):
    //                     the window shows a gentle notice recommending the person update.
    std::vector<std::string> withdrawn;
    bool offerWithdrawn = false;
    bool runningWithdrawn = false;

    // THE REMOTE FEATURE SWITCHES (0.99.118; the first-launch tour is the first). The member "off" names features the service has SWITCHED OFF; a feature is ON when the member is
    // absent or does not name it. It can only switch off. Ask featureSwitchedOff() rather than reading these two.
    //   off             the well-formed words of the member (a bad entry is dropped alone);
    //   offUnreadable   the member was there but was not a list, or was longer than kMaxFeatureWords: what it meant to switch off cannot be known, so every switchable feature is off.
    std::vector<std::string> off;
    bool offUnreadable = false;
};

// The most words the member "off" may carry, and the longest word: lower-case letters, digits and '-'.
inline constexpr std::size_t kMaxFeatureWords = 16;
inline constexpr std::size_t kMaxFeatureWordBytes = 24;

// True when this answer switches the feature `word` off (it names it, or its "off" member could not be read).
bool featureSwitchedOff(const UpdateInfo& info, std::string_view word);

// The most withdrawn versions an answer may list; a longer list is cut. The service lists the
// newest first, and a list longer than this is not one the service wrote.
inline constexpr std::size_t kMaxWithdrawn = 32;

// Orders two version strings: -1 older, 0 same, +1 newer.
//
// Dotted parts compare as NUMBERS. Comparing them as text is the classic way
// an update check tells everybody they are current for ever, because "0.9.0"
// sorts above "0.10.0".
//
// A pre-release suffix (0.56.0-nightly.20260819.abc1234) is OLDER than the
// release of the same number, per semver - otherwise a nightly would be
// offered as an upgrade to the stable that superseded it, permanently.
int compareVersions(const std::string& a, const std::string& b);

// Is this a version this product could actually have published?
//
// Accepts a dotted numeric core with an optional pre-release suffix, and
// nothing else: 0.58.0 and 0.57.0-nightly.20260819.b97092e both pass.
//
// THIS IS A SECURITY CHECK, not a tidiness one. The version names the
// installer that downloadUpdate writes into a temp directory, and that file is
// then handed to the shell, so an unvalidated version out of a manifest is a
// path traversal to an arbitrary executable. A structural parse is used rather
// than a list of banned characters, because ".." contains no banned character.
bool wellFormedVersion(const std::string& v);

// Is this a team message's id (0.99.79)? 1 to kMaxTeamMessageIdBytes characters, each a
// letter, a digit, '_' or '-', and nothing else - the server's ids are 8 random letters
// and digits.
//
// THE ID IS WRITTEN INTO config.json (the "Seen" list) AND SHOWN NOWHERE, so it is
// bounded rather than trusted: it is data from a service that is answered over the
// network, and a settings file must not take whatever that service sends. No path,
// quote or space can get in, and a message with an id that fails this is dropped whole.
bool wellFormedMessageId(const std::string& id);

// Parses the /api/update document. Pure, so the whole decision is testable
// without a network: a malformed or hostile answer must not be able to make
// the application download anything.
//
// REFUSES, rather than accepting with a warning:
//   - a url that is not https, or not on the expected host
//   - a sha256 that is not 64 hex characters
//   - a version that does not parse
// because each of those is the field that makes the download safe.
//
// The team messages (`messages`, 0.99.79) are the other kind of field: kept or dropped
// ONE ENTRY AT A TIME, bounded in number, lines and bytes, and never a reason to refuse
// the manifest. They are parsed whether or not the version offered is newer. (They ride the
// same answer, so a manifest refused for its download fields carries no messages either.)
//
// A VERSION PER PLATFORM (`versions`, 0.99.118). The top-level version, url, sha256 and size describe the WINDOWS installer, and are all that any copy up to
// 0.99.117 reads - so a Linux copy was told that a release with no Linux build was newer than what it ran. The answer may now carry
// "versions": {"windows": "0.99.118", "linux": "0.99.116"}. NOTHING NEW IS SENT: the copy compares its own platform's. `platform` is this build's unless a test
// says otherwise.
//   * No `versions`, or one that is not an object: exactly as before, on every platform.
//   * Windows: `versions` is not read at all - the top-level fields are the installer it would download.
//   * Elsewhere: the version offered is the platform's own. It has no installer in this answer, so url, sha256 and size are left empty; only the release notes up
//     to that version are kept (and `critical` comes from those). A `versions` with no well-formed entry for this platform offers NOTHING: it never falls back to
//     the Windows version.
enum class UpdatePlatform { Windows, Linux };
constexpr UpdatePlatform thisUpdatePlatform() {
#if defined(_WIN32)
    return UpdatePlatform::Windows;
#else
    return UpdatePlatform::Linux;   // the only other build there is
#endif
}
bool parseUpdateManifest(const std::string& json, const std::string& currentVersion,
                         UpdateInfo& out, std::string& error,
                         UpdatePlatform platform = thisUpdatePlatform());

// THE REQUEST, exactly as checkForUpdate sends it: `baseUrl` + "?v=" + the running version, and "&channel=beta" only on the beta channel. Nothing else rides in it - no language,
// no identifier (site 2.134.0 sends every language's text in the answer so the copy can pick its own, and so never has to say which it uses). Pure, so a test can pin it.
std::string updateRequestUrl(const std::string& baseUrl, const std::string& currentVersion, const std::string& channel);

// Asks the server. Blocking, so call it off the UI thread; every failure is
// reported through `error` and never thrown.
//
// `baseUrl` is the endpoint ("https://foxsdr.com/api/update"), `channel` is
// empty for stable or "nightly".
bool checkForUpdate(const std::string& baseUrl, const std::string& currentVersion,
                    const std::string& channel, UpdateInfo& out, std::string& error);

// The channel parameter for the update-channel setting (AppConfig::updateChannel,
// 0.99.88): "beta" for "beta", and "" - the stable answer every copy has always
// asked for - for anything else. Pure.
std::string updateChannelParam(const std::string& setting);

// Where the check goes. Overridable with FOXSDR_UPDATE_URL so a test can point
// at a local stub - IN A TEST OR BOUNDED RUN ONLY: a product run (one with no --frames and no
// --seconds, after lockFakePackageSeams()) always gets the built-in address (security review R1,
// finding F4, 0.99.114).
std::string updateEndpoint();

// THE TEST SEAM (0.99.79). FOXSDR_FAKE_UPDATE_MANIFEST=<path to a file> makes
// checkForUpdate read that file instead of asking the network - no URL is built and
// PluginRepo::fetchText is not called - and parse it with parseUpdateManifest. It writes
// one log line that says so ("update: FOXSDR_FAKE_UPDATE_MANIFEST set - canned answer,
// foxsdr.com was not asked"), never the path or what was in the file. A file that cannot
// be read is an ordinary failed check ("the canned update manifest could not be read").
// It exists so a --frames run can show the whole team-message path: fetchText refuses
// anything that is not https, so a stub on a loopback port cannot stand in for foxsdr.com.
//
// A TEST SEAM, CLOSED IN A PRODUCT RUN (security review R1, finding F4, 0.99.114): it was once
// called safe as an environment hook, and it is not - a canned answer can put a banner and an
// installer URL in front of the user. After lockFakePackageSeams() (a run with no --frames and
// no --seconds) updateManifestFakeSet() is false whatever the environment says. The answer still
// goes through parseUpdateManifest, and it sends nothing.
//
// True when it is set and not empty; read from the environment on each call.
bool updateManifestFakeSet();

// wire-c (row S6): TESTS ONLY - the keys the manifest signature is checked against instead of the owner's (none, nullptr = the owner's again; an empty vector
// would mean "no key", i.e. signatures not enforced). The program never calls it.
void setManifestTrustedKeysForTest(const std::vector<std::array<std::uint8_t, 32>>* keys);

// Downloads the installer named by `info`, verifies its sha256, and leaves it
// in a temp directory. Returns the path through `outPath`.
//
// The digest is checked BEFORE the file is given its final name, so a partial
// or substituted download is never a runnable .exe on the user's disk - the
// same order the plugin installer uses.
//
// PROGRESS AND CANCEL are the caller's atomics, borrowed for the duration and
// both optional. The transfer stores 0..1 into `progress` as the bytes arrive
// (it stays at 0 when the server declares no Content-Length, because progress
// that lies is worse than progress that waits), and polls `cancel` before it
// connects and again between chunks, so a quit does not have to wait out the
// download. `progress` is reset to 0 on entry: a second attempt must not start
// its bar wherever the failed first one stopped.
//
// WHY THEY ARE NOT PluginRepo's. The plugin browser's bar and this one are
// different transfers that can be in flight at the same time, and PluginRepo's
// own progress_/cancel_ belong to whatever install() or fetchIndex() is doing;
// sharing them would have this bar show that transfer's percentage and a
// plugin cancel abort the app update. The caller therefore owns a pair.
bool downloadUpdate(const UpdateInfo& info, std::string& outPath, std::string& error,
                    std::atomic<float>* progress = nullptr,
                    std::atomic<bool>* cancel = nullptr);

// THE VERIFIED INSTALLER MUST BE THE ONE THAT RUNS (security review R1, finding F1, 0.99.114).
// downloadUpdate hashes the file and renames it into a per-user temp folder under a name anyone can predict; the user then reads the banner for as long as they like
// before pressing "Install now and restart", and ShellExecute starts whatever is at that path THEN. A process on the same account could replace the file in
// between and borrow the elevation prompt the user expects. So the two launchers (gui/app_window.cpp launchInstaller, slint/host_duties.cpp shellOpenInstaller) call
// holdVerifiedInstaller immediately before ShellExecute and keep the InstallerHold alive across that call:
//   * downloadUpdate records (path, sha256) of each installer it has verified (recordVerifiedInstaller, in memory only);
//   * holdVerifiedInstaller refuses a path this process did not verify, opens the file with READ-ONLY SHARING (nobody else can write, delete or rename it while the hold
//     lives; reading and executing it stay allowed), refuses a link or other reparse point, re-hashes the bytes through that same handle and refuses a file whose
//     digest is not the recorded one - so there is no gap between the check and the handle that stays open - and does the same for the file's PARENT folder (a junction
//     there is refused; the real folder is held open without delete sharing, so it cannot be moved aside and replaced by a junction while the installer starts);
//   * the caller starts the installer, then lets the hold go.
// A refusal is the same "could not start the installer" the launchers already report, so the user sees no new wording; the reason goes to the diagnostic log (no path,
// no content). On non-Windows builds the hold is the digest check alone.
//
// NARROWED, NOT CLOSED. What the hold cannot do: a junction ABOVE the installer's folder (the temp folder itself) is not looked at, and once ShellExecute has started the
// installer, the installer opens its own setup file again by path and unpacks a second program of its own - the hold ends when ShellExecute returns.
void recordVerifiedInstaller(const std::string& path, const std::string& sha256);

class InstallerHold {
public:
    InstallerHold() = default;
    ~InstallerHold() { release(); }
    InstallerHold(InstallerHold&& other) noexcept : handle_(other.handle_), parent_(other.parent_), held_(other.held_) { other.handle_ = nullptr; other.parent_ = nullptr; other.held_ = false; }
    InstallerHold& operator=(InstallerHold&& other) noexcept {
        if (this != &other) {
            release();
            handle_ = other.handle_;
            parent_ = other.parent_;
            held_ = other.held_;
            other.handle_ = nullptr;
            other.parent_ = nullptr;
            other.held_ = false;
        }
        return *this;
    }
    InstallerHold(const InstallerHold&) = delete;
    InstallerHold& operator=(const InstallerHold&) = delete;

    bool held() const { return held_; }
    void release();

private:
    friend bool holdVerifiedInstaller(const std::string& path, InstallerHold& hold, std::string& error);
    void* handle_ = nullptr;   // the Windows file HANDLE; null elsewhere
    void* parent_ = nullptr;   // the Windows HANDLE of the installer's folder, held without delete sharing; null elsewhere
    bool held_ = false;
};

// False (and `hold` empty, `error` a short fixed sentence) when `path` was not verified by this process, cannot be opened, is a link, is over the installer size cap, or
// no longer hashes to the digest downloadUpdate verified.
bool holdVerifiedInstaller(const std::string& path, InstallerHold& hold, std::string& error);

// What one update check came back with - the whole of it, BY VALUE, so the
// worker that produced it writes nothing that anybody else owns.
struct UpdateCheckOutcome {
    bool ok = false;
    UpdateInfo info;
    std::string error;
};

// The once-per-launch update check, run off the GUI thread, AND ABANDONABLE.
//
// WHY IT IS A TYPE. The check is a blocking GET with no cancel that can reach
// it: httpsGet polls a flag only between chunks, and a check stalled inside
// WinHttpConnect / SendRequest / ReceiveResponse sits there until WinHTTP's own
// timeouts (10/10/20/30 s, per redirect hop) give up. It used to live in a
// std::async future that was a member of AppWindow, and such a future's
// destructor BLOCKS until the worker returns - so quitting while foxsdr.com
// was slow held ~AppWindow, window gone and process still running, for as long
// as those timeouts took (bug hunt 2026-09-24, updater-installer-1).
//
// WHAT MAKES ABANDONING SAFE is that the work returns its outcome by value and
// captures nothing it does not own: no `this`, no member slot to write into
// after the owner has gone. reap() waits a short grace (a check that is
// finished, or nearly, is taken right there) and otherwise hands the future to
// a detached drainer, which takes the result and throws it away. The check
// touches no static state after its network call returns, so a drainer still
// running at process exit is simply ended with the process.
//
// A TEMPLATE SINCE 0.99.53, because the Microsoft Store check and its install
// request (core/store_update.hpp) are the same problem with a different
// outcome type: a blocking call nothing can cancel, whose owner must be able
// to quit without waiting for it. One implementation and one pair of named
// waits (tests/test_shutdown_budget.cpp finds them here by name), rather than
// a second copy that could drift from this one.
template <typename Outcome>
class AbandonableTask {
public:
    using Work = std::function<Outcome()>;

    // How long reap() - and so the destructor - waits before abandoning.
    static constexpr std::chrono::milliseconds kQuitGrace{250};
    // poll()'s ready-check: zero by construction, named so it is not a bare
    // literal duration (tests/test_shutdown_budget.cpp scans for those).
    static constexpr std::chrono::milliseconds kNoWait{0};

    AbandonableTask() = default;
    // A member future of std::async blocks in its destructor, so the
    // destructor reaps first: the future is either taken or handed to a
    // drainer by the time the member itself is destroyed.
    ~AbandonableTask() { (void)reap(); }
    AbandonableTask(const AbandonableTask&) = delete;
    AbandonableTask& operator=(const AbandonableTask&) = delete;

    // Starts `work` on its own thread. Ignored while a task is in flight.
    void start(Work work) {
        if (future_.valid() || !work) { return; }
        future_ = std::async(std::launch::async, std::move(work));
    }

    // True from start() until poll() has handed the outcome over, or reap()
    // has let it go.
    bool running() const { return future_.valid(); }

    // True ONCE, when the work has finished: `out` then holds its outcome.
    // Never blocks.
    bool poll(Outcome& out) {
        if (!future_.valid()) { return false; }
        if (future_.wait_for(kNoWait) != std::future_status::ready) { return false; }
        out = future_.get();
        return true;
    }

    // Waits up to `grace` for the work; if it is still running, abandons it to
    // a detached drainer. Returns true when the work had finished (or nothing
    // was running), false when it was abandoned. Either way running() is false
    // afterwards and nothing this object owns is waited on again.
    bool reap(std::chrono::milliseconds grace = kQuitGrace) {
        if (!future_.valid()) { return true; }
        if (future_.wait_for(grace) == std::future_status::ready) {
            (void)future_.get();
            return true;
        }
        // Still inside the blocking call. The drainer owns the future now, so
        // its blocking destructor runs on a thread nobody is waiting for; the
        // outcome it takes is discarded, because nobody is left to show it to.
        // An exception out of a detached thread is std::terminate, so the
        // drainer swallows one: there is no caller left for it to reach.
        std::thread([f = std::move(future_)]() mutable {
            try {
                (void)f.get();
            } catch (...) {
            }
        }).detach();
        return false;
    }

private:
    std::future<Outcome> future_;
};

using UpdateCheckTask = AbandonableTask<UpdateCheckOutcome>;

}  // namespace cascade::core

#endif  // CASCADE_CORE_UPDATER_HPP
