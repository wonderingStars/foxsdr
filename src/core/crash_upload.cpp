// See crash_upload.hpp for the four rules that outrank this feature, what is
// sent, and what is never sent under any setting.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/crash_upload.hpp"
#include "core/consent_file.hpp"

#include "core/diag_log.hpp"
#include "core/event_trail.hpp"
#include "core/foreign_modules.hpp"
#include "core/frame_timing.hpp"
#include "core/issue_report.hpp"
#include "core/plugin_reload_phases.hpp"
#include "core/plugin_fault.hpp"
#include "core/sentinel.hpp"
#include "core/stall_context.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#include <windows.h>

#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#else
// The TLS client for this platform - the same header, set up the same way,
// as plugin_repo.cpp's catalogue client: cpp-httplib is already vendored for
// the web server and OpenSSL is already linked here (see CMakeLists.txt), so
// this transport adds no new third-party dependency.
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif
#include <httplib.h>
#endif

namespace fs = std::filesystem;

namespace cascade::core {

namespace {

// Bounds on everything read off disk. A report is written by this application,
// but by the time it is read back it is a FILE on a machine we do not control,
// so every list it can grow is capped before it can become a request body.
constexpr std::size_t kMaxReportBytes = 1024 * 1024;
constexpr std::size_t kMaxThreads = 32;
constexpr std::size_t kMaxFramesPerThread = 64;
constexpr std::size_t kMaxLogLines = 256;
// The 0.88.0 RTL-SDR field report carried a tail too short to show the rate
// change 45 s before the fault, let alone the driver's minute of complaints
// before that. Now that driver and vendor lines are recorded too, no rung of
// the trimming ladder that carries a log may carry fewer than this, and the
// ring the writers copy from must hold at least this many.
constexpr std::size_t kMinUsefulLogLines = 80;
static_assert(kMaxLogLines >= kMinUsefulLogLines, "the full payload must carry the useful tail");
static_assert(DiagLog::kRingLines >= static_cast<int>(kMinUsefulLogLines),
              "the ring must hold the tail the report is meant to carry");
constexpr std::size_t kMaxPlugins = 32;
constexpr std::size_t kMaxModules = 256;
// A report nobody could send in a fortnight is not going to become sendable.
// Without this, a permanently 429ing server would keep one file on the retry
// list for ever - the failure rule 4 exists to prevent.
constexpr std::uint64_t kMaxReportAgeSeconds = 14ull * 24ull * 60ull * 60ull;

std::string trimSpace(const std::string& s) {
    std::size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) { ++a; }
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) { --b; }
    return s.substr(a, b - a);
}

std::vector<std::string> splitLines(const std::string& text) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t nl = text.find('\n', at);
        if (nl == std::string::npos) {
            if (at < text.size()) { out.push_back(text.substr(at)); }
            break;
        }
        out.push_back(text.substr(at, nl - at));
        at = nl + 1;
    }
    for (std::string& s : out) {
        if (!s.empty() && s.back() == '\r') { s.pop_back(); }
    }
    return out;
}

std::uint64_t parseHex(const std::string& s) {
    return static_cast<std::uint64_t>(std::strtoull(s.c_str(), nullptr, 16));
}

// "cascade.exe+0x1A2B" -> ("cascade.exe", 0x1A2B); "0x00007FFA..." -> a raw
// address. False when the text is neither, which is how a line truncated by a
// handler that died mid-write is dropped rather than turned into a frame at
// offset zero inside a module named by half a word.
bool parseAddressText(const std::string& text, std::string& module, std::uint64_t& offset,
                      std::uint64_t& raw) {
    module.clear();
    offset = 0;
    raw = 0;
    const std::string t = trimSpace(text);
    if (t.empty()) { return false; }
    const std::size_t plus = t.find("+0x");
    if (plus != std::string::npos && plus > 0) {
        module = t.substr(0, plus);
        offset = parseHex(t.substr(plus + 3));
        return true;
    }
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        raw = parseHex(t.substr(2));
        return true;
    }
    return false;
}

// "  name base=0x.. size=0x.. pdb=x.pdb build=ABCD". Only the name and the
// build id are wanted: the base and size describe a process that no longer
// exists.
void parseModuleLine(const std::string& line, std::string& name, std::string& buildId) {
    name.clear();
    buildId.clear();
    const std::string t = trimSpace(line);
    const std::size_t sp = t.find(' ');
    if (sp == std::string::npos || sp == 0) { return; }
    name = t.substr(0, sp);
    const std::size_t at = t.find(" build=");
    if (at == std::string::npos) { return; }
    std::string b = trimSpace(t.substr(at + 7));
    const std::size_t end = b.find(' ');
    if (end != std::string::npos) { b = b.substr(0, end); }
    // "(none)" is the writer's way of saying "this module carries no CodeView
    // record". It is not a build id and must never travel as one - a reader
    // would go looking for symbols filed under "(none)".
    if (b == "(none)") { b.clear(); }
    buildId = b;
}

// "--- thread 100 (gui, stalled) ---" and "--- stack (thread 24180) ---" both
// name their thread the same way.
std::uint64_t parseThreadId(const std::string& marker) {
    std::size_t at = marker.find("thread ");
    if (at == std::string::npos) { return 0; }
    at += 7;
    std::uint64_t v = 0;
    while (at < marker.size() && std::isdigit(static_cast<unsigned char>(marker[at])) != 0) {
        v = v * 10u + static_cast<std::uint64_t>(marker[at] - '0');
        ++at;
    }
    return v;
}

// A plugin's display name reduced to something comparable with a module file
// name, so "ADS-B 1.1.0" can find "adsb.dll" in the module table. Best effort
// ON PURPOSE: when it does not match, the plugin's build id is sent empty
// rather than guessed. Every FRAME carries its own build id regardless, and
// that is the one a reader actually resolves against.
std::string comparableName(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    return out;
}

// The plugin a report names (6.28), reduced to what an id or a version is made of: lower-case letters, digits, '-', '_' and '.' for an id;
// those plus upper-case letters and '+' for a version. `none`, anything longer than `maxLen`, and anything with another character is the
// empty string - this is the one place the field becomes bytes that leave the machine, and a corrupt report must not choose its content.
std::string cleanBlamedField(const std::string& value, std::size_t maxLen, bool version) {
    const std::string v = trimSpace(value);
    if (v.empty() || v == "none" || v.size() > maxLen) { return std::string(); }
    for (const char c : v) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                        (version && ((c >= 'A' && c <= 'Z') || c == '+'));
        if (!ok) { return std::string(); }
    }
    return v;
}

// A number the freeze header wrote: digits only, at most nine of them, else empty. This is where a figure becomes bytes that leave the machine.
std::string cleanDigits(const std::string& value) {
    const std::string v = trimSpace(value);
    if (v.empty() || v.size() > 9) { return std::string(); }
    for (const char c : v) {
        if (c < '0' || c > '9') { return std::string(); }
    }
    return v;
}

// One word of a closed list, else empty.
std::string cleanWord(const std::string& value, bool (*isMember)(const char*)) {
    const std::string v = trimSpace(value);
    return (!v.empty() && isMember(v.c_str())) ? v : std::string();
}
bool isWatchdogWord(const char* w) {
    for (const char* k : {"window", "control", "shutdown", "worker", "plugin-call"}) { if (std::strcmp(w, k) == 0) { return true; } }
    return false;
}
bool isRoleWord(const char* w) { stall::Role r; return stall::roleFromWord(w, r); }
bool isPassPhaseWord(const char* w) { stall::PassPhase p; return std::strcmp(w, "none") != 0 && stall::passPhaseFromWord(w, p); }
bool isEntryWord(const char* w) {
    for (std::size_t i = 0; i < fault::kEntryCount; ++i) {
        if (std::strcmp(w, fault::entryWord(static_cast<fault::Entry>(i))) == 0) { return true; }
    }
    return false;
}

// The lock the stalled thread waited for as one string, "<lock>|<holder role>|<site>|<held ms>", or empty - every part validated against its list.
std::string composeLockWait(const std::string& lock, const std::string& holder, const std::string& site, const std::string& heldMs) {
    const std::string l = cleanWord(lock, &stall::isLockName);
    const std::string h = cleanWord(holder, &isRoleWord);
    const std::string s = cleanWord(site, &stall::isLockSite);
    const std::string m = cleanDigits(heldMs);
    if (l.empty() || h.empty() || s.empty() || m.empty()) { return std::string(); }
    return l + "|" + h + "|" + s + "|" + m;
}

// The composed string again, split and re-validated (the payload builder's own look; the member may have been set by a hand or a test).
std::string cleanLockWait(const std::string& s) {
    std::string parts[4];
    std::size_t at = 0;
    for (int i = 0; i < 4; ++i) {
        const std::size_t bar = s.find('|', at);
        if (i < 3 && bar == std::string::npos) { return std::string(); }
        parts[i] = s.substr(at, bar == std::string::npos ? std::string::npos : bar - at);
        at = bar == std::string::npos ? s.size() : bar + 1;
    }
    return composeLockWait(parts[0], parts[1], parts[2], parts[3]);
}

// "in-call:create" / "lock-holder:create" (the how and the entry), else empty.
std::string composeBlameHow(const std::string& how, const std::string& entry) {
    const std::string h = trimSpace(how);
    const std::string e = trimSpace(entry);
    if (h != "in-call" && h != "lock-holder") { return std::string(); }
    if (e.empty() || !isEntryWord(e.c_str())) { return h; }
    return h + ":" + e;
}

std::string moduleStem(const std::string& fileName) {
    const std::size_t dot = fileName.find_last_of('.');
    return (dot == std::string::npos) ? fileName : fileName.substr(0, dot);
}

std::string epochStamp(std::uint64_t epoch) {
    const std::time_t t = static_cast<std::time_t>(epoch);
    std::tm tmv{};
#if defined(_WIN32)
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    char buf[40] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02dZ", tmv.tm_year + 1900,
                  tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    return std::string(buf);
}

}  // namespace

// ---------------------------------------------------------------------------
// Parsing a report back off disk
// ---------------------------------------------------------------------------
bool parseReportText(const std::string& text, ParsedReport& out) {
    out = ParsedReport();
    if (text.empty()) { return false; }

    const std::vector<std::string> lines = splitLines(text);
    enum class Section { Header, Context, Process, Modules, Stack, Log, Outcome, Ignore };
    Section section = Section::Header;
    std::string addressText;
    std::string frameScopeText;
    std::string reloadPhaseText;
    std::string blamedEntryText, blamedHowText, lockNameText, lockHolderText, lockSiteText, lockHeldText;
    bool sawKind = false;

    for (const std::string& raw : lines) {
        if (raw.rfind("--- ", 0) == 0) {
            if (raw.rfind("--- context ---", 0) == 0) {
                section = Section::Context;
            } else if (raw.rfind("--- process ---", 0) == 0) {
                section = Section::Process;
            } else if (raw.rfind("--- modules ---", 0) == 0) {
                section = Section::Modules;
            } else if (raw.rfind("--- log", 0) == 0) {
                section = Section::Log;
            } else if (raw.rfind("--- outcome ---", 0) == 0) {
                section = Section::Outcome;
            } else if (raw.find("thread") != std::string::npos) {
                if (out.threads.size() < kMaxThreads) {
                    ReportThread t;
                    t.id = parseThreadId(raw);
                    out.threads.push_back(t);
                    section = Section::Stack;
                } else {
                    // At the cap. Ignore the section rather than appending its
                    // frames to the previous thread, which would fabricate a
                    // stack that never existed.
                    section = Section::Ignore;
                }
            } else {
                section = Section::Ignore;
            }
            continue;
        }

        if (section == Section::Header || section == Section::Context ||
            section == Section::Process || section == Section::Outcome) {
            const std::size_t colon = raw.find(':');
            if (colon == std::string::npos) { continue; }
            const std::string k = trimSpace(raw.substr(0, colon));
            const std::string v = trimSpace(raw.substr(colon + 1));
            if (section == Section::Outcome) {
                // THE STALL ENDED (freeze diagnosis section 7): how long it lasted, appended by the watchdog to the file it wrote.
                if (k == "recovered-after-ms") {
                    const std::string d = cleanDigits(v);
                    if (!d.empty()) { out.recoveredAfterMs = std::strtoll(d.c_str(), nullptr, 10); }
                }
                continue;
            }
            if (section == Section::Process) {
                if (k == "uptime-sec") {
                    out.uptimeSec = static_cast<std::uint64_t>(std::strtoull(v.c_str(), nullptr, 10));
                } else if (k == "fault-thread-own") {
                    out.faultThreadOwn = v;
                } else if (k == "blamed-plugin") {
                    out.blamedPlugin = cleanBlamedField(v, 40, false);
                } else if (k == "blamed-plugin-version") {
                    out.blamedPluginVersion = cleanBlamedField(v, 24, true);
                } else if (k == "blamed-plugin-origin") {
                    out.blamedPluginOrigin = (v == "official" || v == "site" || v == "unrecorded") ? v : std::string();
                } else if (k == "trail") {
                    // The breadcrumb trail (field-early-warning): kept only as the entries
                    // that are members of core/event_trail.hpp's closed tables, the newest
                    // thirty - the same rule as frame-scope and reload-phase, because this
                    // line is read back off a file on disk too. `none` leaves nothing.
                    out.trail = trail::sanitise(v);
                }
                continue;
            }
            if (section == Section::Header) {
                if (k == "kind") {
                    out.kind = v;
                    sawKind = true;
                } else if (k == "signature") {
                    out.signature = v;
                } else if (k == "address") {
                    addressText = v;
                } else if (k == "reason") {
                    // Carried since 0.66.0: the reason is what tells the
                    // dashboard an ABSORBED vendor fault (the guard filed
                    // this report and the process continued) from a process
                    // death at the same address. Dropping it made the two
                    // identical rows, and a survived teardown fault reopened
                    // a fixed signature because nobody could tell.
                    out.reason = v;
                } else if (k == "code") {
                    // The exception code, e.g. 0xC0000005, verbatim.
                    out.code = v;
                } else if (k == "blamed-plugin") {
                    // A freeze report that is about a call into a plugin (6.28): the plugin's public id.
                    out.blamedPlugin = cleanBlamedField(v, 40, false);
                } else if (k == "blamed-plugin-version") {
                    out.blamedPluginVersion = cleanBlamedField(v, 24, true);
                } else if (k == "blamed-plugin-entry") {
                    blamedEntryText = v;
                } else if (k == "blamed-plugin-how") {
                    blamedHowText = v;
                } else if (k == "watchdog") {
                    out.watchdog = cleanWord(v, &isWatchdogWord);
                } else if (k == "thread-role") {
                    out.threadRole = cleanWord(v, &isRoleWord);
                } else if (k == "pass-phase") {
                    out.passPhase = cleanWord(v, &isPassPhaseWord);
                } else if (k == "stalled-ms") {
                    out.stalledMs = cleanDigits(v);
                } else if (k == "threshold-ms") {
                    out.thresholdMs = cleanDigits(v);
                } else if (k == "outcome") {
                    out.outcomePending = (v == "pending");
                } else if (k == "waiting-lock") {
                    lockNameText = v;
                } else if (k == "lock-holder-role") {
                    lockHolderText = v;
                } else if (k == "lock-site") {
                    lockSiteText = v;
                } else if (k == "lock-held-ms") {
                    lockHeldText = v;
                } else if (k == "frame-scope") {
                    // A freeze report's own line (0.99.64). Kept aside until the
                    // kind is known - see below, where it becomes the reason.
                    frameScopeText = v;
                } else if (k == "reload-phase") {
                    // A freeze report's own line (0.99.84). Kept aside until the
                    // kind is known - see below, where it is validated against
                    // the closed list of reload step names.
                    reloadPhaseText = v;
                }
                // thread, thread-phase, thread-wait and threads are deliberately
                // not carried: the rest is either in the stack or meaningless
                // outside the dead process. (stalled-ms and threshold-ms are carried
                // since the freeze diagnosis: how long, against which budget.)
                continue;
            }
            if (k == "version") {
                out.version = v;
            } else if (k == "commit") {
                out.commit = v;
            } else if (k == "os") {
                out.os = v;
            } else if (k == "arch") {
                out.arch = v;
            } else if (k == "mode") {
                out.mode = v;
            } else if (k == "source") {
                out.source = v;
            } else if (k == "sample-rate") {
                out.sampleRateHz = std::strtod(v.c_str(), nullptr);
            } else if (k == "device-open") {
                out.deviceOpen = (v == "yes");
            } else if (k == "sdr-model") {
                out.sdrModel = (v == "(none)") ? std::string() : v;
            } else if (k == "foreign-modules") {
                // File names only (0.99.69): re-rendered from the names that are plain file
                // names, so a hand-edited or damaged line cannot carry anything else out, and
                // empty for every value that is not a list (`(not recorded)` and the rest).
                out.foreignModules = normaliseForeignField(v);
            } else if (k == "update-channel") {
                // The Updates setting (field-early-warning): exactly `stable` or `beta`, else
                // nothing - `(not recorded)`, a hand-written value, anything else.
                out.updateChannel = (v == "stable" || v == "beta") ? v : std::string();
            } else if (k == "plugin") {
                if (v != "(none)" && !v.empty() && out.plugins.size() < kMaxPlugins) {
                    out.plugins.push_back(v);
                }
            }
            continue;
        }

        if (section == Section::Modules) {
            std::string n, b;
            parseModuleLine(raw, n, b);
            if (!n.empty() && out.modules.size() < kMaxModules) {
                out.modules.emplace_back(n, b);
            }
            continue;
        }

        if (section == Section::Stack) {
            if (out.threads.empty()) { continue; }
            ReportThread& t = out.threads.back();
            if (t.frames.size() >= kMaxFramesPerThread) { continue; }
            ReportFrame f;
            if (!parseAddressText(raw, f.module, f.offset, f.rawAddress)) { continue; }
            t.frames.push_back(f);
            continue;
        }

        if (section == Section::Log) {
            if (out.log.size() < kMaxLogLines) { out.log.push_back(raw); }
            continue;
        }
    }

    // The writers end every file with a newline, which splitLines does not turn
    // into a trailing entry - but a report truncated mid-line can still leave
    // an empty tail, and an empty log line is not a log line.
    while (!out.log.empty() && trimSpace(out.log.back()).empty()) { out.log.pop_back(); }

    if (!sawKind) { return false; }
    // An unknown kind is refused rather than forwarded: the receiving end
    // accepts two, and inventing a third here would produce a 400 on every
    // send for ever.
    //
    // "stall" IS PARSED AND THEN KEPT LOCAL, which is not the same thing as
    // unreadable. A presentation stall (core/hang_watchdog.cpp: the display
    // driver was waiting for a display, not this application for itself) is a
    // perfectly well-formed report that simply is not ours to send, and the
    // sweep below marks it as such with an accurate note. Letting it fall
    // through this line would file it as "not a readable report", which is
    // false and would send whoever read the sidecar looking for a corruption
    // bug that is not there.
    // "issue" (0.99.100, core/issue_report.hpp) is the third kind the receiving end
    // accepts: a fault the program met and carried on from, with a reason and a log and
    // no stack. Sent like a crash, listed there as a fault the application survived.
    if (out.kind != "crash" && out.kind != "hang" && out.kind != "stall" && out.kind != "issue") {
        return false;
    }

    // The words that need two lines to say: which lock the stalled thread waited for and who held it; which plugin call, through which entry.
    out.lockWait = composeLockWait(lockNameText, lockHolderText, lockSiteText, lockHeldText);
    if (out.recoveredAfterMs >= 0) { out.outcomePending = false; }   // the stall ended and said so: not pending any more
    out.blamedPluginHow = composeBlameHow(blamedHowText, blamedEntryText);
    if (out.blamedPlugin.empty()) { out.blamedPluginHow.clear(); }
    // A CONTROL THREAD'S FREEZE SAYS WHERE THE PASS WAS, in one sentence of its own, with the lock if it waited for one (freeze diagnosis section 7).
    if (out.kind == "hang" && out.reason.empty() && out.watchdog == "control" && !out.passPhase.empty()) {
        out.reason = std::string(kFreezeControlReasonPrefix) + out.passPhase;
    }
    // A FREEZE'S REASON IS WHERE THE FRAME WAS (0.99.64). A freeze report has no
    // `reason:` line; it has `frame-scope:`, the part of the frame the window's
    // thread was stalled in. That goes up in the field the receiving end already
    // has for "what went wrong, in words", as one fixed sentence ending in a name
    // from the frame timer's closed list - and ONLY such a name: a line that says
    // anything else (a report edited by hand, a later build's scope this one does
    // not know) is dropped, never forwarded, so this field cannot be made to
    // carry text from the machine.
    if (out.kind == "hang" && out.reason.empty() && !frameScopeText.empty()) {
        FrameScope scope = FrameScope::Other;
        if (frameScopeFromName(frameScopeText.c_str(), scope)) {
            out.reason = std::string(kFreezeReasonPrefix) + frameScopeName(scope);
        }
    }
    // THE RELOAD STEP, BY THE SAME RULE (0.99.84): a freeze report's
    // `reload-phase:` word is carried only when it is one of the reload's own
    // step names (core/plugin_reload_phases.hpp) - `none`, a crash report's
    // stray line, and anything a hand or a later build wrote are all dropped,
    // never forwarded.
    if (out.kind == "hang" && isPluginReloadPhaseName(reloadPhaseText.c_str())) {
        out.reloadPhase = reloadPhaseText;
    }

    auto lookup = [&out](const std::string& name) -> std::string {
        for (const auto& kv : out.modules) {
            if (kv.first == name) { return kv.second; }
        }
        return std::string();
    };
    for (ReportThread& t : out.threads) {
        for (ReportFrame& f : t.frames) {
            if (!f.module.empty()) { f.buildId = lookup(f.module); }
        }
    }

    // A crash report names the faulting address in its header. A freeze report
    // does not: its `module`/`offset` are the TOP FRAME OF THE FIRST THREAD
    // captured, which is the stalled one. Since 0.99.62 that is no longer what
    // the freeze's SIGNATURE is built from (that is the first frame of the main
    // executable on the stalled thread - core/diag_report.hpp, freezeSignature),
    // and this function does not recompute a signature: the one on the file's own
    // `signature:` line is carried as it was written, which is also what keeps a
    // report written by an older build uploadable unchanged.
    if (!addressText.empty()) {
        std::string m;
        std::uint64_t off = 0;
        std::uint64_t rawAddr = 0;
        if (parseAddressText(addressText, m, off, rawAddr)) {
            out.module = m;
            out.offset = off;
        }
    }
    if (out.module.empty() && !out.threads.empty() && !out.threads.front().frames.empty()) {
        const ReportFrame& f = out.threads.front().frames.front();
        out.module = f.module;
        out.offset = f.offset;
    }
    out.buildId = lookup(out.module);
    return true;
}

// ---------------------------------------------------------------------------
// The wire payload
// ---------------------------------------------------------------------------
namespace {

nlohmann::json buildPayload(const ParsedReport& r, const std::string& installId,
                            std::size_t maxLog, std::size_t maxThreads,
                            std::size_t maxFrames) {
    nlohmann::json j;
    // THE IDENTIFYING HALF IS NEVER TRIMMED. Everything below is what makes a
    // report groupable and symbolisable; a payload that dropped one of these
    // to fit would be a row in a table nobody can act on.
    j["schema"] = 1;
    j["kind"] = r.kind;
    j["version"] = r.version;
    j["commit"] = r.commit;
    j["buildId"] = r.buildId;
    j["module"] = r.module;
    j["offset"] = r.offset;
    j["signature"] = r.signature;
    j["os"] = r.os;
    j["arch"] = r.arch;
    // Verbatim from the report file; empty for a hang report, whose writer
    // has no such lines. Always present rather than omitted-when-empty — the
    // inventory below is exact both ways, and an optional key would let a
    // future writer stop sending them without any test noticing.
    j["reason"] = r.reason;
    j["code"] = r.code;
    // Empty when usage reporting is off, because then it does not exist. A
    // crash report must not be the thing that mints an identifier the user
    // switched off. See crash_upload.hpp.
    j["installId"] = installId;

    nlohmann::json plugins = nlohmann::json::array();
    for (const std::string& p : r.plugins) {
        const std::size_t sp = p.find_last_of(' ');
        const std::string name = (sp == std::string::npos) ? p : p.substr(0, sp);
        const std::string version = (sp == std::string::npos) ? std::string() : p.substr(sp + 1);
        std::string buildId;
        const std::string want = comparableName(name);
        for (const auto& kv : r.modules) {
            if (!want.empty() && comparableName(moduleStem(kv.first)) == want) {
                buildId = kv.second;
                break;
            }
        }
        nlohmann::json e;
        e["name"] = name;
        e["version"] = version;
        e["buildId"] = buildId;
        plugins.push_back(std::move(e));
    }
    j["plugins"] = std::move(plugins);

    nlohmann::json ctx = nlohmann::json::object();
    // Deliberately NOT a tuned frequency, a bookmark or a centre frequency:
    // what somebody listens to is the most sensitive thing this application
    // knows. tests/test_crash_upload.cpp asserts their absence from the bytes
    // that actually leave the machine.
    ctx["mode"] = r.mode;
    ctx["source"] = r.source;
    ctx["sampleRate"] = r.sampleRateHz;
    ctx["deviceOpen"] = r.deviceOpen;
    ctx["sdrModel"] = r.sdrModel;
    // The FILE NAMES of the other software's DLLs that were loaded into the process
    // (0.99.69): never a folder, never a version. Always present, empty when the report
    // says nothing about it. Re-validated here as well as where it was parsed, because
    // this is the one place it becomes bytes that leave the machine.
    ctx["foreignModules"] = normaliseForeignField(r.foreignModules);
    // Seconds from process start to the fault; 0 means the report predates
    // the process block. Whether the faulting thread was one of ours, as the
    // three-way answer the writer gave: "true", "false", or "" for a freeze
    // report or a stack that could not be walked. A boolean would have had
    // to invent an answer for the last two.
    ctx["uptimeSec"] = r.uptimeSec;
    ctx["faultThreadOwn"] = (r.faultThreadOwn == "yes")  ? "true"
                            : (r.faultThreadOwn == "no") ? "false"
                                                         : "";
    // Which step of a plugin reload a freeze was captured in (0.99.84): one of
    // core/plugin_reload_phases.hpp's fixed step names, already validated where
    // it was parsed, and empty for every other report - a crash, a freeze
    // outside a reload, an older build's file. Always present rather than
    // omitted-when-empty, for the reason `reason` and `code` are.
    ctx["reloadPhase"] = r.reloadPhase;
    // Which plugin the fault belongs to (6.28): the public id, the version and the origin word, empty when the report names none.
    // Re-validated here as well as where it was parsed, because this is the one place it becomes bytes that leave the machine.
    ctx["blamedPlugin"] = cleanBlamedField(r.blamedPlugin, 40, false);
    ctx["blamedPluginVersion"] = cleanBlamedField(r.blamedPluginVersion, 24, true);
    ctx["blamedPluginOrigin"] = (r.blamedPluginOrigin == "official" || r.blamedPluginOrigin == "site" || r.blamedPluginOrigin == "unrecorded")
                                    ? r.blamedPluginOrigin
                                    : std::string();
    // What led up to the fault (field-early-warning, core/event_trail.hpp): the last thirty
    // state transitions as one string, `<secs>:<event>[.<word>]` joined by `;`, oldest first.
    // Passed through the closed tables a second time on the way out, so whatever filled the
    // member, only entries made of the trail's fixed words leave the machine. Always present,
    // empty when the report had none: the inventory is exact both ways.
    ctx["trail"] = trail::sanitise(r.trail);
    // The Updates setting, `stable` or `beta` (field-early-warning): lets the receiving end read
    // each version's crash rate per channel. Re-checked here as the request is built, always
    // present, empty when the report did not say.
    ctx["updateChannel"] = (r.updateChannel == "stable" || r.updateChannel == "beta")
                               ? r.updateChannel
                               : std::string();
    // WHO STALLED AND WHAT IT WAITED FOR (freeze diagnosis section 7). Each is a word of a closed list or a figure, re-validated here as the request is built (this is
    // the one place it becomes bytes that leave the machine), always present and empty when the report did not say: the inventory is exact both ways. The site keeps
    // 24 context keys (crash.go crashMaxContextKeys, sorted by name): this is the 22nd.
    ctx["watchdog"] = cleanWord(r.watchdog, &isWatchdogWord);
    ctx["threadRole"] = cleanWord(r.threadRole, &isRoleWord);
    ctx["passPhase"] = cleanWord(r.passPhase, &isPassPhaseWord);
    ctx["stalledMs"] = cleanDigits(r.stalledMs).empty() ? 0LL : std::strtoll(cleanDigits(r.stalledMs).c_str(), nullptr, 10);
    ctx["thresholdMs"] = cleanDigits(r.thresholdMs).empty() ? 0LL : std::strtoll(cleanDigits(r.thresholdMs).c_str(), nullptr, 10);
    {
        // recovered:<ms> when the stall ended, not-recovered when the report was written and nothing followed (the process ended, or the stall was not over), else empty.
        std::string outcome;
        if (r.kind == "hang") {
            if (r.recoveredAfterMs >= 0) { outcome = "recovered:" + std::to_string(std::min<long long>(r.recoveredAfterMs, 999999999LL)); }
            else if (r.outcomePending) { outcome = "not-recovered"; }
        }
        ctx["outcome"] = outcome;
    }
    ctx["lockWait"] = cleanLockWait(r.lockWait);
    {
        // "<how>[:<entry>]" again, split and checked: the how from its two words, the entry from the fault entries' own list.
        const std::size_t colon = r.blamedPluginHow.find(':');
        const std::string how = r.blamedPluginHow.substr(0, colon);
        const std::string entry = colon == std::string::npos ? std::string() : r.blamedPluginHow.substr(colon + 1);
        ctx["blamedPluginHow"] = composeBlameHow(how, entry);
    }
    j["context"] = std::move(ctx);

    nlohmann::json log = nlohmann::json::array();
    if (maxLog > 0) {
        // The LAST maxLog lines: the end of the ring is the part next to the
        // fault. Keeping the first n would carry the least useful half.
        // EVERY LINE IS SCRUBBED HERE, whoever wrote it: this is the one
        // place a crash or freeze report's log becomes bytes that leave the
        // machine. See core::scrubUploadLog for the rule, and
        // tests/test_upload_scrub.cpp for the lines that used to leak.
        // Scrubbed BEFORE the tail is taken, so device-listing lines that are
        // left out do not use up the lines the report can carry.
        // With the report's own plugin inventory, which this payload also
        // carries verbatim under "plugins" - see scrubUploadLog(lines,
        // inventory) for why a plugin named "406 MHz Beacons" keeps its name.
        const std::vector<std::string> kept = scrubUploadLog(r.log, r.plugins);
        const std::size_t start = (kept.size() > maxLog) ? kept.size() - maxLog : 0;
        for (std::size_t i = start; i < kept.size(); ++i) { log.push_back(kept[i]); }
    }
    j["log"] = std::move(log);

    nlohmann::json threads = nlohmann::json::array();
    for (std::size_t ti = 0; ti < r.threads.size() && ti < maxThreads; ++ti) {
        const ReportThread& t = r.threads[ti];
        nlohmann::json frames = nlohmann::json::array();
        for (std::size_t fi = 0; fi < t.frames.size() && fi < maxFrames; ++fi) {
            const ReportFrame& f = t.frames[fi];
            nlohmann::json e;
            e["module"] = f.module;
            e["buildId"] = f.buildId;
            // An unattributed frame keeps its raw address in the offset field
            // with an empty module: "we could not attribute this" is
            // information, and dropping the frame would silently shorten a
            // stack.
            e["offset"] = f.module.empty() ? f.rawAddress : f.offset;
            frames.push_back(std::move(e));
        }
        nlohmann::json e;
        e["id"] = t.id;
        e["frames"] = std::move(frames);
        threads.push_back(std::move(e));
    }
    j["threads"] = std::move(threads);
    return j;
}

std::string dumpPayload(const nlohmann::json& j) {
    // replace, not throw: a plugin name is third-party text and must not be
    // able to make a crash report unserialisable - which would mean the one
    // fault most worth reporting is the one that cannot be.
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

}  // namespace

std::string uploadJson(const ParsedReport& r, const std::string& installId) {
    // The trimming ladder. Each rung drops the least identifying thing left,
    // so a report from a pathological session still arrives naming its bug.
    struct Level {
        std::size_t log;
        std::size_t threads;
        std::size_t frames;
    };
    // Every rung that carries a log carries at least kMinUsefulLogLines; the
    // rung below that drops to a token 16 and the rest drop the log entirely,
    // because a stack with a build id still names the bug and a log alone
    // does not.
    static const Level kLevels[] = {
        {kMaxLogLines, kMaxThreads, kMaxFramesPerThread},
        {kMinUsefulLogLines, 16, 48},
        {16, 8, 32},
        {0, 4, 24},
        {0, 1, 16},
        {0, 0, 0},
    };
    std::string last;
    for (const Level& lv : kLevels) {
        last = dumpPayload(buildPayload(r, installId, lv.log, lv.threads, lv.frames));
        if (last.size() <= kMaxUploadBytes) { return last; }
    }
    // Still too large with nothing left to drop. Returned anyway: the sweep
    // refuses it locally and marks the report `too-large`, rather than making
    // the server say 413 to learn what the client already knew.
    return last;
}

const std::vector<std::string>& uploadFieldNames() {
    // THE INVENTORY. PRIVACY.md documents these field by field, and
    // tests/test_crash_upload.cpp compares this list with what uploadJson()
    // emits IN BOTH DIRECTIONS.
    static const std::vector<std::string> names = {
        "schema",  "kind",    "version", "commit",  "buildId", "module",
        "offset",  "signature", "os",    "arch",    "reason",  "code",
        "installId", "plugins", "context", "log",   "threads"};
    return names;
}

const std::vector<std::string>& uploadContextFieldNames() {
    static const std::vector<std::string> names = {"mode",     "source",    "sampleRate",
                                                   "deviceOpen", "sdrModel", "uptimeSec",
                                                   "faultThreadOwn", "foreignModules",
                                                   "reloadPhase", "blamedPlugin", "blamedPluginVersion",
                                                   "blamedPluginOrigin", "trail", "updateChannel",
                                                   "watchdog", "threadRole", "passPhase", "stalledMs", "thresholdMs",
                                                   "outcome", "lockWait", "blamedPluginHow"};
    return names;
}

// ---------------------------------------------------------------------------
// Client-side rate limiting and deduplication
// ---------------------------------------------------------------------------
namespace {

bool splitRecent(const std::string& entry, std::string& sig, std::uint64_t& when) {
    const std::size_t sp = entry.find(' ');
    if (sp == std::string::npos || sp == 0) { return false; }
    sig = entry.substr(0, sp);
    const std::string t = entry.substr(sp + 1);
    if (t.empty() || t.size() > 20) { return false; }
    for (char c : t) {
        if (std::isdigit(static_cast<unsigned char>(c)) == 0) { return false; }
    }
    if (sig.size() > 64) { return false; }
    for (char c : sig) {
        if (std::isalnum(static_cast<unsigned char>(c)) == 0) { return false; }
    }
    when = static_cast<std::uint64_t>(std::strtoull(t.c_str(), nullptr, 10));
    return true;
}

}  // namespace

UploadDecision decideUpload(const UploadPolicyState& state, bool enabled,
                            const std::string& signature, std::uint64_t nowEpoch) {
    // Off means off, and so does "nothing to group this by": a report with no
    // signature could never be counted with its repeats, so sending it would
    // add a row and no knowledge.
    if (!enabled || signature.empty()) { return UploadDecision::Disabled; }
    if (state.blockedUntil > nowEpoch) { return UploadDecision::Backoff; }

    for (const std::string& entry : state.recent) {
        std::string sig;
        std::uint64_t when = 0;
        if (!splitRecent(entry, sig, when)) { continue; }
        if (sig != signature) { continue; }
        // "Still crashing a day later" is new information; "crashed again four
        // seconds later" is the same information twice.
        if (nowEpoch >= when && nowEpoch - when <= kDedupSeconds) {
            return UploadDecision::Duplicate;
        }
    }

    const bool windowLive =
        (state.windowStart != 0) && (nowEpoch >= state.windowStart) &&
        (nowEpoch - state.windowStart < kWindowSeconds);
    if (windowLive && state.windowCount >= static_cast<std::uint32_t>(kMaxPerWindow)) {
        return UploadDecision::RateLimited;
    }
    return UploadDecision::Send;
}

void noteSent(UploadPolicyState& state, const std::string& signature, std::uint64_t nowEpoch) {
    const bool windowLive =
        (state.windowStart != 0) && (nowEpoch >= state.windowStart) &&
        (nowEpoch - state.windowStart < kWindowSeconds);
    if (!windowLive) {
        state.windowStart = nowEpoch;
        state.windowCount = 0;
    }
    ++state.windowCount;

    // One entry per signature: a repeat refreshes the timestamp rather than
    // filling the memory with copies of the fault that is already known.
    for (auto it = state.recent.begin(); it != state.recent.end();) {
        std::string sig;
        std::uint64_t when = 0;
        if (splitRecent(*it, sig, when) && sig == signature) {
            it = state.recent.erase(it);
        } else {
            ++it;
        }
    }
    state.recent.push_back(signature + " " + std::to_string(nowEpoch));
    while (state.recent.size() > kMaxRecentSignatures) { state.recent.erase(state.recent.begin()); }
}

void noteRateLimited(UploadPolicyState& state, std::uint64_t nowEpoch,
                     std::uint64_t retryAfterSeconds) {
    std::uint64_t wait = retryAfterSeconds;
    if (wait == 0) { wait = kDefaultBackoffSeconds; }
    // A hostile or broken header can neither disable the limit nor mute the
    // client for a year.
    if (wait < kDefaultBackoffSeconds / 60) { wait = kDefaultBackoffSeconds / 60; }
    if (wait > kMaxBackoffSeconds) { wait = kMaxBackoffSeconds; }
    const std::uint64_t until = nowEpoch + wait;
    if (until > state.blockedUntil) { state.blockedUntil = until; }
}

std::vector<std::string> encodePolicyRecent(const UploadPolicyState& state) {
    return state.recent;
}

UploadPolicyState decodePolicyState(const std::vector<std::string>& recent,
                                    std::uint64_t windowStart, std::uint32_t windowCount,
                                    std::uint64_t blockedUntil) {
    UploadPolicyState out;
    // VALIDATED, NOT TRUSTED: this is user-editable text on disk, and the one
    // thing it controls is how much this machine is allowed to send.
    for (const std::string& e : recent) {
        std::string sig;
        std::uint64_t when = 0;
        if (!splitRecent(e, sig, when)) { continue; }
        out.recent.push_back(sig + " " + std::to_string(when));
        if (out.recent.size() >= kMaxRecentSignatures) { break; }
    }
    out.windowStart = windowStart;
    out.windowCount = (windowCount > 1000u) ? 1000u : windowCount;
    out.blockedUntil = blockedUntil;
    return out;
}

// ---------------------------------------------------------------------------
// Transport
// ---------------------------------------------------------------------------
void UploadCancel::cancel() {
    // Held across the close/stop below: take() waits for it, so the worker
    // cannot free its client while stop() is still using it (see the header).
    std::lock_guard<std::mutex> lk(mu_);
    cancelled_.store(true, std::memory_order_release);
    void* h = request_.exchange(nullptr, std::memory_order_acq_rel);
#if defined(_WIN32)
    // CLOSING THE REQUEST HANDLE IS THE CANCELLATION. A blocked
    // WinHttpReceiveResponse on that handle returns immediately with
    // ERROR_WINHTTP_OPERATION_CANCELLED instead of sitting out its timeout,
    // which is what keeps a hanging server from delaying shutdown. The
    // exchange above means exactly one of the two threads ever closes it.
    if (h != nullptr) { ::WinHttpCloseHandle(static_cast<HINTERNET>(h)); }
#else
    // httplib::Client::stop() is the documented way to abort an in-flight
    // request from another thread: it shuts down the socket, so a blocked
    // Post() errors out immediately instead of sitting out its timeout - the
    // same role WinHttpCloseHandle plays above. Safe to call concurrently
    // with the request in progress (see httplib's own comment on
    // ClientImpl::stop()); the exchange above still guarantees exactly one of
    // the two threads ever touches the pointer.
    if (h != nullptr) { static_cast<httplib::ClientImpl*>(h)->stop(); }
#endif
}

bool UploadCancel::publish(void* handle) {
    if (cancelled_.load(std::memory_order_acquire)) { return false; }
    request_.store(handle, std::memory_order_release);
    // Re-checked, because cancel() may have run between the test above and the
    // store - in which case it found nullptr and closed nothing, and this is
    // the only place left that can notice.
    if (cancelled_.load(std::memory_order_acquire)) {
        void* h = request_.exchange(nullptr, std::memory_order_acq_rel);
#if defined(_WIN32)
        if (h != nullptr) { ::WinHttpCloseHandle(static_cast<HINTERNET>(h)); }
#else
        if (h != nullptr) { static_cast<httplib::ClientImpl*>(h)->stop(); }
#endif
        return false;
    }
    return true;
}

void* UploadCancel::take() {
    std::lock_guard<std::mutex> lk(mu_);
    return request_.exchange(nullptr, std::memory_order_acq_rel);
}

std::string crashUploadEndpoint() {
    // The project's own domain rather than the worker behind it: this string
    // is compiled into every shipped binary, so it has to be one that can be
    // repointed later without orphaning copies already installed.
#if defined(_WIN32)
    char buf[512] = {0};
    const DWORD n = ::GetEnvironmentVariableA("FOXSDR_CRASH_URL", buf, sizeof(buf));
    if (n > 0 && n < sizeof(buf)) { return std::string(buf, n); }

    // A REDIRECTED DIAGNOSTICS TREE HAS NOWHERE TO SEND, and that is a safety
    // interlock rather than a convenience. FOXSDR_DIAG_DIR already means "this
    // is a test tree, not a user's machine": tests/test_diag_hang.cpp wedges the
    // real application on purpose and tests/test_diagnostics.cpp launches it
    // repeatedly, so without this every `ctest` run would post fabricated
    // faults to the live endpoint from a machine that is not crashing. A test
    // that means to exercise the transport says so by setting FOXSDR_CRASH_URL,
    // which is what tests/test_crash_upload.cpp does.
    //
    // Probed with a deliberately tiny buffer: a variable that is SET but longer
    // than the buffer still returns the size it would need, which is non-zero,
    // so this answers "is it set" without caring what it says.
    char diag[8] = {0};
    if (::GetEnvironmentVariableA("FOXSDR_DIAG_DIR", diag, sizeof(diag)) > 0) {
        return std::string();
    }
#else
    // The same two seams, read the POSIX way. getenv() returns nullptr when
    // the variable is unset; an empty value is treated as unset too, which is
    // what the Windows probe above does implicitly (a zero-length buffer
    // result there also falls through).
    const char* url = std::getenv("FOXSDR_CRASH_URL");
    if (url != nullptr && url[0] != '\0') { return std::string(url); }

    const char* diagDir = std::getenv("FOXSDR_DIAG_DIR");
    if (diagDir != nullptr && diagDir[0] != '\0') { return std::string(); }
#endif
    return std::string("https://foxsdr.com/api/crash");
}

#if defined(_WIN32)
namespace {

bool isLoopbackHost(const std::wstring& host) {
    return host == L"127.0.0.1" || host == L"localhost" || host == L"::1";
}

std::uint64_t queryRetryAfter(HINTERNET req) {
    wchar_t buf[64] = {};
    DWORD len = sizeof(buf);
    if (::WinHttpQueryHeaders(req, WINHTTP_QUERY_CUSTOM, L"Retry-After", buf, &len,
                              WINHTTP_NO_HEADER_INDEX) == 0) {
        return 0;
    }
    // Only the delta-seconds form is honoured. An HTTP-date would need a
    // parser and a clock comparison for a header this endpoint controls, and
    // an unparsed value falls back to the default backoff, which is the safe
    // direction.
    return static_cast<std::uint64_t>(::_wcstoui64(buf, nullptr, 10));
}

}  // namespace
#else
namespace {

bool isLoopbackHost(const std::string& host) {
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

// A URL split into just enough pieces to (a) apply the same loopback gate as
// the WinHTTP branch and (b) hand httplib a client origin and a request
// target separately - httplib::Client(scheme_host_port) wants the former,
// Post() wants the latter.
struct UrlParts {
    std::string scheme;
    std::string host;    // no port - the loopback check compares this
    int port = 0;        // resolved to the scheme's default when absent
    std::string target;  // path (+query), never empty
};

// Hands httplib a bare (host, port) pair rather than a "scheme://host:port"
// string, the same way plugin_repo.cpp's SSLClient is built: it lets both
// the plain-http and https cases share one ClientImpl* variable (see
// postCrashReport() below) without going through the httplib::Client facade
// at all. The facade itself turned out to be fine once every translation
// unit in this program agreed on CPPHTTPLIB_OPENSSL_SUPPORT (see the comment
// in web_server.cpp for the real bug this uncovered); this shape is kept
// anyway because it is what makes a single ClientImpl* work for both
// schemes, which UploadCancel needs for cancellation.
bool splitUrl(const std::string& url, UrlParts& out) {
    const std::size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) { return false; }
    out.scheme = url.substr(0, schemeEnd);
    out.port = (out.scheme == "https") ? 443 : 80;
    const std::string rest = url.substr(schemeEnd + 3);
    const std::size_t slash = rest.find('/');
    const std::string authority = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    out.target = (slash == std::string::npos) ? std::string("/") : rest.substr(slash);
    if (authority.empty()) { return false; }
    const std::size_t colon = authority.find(':');
    if (colon == std::string::npos) {
        out.host = authority;
    } else {
        out.host = authority.substr(0, colon);
        const std::string portText = authority.substr(colon + 1);
        if (portText.empty() ||
            portText.find_first_not_of("0123456789") != std::string::npos) {
            return false;
        }
        const long p = std::strtol(portText.c_str(), nullptr, 10);
        if (p <= 0 || p > 65535) { return false; }
        out.port = static_cast<int>(p);
    }
    return !out.host.empty();
}

// The delta-seconds form only, same restriction as the WinHTTP branch above:
// an HTTP-date would need a parser and a clock comparison for a header this
// endpoint controls, and an unparsed value falls back to the default
// backoff, which is the safe direction.
std::uint64_t parseRetryAfterSeconds(const std::string& v) {
    if (v.empty()) { return 0; }
    for (char c : v) {
        if (std::isdigit(static_cast<unsigned char>(c)) == 0) { return 0; }
    }
    return static_cast<std::uint64_t>(std::strtoull(v.c_str(), nullptr, 10));
}

}  // namespace
#endif

// The cap on a captured response body. Nothing this application asks a
// server for is supposed to be large - a JSON {"ok":false,"error":"..."}
// sentence - so this exists to bound the WORK, not the content: a server
// that answered with megabytes of something else is refused past this point
// rather than read in full, and the connect/send/receive timeouts below still
// apply throughout, so a slow feed of even this much is still bounded by
// them, never by this number.
constexpr std::size_t kMaxCapturedBodyBytes = 16 * 1024;

namespace {
std::mutex& postObserverMutex() { static std::mutex m; return m; }
std::function<bool(const std::string&)>& postObserver() { static std::function<bool(const std::string&)> f; return f; }
}  // namespace

void setPostObserverForTest(std::function<bool(const std::string& url)> observer) {
    std::lock_guard<std::mutex> lk(postObserverMutex());
    postObserver() = std::move(observer);
}

bool postObserverVetoes(const std::string& url) {
    std::function<bool(const std::string&)> obs;
    {
        std::lock_guard<std::mutex> lk(postObserverMutex());
        obs = postObserver();
    }
    if (obs && obs(url)) { return true; }
    // THE CONSENT CHECK (core/consent_file.hpp), brief 83: the copy that holds the settings lock asks the disk whether the destination's switch is still ON, because a switch turned
    // OFF in another running copy reaches this one through the file. Refused here means nothing was attempted, exactly as for a veto of the test seam.
    return consent::sendVetoed(url);
}

RawPostResult postBounded(const std::string& url, const std::string& json,
                          const std::shared_ptr<UploadCancel>& cancel, bool captureBody) {
    RawPostResult res;
    if (postObserverVetoes(url)) { return res; }
#if defined(_WIN32)
    if (url.empty() || json.empty() || !cancel) { return res; }

    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {0};
    wchar_t path[1024] = {0};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 1023;
    const std::wstring wurl(url.begin(), url.end());
    if (::WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc) == 0) { return res; }

    const bool secure = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    // Plain http is refused off the loopback. A shipped binary can therefore
    // never be talked into putting a report - which carries an install id - in
    // clear on somebody's network; a test can still use a socket.
    if (!secure && !isLoopbackHost(host)) { return res; }

    HINTERNET ses = ::WinHttpOpen(L"FoxSDR-crash/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (ses == nullptr) { return res; }
    // Short on purpose. These bound the worst case even when cancellation is
    // never asked for - a background thread nobody is waiting on is still a
    // thread holding a socket open on a user's machine.
    ::WinHttpSetTimeouts(ses, 3000, 3000, 5000, 5000);

    HINTERNET con = ::WinHttpConnect(ses, host, uc.nPort, 0);
    if (con != nullptr) {
        HINTERNET req =
            ::WinHttpOpenRequest(con, L"POST", path, nullptr, WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
        if (req != nullptr) {
            bool closed = false;
            if (!cancel->publish(req)) {
                res.cancelled = true;
                // publish() closed it on our behalf when the cancel landed in
                // the window; either way the handle is no longer ours.
                closed = true;
            } else {
                res.attempted = true;
                const wchar_t* kType = L"Content-Type: application/json\r\n";
                BOOL ok = ::WinHttpSendRequest(req, kType, static_cast<DWORD>(-1),
                                               const_cast<char*>(json.data()),
                                               static_cast<DWORD>(json.size()),
                                               static_cast<DWORD>(json.size()), 0);
                if (ok != 0) { ok = ::WinHttpReceiveResponse(req, nullptr); }
                if (ok != 0) {
                    DWORD status = 0;
                    DWORD len = sizeof(status);
                    if (::WinHttpQueryHeaders(
                            req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &len,
                            WINHTTP_NO_HEADER_INDEX) != 0) {
                        res.status = static_cast<int>(status);
                        if (status == 429) {
                            res.rateLimited = true;
                            res.retryAfterSeconds = queryRetryAfter(req);
                        }
                    }
                    // THE BODY IS READ ONLY WHEN THE CALLER ASKED. The crash
                    // path never sets captureBody, so this loop never runs for
                    // it and postCrashReport()'s "the body is never read"
                    // promise stays exactly as true as it always was - there
                    // is nothing the server could say that the crash path
                    // should obey, no config, no commands, no identifiers.
                    // feature_request.cpp DOES need it, to surface a 400's
                    // {"error":"..."} sentence, so this reads up to
                    // kMaxCapturedBodyBytes, bounded by the same receive
                    // timeout as everything else above - a slow feed of even
                    // that much is refused by the timeout, not by looping
                    // forever waiting for it.
                    if (captureBody) {
                        std::string body;
                        for (;;) {
                            DWORD avail = 0;
                            if (::WinHttpQueryDataAvailable(req, &avail) == 0 || avail == 0) {
                                break;
                            }
                            if (body.size() + avail > kMaxCapturedBodyBytes) {
                                avail = static_cast<DWORD>(kMaxCapturedBodyBytes - body.size());
                                if (avail == 0) { break; }
                            }
                            std::vector<char> buf(avail);
                            DWORD got = 0;
                            if (::WinHttpReadData(req, buf.data(), avail, &got) == 0 ||
                                got == 0) {
                                break;
                            }
                            body.append(buf.data(), got);
                            if (body.size() >= kMaxCapturedBodyBytes) { break; }
                        }
                        res.body = std::move(body);
                    }
                } else if (::GetLastError() == ERROR_WINHTTP_OPERATION_CANCELLED) {
                    res.cancelled = true;
                }
                void* mine = cancel->take();
                if (mine != nullptr) {
                    ::WinHttpCloseHandle(static_cast<HINTERNET>(mine));
                }
                closed = true;  // either we closed it, or cancel() did
            }
            if (!closed) { ::WinHttpCloseHandle(req); }
        }
        ::WinHttpCloseHandle(con);
    }
    ::WinHttpCloseHandle(ses);
#else
    if (url.empty() || json.empty() || !cancel) { return res; }

    UrlParts parts;
    if (!splitUrl(url, parts)) { return res; }
    const bool secure = (parts.scheme == "https");
    // Plain http is refused off the loopback, exactly as the WinHTTP branch
    // refuses it: a shipped binary can never be talked into putting a
    // report - which carries an install id - in clear on somebody's network;
    // a test can still use a socket.
    if (!secure && (parts.scheme != "http" || !isLoopbackHost(parts.host))) { return res; }

    // A ClientImpl (plain http) or an SSLClient (https) behind the base
    // pointer, exactly the way httplib's own Client facade picks one
    // internally - constructed directly rather than through the facade, so
    // `cli` is one variable of one type regardless of scheme, which is what
    // lets UploadCancel below stay agnostic to which one it is holding.
    const std::unique_ptr<httplib::ClientImpl> cli =
        secure ? std::unique_ptr<httplib::ClientImpl>(
                     new httplib::SSLClient(parts.host, parts.port))
               : std::unique_ptr<httplib::ClientImpl>(
                     new httplib::ClientImpl(parts.host, parts.port));
    if (!cli->is_valid()) { return res; }
    // Certificate verification is the default and is NOT relaxed here,
    // exactly as plugin_repo.cpp's catalogue client (a no-op for the plain
    // http case above).
    cli->enable_server_certificate_verification(true);
    // Never follow a redirect - http or https - the same way the WinHTTP
    // branch never asks WinHttpSendRequest to. A server that wants to move
    // its endpoint gets a new compiled-in URL, not a client that will follow
    // it anywhere.
    cli->set_follow_location(false);
    // Short on purpose, matching the WinHTTP timeouts above: these bound the
    // worst case even when cancellation is never asked for - a background
    // thread nobody is waiting on is still a thread holding a socket open on
    // a user's machine.
    cli->set_connection_timeout(3, 0);
    cli->set_read_timeout(5, 0);
    cli->set_write_timeout(5, 0);

    if (!cancel->publish(cli.get())) {
        res.cancelled = true;
    } else {
        res.attempted = true;
        const httplib::Result r = cli->Post(parts.target, json, "application/json");
        // Taken before anything else below: once this has run, cancel() will
        // find nullptr and touch nothing, so `cli` can safely be destroyed
        // when this function returns right after.
        cancel->take();

        if (r) {
            res.status = r->status;
            if (res.status == 429) {
                res.rateLimited = true;
                res.retryAfterSeconds = parseRetryAfterSeconds(r->get_header_value("Retry-After"));
            }
            // THE BODY IS COPIED OUT ONLY WHEN THE CALLER ASKED. httplib's
            // Post() has already read it into `r->body` by the time it
            // returns - that part of the cost is paid on the crash path too,
            // exactly as it always was - but it is only ever LOOKED AT here
            // when captureBody is true, which keeps postCrashReport()'s "the
            // body is never read" promise a promise about what this client
            // OBEYS rather than about which bytes crossed the socket.
            if (captureBody) {
                res.body = r->body.substr(0, kMaxCapturedBodyBytes);
            }
        } else if (cancel->cancelled()) {
            res.cancelled = true;
        }
    }
#endif
    return res;
}

AuthRequestResult authRequestBounded(const std::string& method, const std::string& url,
                                     const std::string& bearer, const std::string& body,
                                     const std::shared_ptr<UploadCancel>& cancel) {
    AuthRequestResult res;
    const bool isGet = (method == "GET");
    const bool isPost = (method == "POST");
    if (!isGet && !isPost) { return res; }  // exactly two methods accepted
    if (url.empty() || !cancel) { return res; }

#if defined(_WIN32)
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {0};
    wchar_t path[1024] = {0};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 1023;
    const std::wstring wurl(url.begin(), url.end());
    if (::WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc) == 0) { return res; }

    const bool secure = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    // Same loopback-only exception as postBounded: a shipped binary can never
    // be talked into sending a bearer credential in clear over a network.
    if (!secure && !isLoopbackHost(host)) { return res; }

    HINTERNET ses = ::WinHttpOpen(L"FoxSDR-beta/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (ses == nullptr) { return res; }
    ::WinHttpSetTimeouts(ses, 3000, 3000, 5000, 5000);

    HINTERNET con = ::WinHttpConnect(ses, host, uc.nPort, 0);
    if (con != nullptr) {
        const wchar_t* wmethod = isGet ? L"GET" : L"POST";
        HINTERNET req =
            ::WinHttpOpenRequest(con, wmethod, path, nullptr, WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
        if (req != nullptr) {
            bool closed = false;
            if (!cancel->publish(req)) {
                res.cancelled = true;
                closed = true;
            } else {
                res.attempted = true;
                std::wstring headers = L"Authorization: Bearer " +
                                       std::wstring(bearer.begin(), bearer.end()) + L"\r\n";
                if (isPost) { headers += L"Content-Type: application/json\r\n"; }
                const char* sendBody = isPost ? body.data() : nullptr;
                const DWORD sendLen = isPost ? static_cast<DWORD>(body.size()) : 0;
                BOOL ok = ::WinHttpSendRequest(req, headers.c_str(),
                                               static_cast<DWORD>(-1),
                                               const_cast<char*>(sendBody), sendLen, sendLen, 0);
                if (ok != 0) { ok = ::WinHttpReceiveResponse(req, nullptr); }
                if (ok != 0) {
                    DWORD status = 0;
                    DWORD len = sizeof(status);
                    if (::WinHttpQueryHeaders(
                            req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &len,
                            WINHTTP_NO_HEADER_INDEX) != 0) {
                        res.status = static_cast<int>(status);
                    }
                    // ALWAYS captured, bounded exactly like postBounded's own
                    // captureBody=true path - both of this helper's callers
                    // need the body to learn a name or a minted token.
                    std::string readBody;
                    for (;;) {
                        DWORD avail = 0;
                        if (::WinHttpQueryDataAvailable(req, &avail) == 0 || avail == 0) { break; }
                        if (readBody.size() + avail > kMaxCapturedBodyBytes) {
                            avail = static_cast<DWORD>(kMaxCapturedBodyBytes - readBody.size());
                            if (avail == 0) { break; }
                        }
                        std::vector<char> buf(avail);
                        DWORD got = 0;
                        if (::WinHttpReadData(req, buf.data(), avail, &got) == 0 || got == 0) {
                            break;
                        }
                        readBody.append(buf.data(), got);
                        if (readBody.size() >= kMaxCapturedBodyBytes) { break; }
                    }
                    res.body = std::move(readBody);
                } else if (::GetLastError() == ERROR_WINHTTP_OPERATION_CANCELLED) {
                    res.cancelled = true;
                }
                void* mine = cancel->take();
                if (mine != nullptr) { ::WinHttpCloseHandle(static_cast<HINTERNET>(mine)); }
                closed = true;
            }
            if (!closed) { ::WinHttpCloseHandle(req); }
        }
        ::WinHttpCloseHandle(con);
    }
    ::WinHttpCloseHandle(ses);
#else
    UrlParts parts;
    if (!splitUrl(url, parts)) { return res; }
    const bool secure = (parts.scheme == "https");
    if (!secure && (parts.scheme != "http" || !isLoopbackHost(parts.host))) { return res; }

    const std::unique_ptr<httplib::ClientImpl> cli =
        secure ? std::unique_ptr<httplib::ClientImpl>(
                     new httplib::SSLClient(parts.host, parts.port))
               : std::unique_ptr<httplib::ClientImpl>(
                     new httplib::ClientImpl(parts.host, parts.port));
    if (!cli->is_valid()) { return res; }
    cli->enable_server_certificate_verification(true);
    cli->set_follow_location(false);
    cli->set_connection_timeout(3, 0);
    cli->set_read_timeout(5, 0);
    cli->set_write_timeout(5, 0);

    if (!cancel->publish(cli.get())) {
        res.cancelled = true;
    } else {
        res.attempted = true;
        const httplib::Headers headers = {{"Authorization", "Bearer " + bearer}};
        const httplib::Result r =
            isGet ? cli->Get(parts.target, headers)
                  : cli->Post(parts.target, headers, body, "application/json");
        cancel->take();

        if (r) {
            res.status = r->status;
            res.body = r->body.substr(0, kMaxCapturedBodyBytes);
        } else if (cancel->cancelled()) {
            res.cancelled = true;
        }
    }
#endif
    return res;
}

UploadResult postCrashReport(const std::string& url, const std::string& json,
                             const std::shared_ptr<UploadCancel>& cancel) {
    const RawPostResult raw = postBounded(url, json, cancel, /*captureBody=*/false);
    UploadResult res;
    res.attempted = raw.attempted;
    res.status = raw.status;
    res.accepted = (raw.status >= 200 && raw.status < 300);
    res.rateLimited = raw.rateLimited;
    res.retryAfterSeconds = raw.retryAfterSeconds;
    res.cancelled = raw.cancelled;
    return res;
}

// ---------------------------------------------------------------------------
// The sweep
// ---------------------------------------------------------------------------
std::string uploadSidecarPath(const std::string& reportPath) {
    if (reportPath.empty()) { return std::string(); }
    return reportPath + ".upload";
}

namespace {

struct Sidecar {
    std::string status;
    int attempts = 0;
};

Sidecar readSidecar(const std::string& path) {
    Sidecar s;
    std::ifstream in(path, std::ios::binary);
    if (!in) { return s; }
    std::string line;
    while (std::getline(in, line)) {
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) { continue; }
        const std::string k = trimSpace(line.substr(0, colon));
        const std::string v = trimSpace(line.substr(colon + 1));
        if (k == "status") {
            s.status = v;
        } else if (k == "attempts") {
            s.attempts = std::atoi(v.c_str());
        }
    }
    return s;
}

// A status nothing will change. Everything else is retried on a later start,
// up to kMaxAttempts.
//
// `local-only` IS TERMINAL SINCE 0.99.64. It used to be re-examined on every start,
// which cost nothing while it meant a display stall (rare) and would have cost the
// next real report its place once it also means "ended from outside": the sweep
// looks at the newest few candidates only, and a handful of those kept on the
// machine would have crowded an older report that is still waiting to be sent out
// of the window for ever. The report stays on disk and in the bundle's list; only
// the repeated looking stops.
bool terminalStatus(const std::string& s) {
    return s == "sent" || s == "duplicate" || s == "abandoned" || s == "refused" ||
           s == "too-large" || s == "expired" || s == "local-only";
}

bool writeSidecar(const std::string& reportPath, const std::string& status, int attempts,
                  const std::string& signature, std::uint64_t nowEpoch,
                  const std::string& note) {
    const std::string path = uploadSidecarPath(reportPath);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) { return false; }
    // Written for a PERSON, because the person who reads it is the one asking
    // "did my crash report go anywhere". Machine-readable enough for a test,
    // plain enough for a support conversation.
    out << "status: " << status << "\n";
    out << "attempts: " << attempts << "\n";
    out << "at: " << epochStamp(nowEpoch) << "\n";
    out << "signature: " << (signature.empty() ? std::string("(none)") : signature) << "\n";
    out << "note: " << note << "\n";
    out.flush();
    return static_cast<bool>(out);   // (a write that failed part way is not a mark: review 4 D6)
}

std::string readCapped(const fs::path& p, std::size_t cap) {
    std::ifstream in(p, std::ios::binary);
    if (!in) { return std::string(); }
    std::string out;
    out.resize(cap);
    in.read(&out[0], static_cast<std::streamsize>(cap));
    out.resize(static_cast<std::size_t>(in.gcount()));
    return out;
}

std::uint64_t fileEpoch(const fs::path& p) {
    std::error_code ec;
    const auto ft = fs::last_write_time(p, ec);
    if (ec) { return 0; }
    const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        ft - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    const std::time_t t = std::chrono::system_clock::to_time_t(sys);
    return (t < 0) ? 0 : static_cast<std::uint64_t>(t);
}

bool isReportName(const std::string& name) {
    if (name.size() < 5) { return false; }
    if (name.compare(name.size() - 4, 4, ".txt") != 0) { return false; }
    // crash-*.txt and hang-*.txt ONLY. A .dmp is process memory and is never
    // opened here, let alone sent; diagnostics.txt is the bundle the user
    // copied for themselves and is not ours to transmit.
    return name.rfind("crash-", 0) == 0 || name.rfind("hang-", 0) == 0 ||
           name.rfind("issue-", 0) == 0;
}

}  // namespace

namespace {
// `hang-<pid>-...` written by THIS process (the watchdogs' file names, hang_watchdog.cpp).
bool reportIsOfThisProcess(const std::string& name) {
    if (name.rfind("hang-", 0) != 0) { return false; }
    unsigned long pid = 0;
    std::size_t i = 5;
    if (i >= name.size() || name[i] < '0' || name[i] > '9') { return false; }
    for (; i < name.size() && name[i] >= '0' && name[i] <= '9'; ++i) { pid = pid * 10u + static_cast<unsigned long>(name[i] - '0'); }
#if defined(_WIN32)
    return pid == static_cast<unsigned long>(::GetCurrentProcessId());
#else
    return false;
#endif
}

// True for a freeze report whose header says `outcome: pending` and which has no outcome section yet.
bool freezeStillPending(const fs::path& p) {
    ParsedReport r;
    if (!parseReportText(readCapped(p, kMaxReportBytes), r)) { return false; }
    return r.kind == "hang" && r.outcomePending;
}
}  // namespace

int withholdUnsentReports(const std::string& crashDir, std::uint64_t nowEpoch) {
    if (crashDir.empty()) { return 0; }
    std::error_code ec;
    if (!fs::is_directory(fs::path(crashDir), ec)) { return 0; }
    int withheld = 0;
    for (const fs::directory_entry& e : fs::directory_iterator(fs::path(crashDir), ec)) {
        if (ec) { break; }
        if (!e.is_regular_file(ec)) { continue; }
        if (!isReportName(e.path().filename().string())) { continue; }
        const std::string path = e.path().string();
        const Sidecar sc = readSidecar(uploadSidecarPath(path));
        if (terminalStatus(sc.status)) { continue; }   // sent, refused, abandoned, local-only already: settled
        if (!writeSidecar(path, "local-only", sc.attempts, std::string(), nowEpoch,
                          "written while Diagnostics was on and not sent before it was switched off; it stays on this machine and is not sent, also if Diagnostics is switched on again")) {
            // NOT COUNTED AS DONE (review 4 D6): the report stays sendable if Diagnostics is switched on again, so the person is told, in the log, which one could not be marked
            diagWarnf("crash upload: a report waiting to be sent could not be marked as this machine's own copy (its marker could not be written): %s", e.path().filename().string().c_str());
            continue;
        }
        ++withheld;
    }
    return withheld;
}

SweepOutcome sweepCrashDir(const SweepParams& params,
                           const std::shared_ptr<UploadCancel>& cancel) {
    SweepOutcome out;
    out.state = params.state;
    // OFF MEANS OFF. Not a socket, not a sidecar, not a directory listing: a
    // machine whose owner switched this off is not a machine this feature
    // writes to.
    if (!params.enabled || params.crashDir.empty() || params.url.empty() || !cancel) {
        return out;
    }

    std::error_code ec;
    if (!fs::is_directory(fs::path(params.crashDir), ec)) { return out; }

    std::vector<fs::path> candidates;
    for (const fs::directory_entry& e : fs::directory_iterator(params.crashDir, ec)) {
        if (ec) { break; }
        if (!e.is_regular_file(ec)) { continue; }
        const std::string name = e.path().filename().string();
        if (!isReportName(name)) { continue; }
        const Sidecar sc = readSidecar(uploadSidecarPath(e.path().string()));
        if (terminalStatus(sc.status)) { continue; }
        // A FREEZE THIS PROCESS FILED AND HAS NOT SEEN THE END OF is not a candidate AT ALL, so it can never use up one of the per-sweep slots below (review of
        // fix/freezes, finding 1: four pending thread-wedge files, which sort ahead of every other name, would otherwise have taken all four slots of every sweep of the session).
        if (reportIsOfThisProcess(name) && freezeStillPending(e.path())) { continue; }
        candidates.push_back(e.path());
    }
    // Newest first: the report that describes what just happened is worth more
    // than one from a fortnight ago, and the per-start cap means the older ones
    // may never get a turn.
    std::sort(candidates.begin(), candidates.end(),
              [](const fs::path& a, const fs::path& b) {
                  return a.filename().string() > b.filename().string();
              });
    if (params.maxReports > 0 &&
        candidates.size() > static_cast<std::size_t>(params.maxReports)) {
        candidates.resize(static_cast<std::size_t>(params.maxReports));
    }

    for (const fs::path& p : candidates) {
        if (cancel->cancelled()) { break; }
        const std::string path = p.string();
        const Sidecar sc = readSidecar(uploadSidecarPath(path));
        ++out.considered;

        const std::string text = readCapped(p, kMaxReportBytes);
        ParsedReport r;
        if (!parseReportText(text, r)) {
            ++out.refused;
            writeSidecar(path, "refused", sc.attempts, std::string(), params.nowEpoch,
                         "not a readable report; it was not sent and will not be retried");
            out.notes.push_back(p.filename().string() + ": refused (unreadable)");
            continue;
        }

        // A FREEZE THIS PROCESS FILED AND HAS NOT SEEN THE END OF waits (freeze diagnosis section 7): its header says `outcome: pending` and the watchdog appends the
        // outcome when the stall ends. Sent now it would go without the answer to "did it come back, and after how long"; it is left for the next sweep, which comes
        // after the stall has ended or never (a process that ends while stalled leaves the file for the next start, and it is sent then as `not-recovered`).
        if (r.kind == "hang" && r.outcomePending && reportIsOfThisProcess(p.filename().string())) {
            out.notes.push_back(p.filename().string() + ": freeze not over yet, kept for a later sweep");
            continue;
        }

        // A PRESENTATION STALL IS NOT THIS APPLICATION'S FAULT, so it is not
        // sent anywhere. The graphics stack was waiting for a display - a
        // monitor switched off, a mode change, a GPU reset, a remote session -
        // and forwarding it would put another program's behaviour in this
        // product's fault list, which is exactly what the classification in
        // core/hang_watchdog.cpp exists to stop. It stays on the machine for a
        // user who goes looking, and the sidecar says why rather than implying
        // the file was broken.
        if (r.kind == "stall") {
            ++out.refused;
            writeSidecar(path, "local-only", sc.attempts, r.signature, params.nowEpoch,
                         "a display-driver presentation stall, not a fault in FoxSDR; it "
                         "stays on this machine and is not sent");
            out.notes.push_back(p.filename().string() + ": display stall, kept local");
            continue;
        }

        // AN ENDING THE SENTINEL SAW THAT IS NOT A FAULT IN THIS APPLICATION is
        // not sent either (0.99.64): the user ended it from Task Manager while
        // the window was drawing, or the session was closing. Reports like these
        // are written whenever the application is ended from outside, and a
        // healthy session ended that way must not spend the five a day that a
        // crash needs. They stay on the machine, in the folder and in the bundle's
        // list, with the class in the reason; the sidecar says why they were not
        // sent. Decided by the reason's fixed wording (core/sentinel.hpp), the
        // same words the writer starts every such reason with.
        if (r.kind == "crash" && sentinelReasonIsLocalOnly(r.reason)) {
            ++out.refused;
            writeSidecar(path, "local-only", sc.attempts, r.signature, params.nowEpoch,
                         "the sentinel saw this session end from outside while the window was "
                         "drawing, or as the session closed; that is not a fault in FoxSDR, so "
                         "it stays on this machine and is not sent");
            out.notes.push_back(p.filename().string() + ": ended from outside, kept local");
            continue;
        }

        // A REPORT THAT NAMES AN INSTALLED PLUGIN (0.99.119) needs Usage reporting as well as Diagnostics when it is SENT: it may have been written while Usage was on
        // and be waiting (no network, the daily limit) after it was switched off. The id is blank exactly while Usage reporting is off.
        if (r.kind == "issue" && params.installId.empty() && issue::reasonNeedsUsageReporting(r.reason)) {
            ++out.refused;
            writeSidecar(path, "local-only", sc.attempts, r.signature, params.nowEpoch,
                         "it names an installed plugin and Usage reporting is off; it stays on this machine and is not sent");
            out.notes.push_back(p.filename().string() + ": names a plugin and Usage reporting is off, kept local");
            continue;
        }

        // Old enough that nothing is going to make it sendable. Marked and left
        // alone rather than kept on a list for ever.
        const std::uint64_t written = fileEpoch(p);
        if (written != 0 && params.nowEpoch > written &&
            params.nowEpoch - written > kMaxReportAgeSeconds) {
            ++out.abandoned;
            writeSidecar(path, "expired", sc.attempts, r.signature, params.nowEpoch,
                         "older than 14 days; it stays on this machine and is not retried");
            out.notes.push_back(p.filename().string() + ": expired");
            continue;
        }

        const UploadDecision d = decideUpload(out.state, true, r.signature, params.nowEpoch);
        if (d == UploadDecision::Duplicate) {
            ++out.duplicate;
            writeSidecar(path, "duplicate", sc.attempts, r.signature, params.nowEpoch,
                         "this exact fault was already reported; it stays on this machine");
            out.notes.push_back(p.filename().string() + ": duplicate of a report already sent");
            continue;
        }
        if (d == UploadDecision::RateLimited || d == UploadDecision::Backoff) {
            ++out.limited;
            // NOT an attempt: nothing was sent, so nothing was spent. The
            // report keeps its attempt budget for a start when sending is
            // allowed again.
            writeSidecar(path, d == UploadDecision::Backoff ? "backoff" : "rate-limited",
                         sc.attempts, r.signature, params.nowEpoch,
                         d == UploadDecision::Backoff
                             ? "the server asked us to wait; it will be retried later"
                             : "this machine has sent its limit for today; it will be retried");
            out.notes.push_back(p.filename().string() + ": held back");
            break;  // nothing later in the directory can pass either
        }
        if (d == UploadDecision::Disabled) {
            ++out.refused;
            writeSidecar(path, "refused", sc.attempts, r.signature, params.nowEpoch,
                         "the report carries no grouping signature and was not sent");
            continue;
        }

        const std::string body = uploadJson(r, params.installId);
        if (body.size() > kMaxUploadBytes) {
            ++out.refused;
            writeSidecar(path, "too-large", sc.attempts, r.signature, params.nowEpoch,
                         "too large to send; it stays on this machine");
            out.notes.push_back(p.filename().string() + ": too large to send");
            continue;
        }

        const UploadResult ur = postCrashReport(params.url, body, cancel);
        if (ur.cancelled || cancel->cancelled()) {
            // Shutdown. NOT counted as an attempt and NOT recorded: closing the
            // application must never cost a report one of its three tries.
            out.notes.push_back(p.filename().string() + ": abandoned for shutdown");
            break;
        }
        if (ur.accepted) {
            ++out.sent;
            noteSent(out.state, r.signature, params.nowEpoch);
            writeSidecar(path, "sent", sc.attempts + 1, r.signature, params.nowEpoch,
                         "sent to " + params.url);
            out.notes.push_back(p.filename().string() + ": sent");
            continue;
        }
        if (ur.rateLimited) {
            noteRateLimited(out.state, params.nowEpoch, ur.retryAfterSeconds);
            ++out.limited;
            writeSidecar(path, "backoff", sc.attempts, r.signature, params.nowEpoch,
                         "the server asked us to wait; it will be retried later");
            out.notes.push_back(p.filename().string() + ": rate limited by the server");
            break;  // honour it for the whole sweep, not just this file
        }
        if (ur.status == 400 || ur.status == 413) {
            ++out.refused;
            writeSidecar(path, ur.status == 413 ? "too-large" : "refused", sc.attempts + 1,
                         r.signature, params.nowEpoch,
                         "the server would not accept it; it will not be retried");
            out.notes.push_back(p.filename().string() + ": refused by the server");
            continue;
        }

        const int attempts = sc.attempts + 1;
        if (attempts >= kMaxAttempts) {
            ++out.abandoned;
            writeSidecar(path, "abandoned", attempts, r.signature, params.nowEpoch,
                         "could not be sent after " + std::to_string(attempts) +
                             " attempts; it stays on this machine and is not retried");
            out.notes.push_back(p.filename().string() + ": abandoned after " +
                                std::to_string(attempts) + " attempts");
        } else {
            ++out.failed;
            writeSidecar(path, "failed", attempts, r.signature, params.nowEpoch,
                         "could not be sent; it will be retried on a later start");
            out.notes.push_back(p.filename().string() + ": failed, will retry");
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// The owner of the sweep thread
// ---------------------------------------------------------------------------
CrashUploader::~CrashUploader() { stop(); }

void CrashUploader::start(const SweepParams& params) {
    if (thread_.joinable() || !params.enabled) { return; }
    cancel_ = std::make_shared<UploadCancel>();
    SweepParams copy = params;
    if (copy.nowEpoch == 0) {
        copy.nowEpoch = static_cast<std::uint64_t>(std::time(nullptr));
    }
    auto cancel = cancel_;
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this, copy, cancel]() {
        try {
            outcome_ = sweepCrashDir(copy, cancel);
        } catch (...) {
            // Silent by design. A diagnostics feature that interrupted
            // somebody's listening to complain it could not file a report
            // would be worse than having no diagnostics feature.
        }
        running_.store(false, std::memory_order_release);
    });
}

void CrashUploader::stop() {
    if (cancel_) { cancel_->cancel(); }
    if (thread_.joinable()) { thread_.join(); }
    cancel_.reset();
}

bool CrashUploader::busy() const { return thread_.joinable(); }

bool CrashUploader::running() const { return running_.load(std::memory_order_acquire); }

}  // namespace cascade::core
