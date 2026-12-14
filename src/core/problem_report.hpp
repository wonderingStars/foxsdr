// problem_report.hpp - the client half of the built-in "REPORT A BUG /
// DISLIKE" key, the second key in the STATUS column, directly under REQUEST A
// FEATURE: what gets chosen and typed, what gets validated, what gets sent.
//
// THE CONTRACT, agreed with the receiving end (site problems.go, 2026-09-23;
// the optional `diagnostics` field 2026-09-28):
//
//   POST https://foxsdr.com/api/problem-report   Content-Type: application/json
//   { schema:1, kind, text, contact, version, platform, arch, diagnostics?, attachments? }
//   kind is "bug" or "dislike" and nothing else
//   diagnostics, when present, is the same text "Copy diagnostics" copies,
//     scrubbed and capped at kProblemReportDiagnosticsMaxBytes bytes; ABSENT
//     (never an empty string) when the person left the box unticked
//   200 {"ok":true}
//   400 {"ok":false,"error":"<sentence>"}   405 | 413 | 415
//   429 {"ok":false,"error":"<sentence>"}, with a Retry-After header
//
// A NINTH FIELD, `attachments` (0.99.69, site 2.67.0), OPTIONAL like `diagnostics`:
//   attachments: [ { class, version, text } ]
// present only when the text the person typed or pasted CONTAINS a crash, freeze or
// sentinel report (core/pasted_report.hpp recognises one), at most one element:
//   class    one of pastedReportClassIds() - "crash", "hang", "stall" or
//            "sentinel:crash|frozen|startup|outside|session"
//   version  the `version:` line of the report's own context block (the build that
//            wrote it), "" when it names none
//   text     the report, from its `kind:` line, LF line endings, at most
//            kPastedReportMaxBytes
// It adds NOTHING the person is not already sending - `text` above carries the same
// words, unchanged - and changes only how the site files them. ABSENT, never an empty
// array, when nothing was recognised, so a report without one is byte for byte what
// an older build sent.
//
// SEVEN FIELDS ALWAYS, AN EIGHTH SOMETIMES: the feature request's six
// (feature_request.hpp) plus the kind the person chose, exactly as before -
// and now one more, `diagnostics`, present only when the "Attach the
// diagnostics log" box on the page was left ticked when SEND was pressed. No
// install id, no hardware serial, no config, no frequency, no location, no
// crash report - and no plugin list or anything else beyond what the
// diagnostics bundle (core/diag_report.hpp) already carries when the person
// chooses to attach it. Sent ONLY when the person presses SEND.
//
// WHY A SEPARATE OPTIONAL FIELD RATHER THAN ALWAYS SENDING IT EMPTY. Users
// believed a report already carried their log - it never did - and the fix
// the owner asked for is to let them attach it, truthfully, not to start
// sending something by default that the page's own sentence has always said
// it does not. `diagnostics` therefore behaves unlike every field above it:
// present means attached, and there is no other state to be empty in (the
// bundle text is never empty - buildDiagnosticsBundle() always writes at
// least its header).
//
// AN OLDER SITE (OR THIS ONE, THE MOMENT BEFORE ITS OWN CHANGE LANDS) DOES
// NOT KNOW THESE FIELDS. problems.go decodes with DisallowUnknownFields, so an
// eighth or ninth key it does not expect fails the WHOLE decode with HTTP 400 and
// the generic "that did not arrive as valid JSON" - indistinguishable, on
// purpose, from genuinely malformed JSON. ProblemReportSendFlow below is
// exactly this fallback: a report that fails with 400 while it carried
// `diagnostics` or `attachments` is retried once, immediately, with BOTH left
// out (an older site may know neither), and diagnosticsDropped() tells the page
// to say so plainly when the log was one of them. Nothing is lost with the
// attachments: `text` carries the same words. Every OTHER 400 (a real
// validation sentence - the text too short, an unknown kind) fails the retry the
// same way it failed the first attempt, so the person still sees the true
// reason.
//
// WHY THIS FILE IS SMALL. Everything a problem report shares with a feature
// request is REUSED, not copied:
//   - the bounds (10..100000 characters of text, 120 of contact, the contact
//     buffer size) and the functions that count and judge them, because the server
//     applies the feature request's bounds to this endpoint by reference and
//     the two pages must agree with it and with each other;
//   - platform/arch vocabulary (featureRequestPlatform()/featureRequestArch());
//   - the whole sender state machine - one bounded, cancellable worker, the
//     30 s cooldown, the Retry-After honouring - through
//     FeatureRequestSender::sendJson(), which takes a ready-built body. That
//     class has a test file of its own (tests/test_feature_request.cpp)
//     covering hang, cancel, refusal, 400 and 429; a second copy of it here
//     would be a second thing to get wrong in exactly the ways it already
//     does not.
// What is genuinely new lives here: the payload with its kind, the JSON
// builder, the field inventory PRIVACY.md is held to, the kind's own
// validation, and the endpoint.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PROBLEM_REPORT_HPP
#define CASCADE_CORE_PROBLEM_REPORT_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/feature_request.hpp"
#include "core/pasted_report.hpp"

namespace cascade::core {

// The whole vocabulary of `kind`. A bug is something that does not work; a
// dislike is something that works as designed and that the person would
// rather it did not. The site triages the two apart.
inline constexpr const char* kProblemKindBug = "bug";
inline constexpr const char* kProblemKindDislike = "dislike";

// The diagnostics attachment's own ceiling, in bytes AFTER scrubbing - the
// contract's number, agreed with the site so a request this client is
// willing to send is never one the server's own body-size limit refuses
// first. truncateDiagnosticsForReport() is what keeps a bundle under it.
constexpr std::size_t kProblemReportDiagnosticsMaxBytes = 65536;

struct ProblemReportPayload {
    std::string kind;      // kProblemKindBug | kProblemKindDislike
    std::string text;      // what the person typed - TRIMMED by the builder
    std::string contact;   // optional email or callsign - TRIMMED likewise
    std::string version;   // cascade::versionString()
    std::string platform;  // featureRequestPlatform()
    std::string arch;      // featureRequestArch()
    // The scrubbed, size-capped diagnostics bundle text, or EMPTY when the
    // person left "Attach the diagnostics log" unticked. Empty is the only
    // sentinel for "not attached": a real bundle is never empty (see the
    // file header). problemReportJson() omits the field entirely when this
    // is empty, rather than sending an empty string.
    std::string diagnostics;
    // The report recognised in `text` (detectPastedReport), or empty - and then
    // problemReportJson() omits the `attachments` field entirely.
    std::vector<PastedReport> attachments;
};

// True for exactly "bug" and "dislike" - case-sensitive, because the server
// is.
bool isProblemReportKind(const std::string& kind);

// Builds the exact seven-field JSON body. `text` and `contact` are trimmed
// here, the same way and for the same reason featureRequestJson() trims them:
// the length the server counts is the length after trimming.
std::string problemReportJson(const ProblemReportPayload& p);

// THE FIELD INVENTORY. PRIVACY.md documents these seven fields, and
// tests/test_problem_report.cpp compares this list with what
// problemReportJson() actually emits and with PRIVACY.md's own table.
const std::vector<std::string>& problemReportFieldNames();

// THE OPTIONAL FIELDS BEYOND THE SEVEN ABOVE - {"diagnostics", "attachments"},
// each present only when a report is sent with it. Kept separate from
// problemReportFieldNames() rather than folded into it because every field
// in THAT list is always in the JSON, even when empty (`contact`), and these
// are fields that are either present with real content or not there at all.
// PRIVACY.md's table carries them too, and tests/test_problem_report.cpp
// checks both: the seven alone when a payload carries neither, the seven plus
// the ones it does carry otherwise.
const std::vector<std::string>& problemReportOptionalFieldNames();

// What one element of `attachments` is made of: {"class", "version", "text"}.
// PRIVACY.md documents them, and tests/test_pasted_report.cpp compares the list
// with what problemReportJson() emits for a recognised report.
const std::vector<std::string>& problemReportAttachmentFieldNames();

// Empty when the kind is one of the two; otherwise the sentence the page
// shows beside its disabled SEND key. The page starts with NEITHER chosen, so
// every report says which it is because the person said so, not because a
// default was left standing.
std::string validateProblemReportKind(const std::string& kind);

// Text and contact are judged by the feature request's own functions
// (validateFeatureRequestText/Contact, featureRequestTextCharCount and
// friends): same bounds, same counting, same sentences. These two exist so
// the page and the tests name what they are checking.
//
// ONE RULE MORE than the feature request's, and only this page's: a report that
// is nothing but the start the SUGGEST A BETTER TRANSLATION key puts in the box
// ("Translation (es): ", see isBareTranslationReportPrefix) is refused, with a
// sentence that says what to write. The prefix alone is 17 characters, so the
// length rule cannot see it; both windows call this one function, so both refuse
// it. The length rule is judged FIRST: empty text still gets its old reason.
std::string validateProblemReportText(const std::string& text);

// True when `text`, trimmed of white space at both ends, is "Translation (",
// anything (it may be empty) up to the first ")", then ":" and nothing more:
// the box as the translation key leaves it, with nothing written after it.
// Text after the colon, however short, is not bare; neither is a report that
// only mentions "Translation (es):" somewhere other than at its start.
bool isBareTranslationReportPrefix(const std::string& text);
inline std::string validateProblemReportContact(const std::string& contact) {
    return validateFeatureRequestContact(contact);
}
// As above: the same minimal "might this be an email address" signal the
// feature-request page's warning uses, named for this page's own tests.
inline bool problemReportContactHasEmailAddress(const std::string& contact) {
    return featureRequestContactHasEmailAddress(contact);
}

// ---------------------------------------------------------------------------
// The "Attach the diagnostics log" checkbox
// ---------------------------------------------------------------------------

// The checkbox's own default, applied whenever the person (re)chooses a kind
// - true for a bug (the log is usually the fastest way to see what actually
// happened), false for a dislike (a preference report rarely has a fault in
// it worth attaching, and most are typed without one). The person can still
// tick or untick either one afterwards; this is only what the box shows the
// moment the kind changes, never a rule the SEND path itself enforces.
bool problemReportDefaultAttachDiagnostics(const std::string& kind);

// A raw diagnostics bundle (core::buildDiagnosticsBundle - the same bytes
// "Copy diagnostics" produces), made safe to leave the machine a second time.
// The bundle is already scrubbed of paths and log lines
// (core::scrubUploadPath/scrubUploadLog, applied inside buildDiagnosticsBundle
// itself); this is a belt-and-braces pass over the WHOLE text with
// core::maskAccountNames, plus the profile-root environment variable's own
// value (%USERPROFILE% on Windows, $HOME elsewhere) for a redirected profile
// that has no "\Users\" or "/home/" segment for maskAccountNames to find.
// Idempotent: scrubbing already-scrubbed text changes nothing further. Adds
// nothing the bundle does not already contain - no install id, nothing this
// function invents.
std::string scrubDiagnosticsForReport(const std::string& bundleText);

// Keeps `text` at or under `maxBytes`: the header (everything up to and
// including the "--- log ---\n" marker buildDiagnosticsBundle() writes)
// stays whole, and as many of the NEWEST log lines as fit are kept, dropping
// the oldest first (DiagLog::ringSnapshot() already orders them oldest
// first), with one line saying "(earlier lines dropped)" where the cut was
// made. Text already at or under the limit, or carrying no recognisable
// "--- log ---" marker, is returned unchanged.
std::string truncateDiagnosticsForReport(
    const std::string& text, std::size_t maxBytes = kProblemReportDiagnosticsMaxBytes);

// THE ONE FUNCTION THE PAGE ACTUALLY CALLS: scrub then truncate, in that
// order (the byte cap applies to what is actually sent, i.e. the scrubbed
// text), so the "Show what will be sent" preview and the bytes that go into
// ProblemReportPayload::diagnostics are built by calling this once and using
// the result for both - never two passes that could disagree.
std::string prepareDiagnosticsForReport(const std::string& rawBundleText);

// THE SDRPLAY DIAGNOSTIC, APPENDED (0.99.50, source/sdrplay_probe.hpp).
// `prepared` is a prepareDiagnosticsForReport() result; the probe's file is
// scrubbed the same way (scrubDiagnosticsForReport) and added after a
// "--- SDRplay diagnostic ---" line. The whole stays within `maxBytes`: the
// bundle's log gives up its OLDEST lines first (truncateDiagnosticsForReport),
// because the probe's file is the reason the person ticked the box; only if
// the probe alone is larger than the budget is its own tail cut, with a line
// saying so. An empty probe text returns `prepared` unchanged.
inline constexpr const char* kProbeAttachmentMarker = "\n--- SDRplay diagnostic ---\n";
std::string appendProbeToDiagnosticsForReport(
    const std::string& prepared, const std::string& probeText,
    std::size_t maxBytes = kProblemReportDiagnosticsMaxBytes);

// WHETHER A CACHED prepareDiagnosticsForReport() RESULT IS STALE. Building
// the attachment is real work - a ring snapshot under a mutex, the plugin
// list, a whole-bundle scrub pass - and drawProblemReportPage() would
// otherwise repeat it every single frame the "Attach the diagnostics log"
// checkbox is left ticked, unlike Copy diagnostics, which only ever runs
// once per press. True exactly when there is no cache yet, the log has
// genuinely grown since it was made (`currentLines != cachedLines` - DiagLog
// ::linesWritten(), which counts every line ever written, not just the ones
// still in the ring), or a whole second has passed (`currentEpoch !=
// cachedEpoch` - both whole-second clocks, so this is naturally "at most
// once a second" without a separate timer). A named, tested rule rather than
// inline arithmetic in the draw function (2026-09-28 review, N2).
inline bool problemReportDiagCacheStale(bool cacheValid, std::uint64_t cachedLines,
                                        std::uint64_t currentLines, std::uint64_t cachedEpoch,
                                        std::uint64_t currentEpoch) {
    return !cacheValid || currentLines != cachedLines || currentEpoch != cachedEpoch;
}

// ---------------------------------------------------------------------------
// The older-site fallback
// ---------------------------------------------------------------------------

// True when a report that carried an OPTIONAL field (`diagnostics`, or since
// 0.99.69 `attachments`) failed with exactly the failure an older site (or this
// one, before its own change lands) gives an unknown JSON field - HTTP 400 - and
// a retry without the field is worth trying. False whenever `sentOptional` is
// false (nothing to drop) or the status was anything else (a real validation
// sentence, a 429, a network failure): none of those are fixed by leaving the
// field out, and retrying them would only spend the sender's cooldown for
// nothing. (The name is from when `diagnostics` was the only optional field.)
bool problemReportShouldRetryWithoutDiagnostics(bool sentOptional, int httpStatus);

// WHERE REPORTS GO. https://foxsdr.com/api/problem-report, overridable by the
// env var FOXSDR_PROBLEM_URL - read fresh on every call through both the
// Windows and the POSIX environment, exactly as featureRequestEndpoint() reads
// FOXSDR_FEATURE_URL and for the same reason (a statically linked test binary
// and the code under test can see different copies of the environment).
std::string problemReportEndpoint();

// The sender: FeatureRequestSender, driven through sendJson() with
// problemReportJson(). A name of its own so AppWindow's member says what it
// carries.
using ProblemReportSender = FeatureRequestSender;

// ---------------------------------------------------------------------------
// ProblemReportSendFlow - a ProblemReportSender with the older-site fallback
// built in
// ---------------------------------------------------------------------------
//
// AppWindow drives exactly one of these instead of a bare ProblemReportSender
// so the fallback is not a second thing the GUI has to get right on top of
// everything FeatureRequestSender already does. It behaves exactly like
// ProblemReportSender in every state that class already defines - the same
// Idle/Sending/Sent/Failed/CoolingDown, the same cooldown, the same
// Retry-After honouring - with one addition: a send() whose payload carried
// `diagnostics` and which then fails with HTTP 400 is retried ONCE,
// immediately (through a second, short-lived sender, because the first one's
// own 30 s cooldown has already started and must not be bypassed for the
// person's NEXT report), with the field left out. Whichever send is now the
// live one - the original, or the retry - is what state()/lastStatus()/
// failureMessage()/blockedUntil() report; diagnosticsDropped() says whether
// the retry ever happened, for the sentence the page shows either way.
class ProblemReportSendFlow {
public:
    ProblemReportSendFlow() = default;
    ~ProblemReportSendFlow() = default;
    ProblemReportSendFlow(const ProblemReportSendFlow&) = delete;
    ProblemReportSendFlow& operator=(const ProblemReportSendFlow&) = delete;

    // Same contract as ProblemReportSender::sendJson(): false and starts
    // nothing when already sending or still cooling down. Builds both the
    // full body and, kept ready in case the fallback is needed, the body
    // with `diagnostics` left out.
    bool send(const std::string& url, const ProblemReportPayload& payload,
              std::uint64_t nowEpoch);

    // Called once a frame, exactly like ProblemReportSender::poll(). Performs
    // the one retry itself, the frame the first attempt's 400 is first seen.
    void poll(std::uint64_t nowEpoch);

    void cancel();

    FeatureRequestState state() const;
    std::string failureMessage() const;
    std::uint64_t blockedUntil() const;
    int lastStatus() const;
    bool busy() const;

    // True from the moment the fallback retries a send that carried the
    // diagnostics log onward, whatever that retry's own outcome - cleared again by
    // the next send(). A retry that dropped only an attachment does not set it:
    // the attachment's words are in the message. The page reads this once the
    // state is terminal to decide whether to say the log could not be sent,
    // regardless of whether the report itself ended up Sent or Failed.
    bool diagnosticsDropped() const { return dropped_; }

private:
    ProblemReportSender primary_;
    std::unique_ptr<ProblemReportSender> retry_;
    std::string endpoint_;
    std::string retryBody_;  // the payload's JSON with `diagnostics` and `attachments` left out
    bool hadDiagnostics_ = false;
    bool hadOptional_ = false;  // diagnostics or attachments: what the fallback can drop
    bool retried_ = false;
    bool dropped_ = false;
    // The state primary_ was in as of the last poll(), so the Sending ->
    // Failed edge that triggers the fallback is seen exactly once.
    FeatureRequestState lastPrimaryState_ = FeatureRequestState::Idle;
};

}  // namespace cascade::core

#endif  // CASCADE_CORE_PROBLEM_REPORT_HPP
