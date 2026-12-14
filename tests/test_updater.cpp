// Tests for core/updater.{hpp,cpp}.
//
// An updater decides whether to download and run an executable, so the tests
// that matter are the ones about REFUSING. The happy path is one case; the
// rest of this file is the manifest fields that make a download safe, each
// checked to fail closed.
//
// All of it is driven through parseUpdateManifest, which is pure - no network
// is needed to prove that a manifest pointing somewhere else is rejected.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/updater.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#define TEST_GETPID _getpid
#else
#include <unistd.h>
#define TEST_GETPID getpid
#endif

#include "test_check.hpp"

using cascade::core::TeamMessage;
using cascade::core::UpdateInfo;

namespace {

namespace fs = std::filesystem;

// A well-formed manifest, which each test then breaks in exactly one way.
std::string manifest(const std::string& version = "0.56.0",
                     const std::string& url = "https://foxsdr.com/download/foxsdr-setup-0.56.0.exe",
                     const std::string& sha =
                         "393e5fd91b7b2292611c52af7e9f2db1e2c730d78f1639adefceaf0fb5cca0ea") {
    return std::string("{") +
           "\"ok\":true,\"version\":\"" + version + "\"," +
           "\"url\":\"" + url + "\"," +
           "\"sha256\":\"" + sha + "\"," +
           "\"size\":3274221,\"newer\":true,\"critical\":true," +
           "\"notes\":[{\"version\":\"0.56.0\",\"date\":\"2026-08-19\",\"critical\":true," +
           "\"notes\":[\"Radios are detected again.\",\"RTL-SDR needs Zadig.\"]}]}";
}

// Backslashes and quotes have to survive into the JSON as themselves, or a
// hostile version would be testing the escaping and not the parser.
std::string jsonEscaped(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '\\' || c == '"') { out.push_back('\\'); }
        out.push_back(c);
    }
    return out;
}

// The checksum every well-formed manifest here carries.
constexpr const char* kSha = "393e5fd91b7b2292611c52af7e9f2db1e2c730d78f1639adefceaf0fb5cca0ea";

// A manifest at `version` whose "messages" value is `messagesJson`, verbatim. The download
// fields are the ordinary, well-formed ones: a manifest whose url or checksum is bad is
// refused whole, and these tests are about what becomes of the MESSAGES of one that is not.
std::string withMessages(const std::string& messagesJson, const std::string& version = "0.56.0") {
    return std::string("{\"ok\":true,\"version\":\"") + version + "\"," +
           "\"url\":\"https://foxsdr.com/download/foxsdr-setup-" + version + ".exe\"," +
           "\"sha256\":\"" + kSha + "\",\"size\":3274221,\"notes\":[]," +
           "\"messages\":" + messagesJson + "}";
}

// One message object, as the site writes it.
std::string msg(const std::string& id, const std::vector<std::string>& lines,
                bool important = false, const std::string& date = "2026-10-14") {
    std::string out = "{\"id\":\"" + id + "\",\"date\":\"" + date + "\",\"lines\":[";
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i != 0) { out += ","; }
        out += "\"" + jsonEscaped(lines[i]) + "\"";
    }
    out += std::string("],\"important\":") + (important ? "true" : "false") + "}";
    return out;
}

// The ids of what was kept, in order.
std::vector<std::string> idsOf(const UpdateInfo& info) {
    std::vector<std::string> ids;
    for (const TeamMessage& m : info.messages) { ids.push_back(m.id); }
    return ids;
}

// The version names the installer file on disk, and that file is then run, so
// every one of these has to be refused BEFORE any path is built from it.
const char* const kHostileVersions[] = {
    "..\\..\\evil",             // traversal with Windows separators
    "1.2.3/../x",               // traversal with posix ones
    "C:\\x",                    // an absolute path, drive colon and all
    "1.2.3 ",                   // trailing whitespace
    "..",                       // the parent directory itself
    "",                         // nothing at all
    "0.58.0-nightly\xC3\xA9",   // a letter outside the grammar (UTF-8 e-acute)
};

// THE CHANNEL PARAMETER (0.99.88): only the exact setting "beta" asks for every
// release; everything else asks for stable, which is "" - the parameter every
// copy before the setting sent, so foxsdr.com answers them alike.
void testUpdateChannelParameter() {
    CHECK(cascade::core::updateChannelParam("beta") == "beta");
    CHECK(cascade::core::updateChannelParam("stable").empty());
    CHECK(cascade::core::updateChannelParam("").empty());
    CHECK(cascade::core::updateChannelParam("BETA").empty());
    CHECK(cascade::core::updateChannelParam("nightly").empty());
    CHECK(cascade::core::updateChannelParam("beta&x=1").empty());
}

void testVersionOrdering() {
    using cascade::core::compareVersions;
    CHECK(compareVersions("0.55.0", "0.54.0") == 1);
    CHECK(compareVersions("0.54.0", "0.55.0") == -1);
    CHECK(compareVersions("0.55.0", "0.55.0") == 0);

    // THE CLASSIC. Compared as text, "0.9.0" sorts above "0.10.0" and every
    // user is told they are up to date for ever.
    CHECK(compareVersions("0.10.0", "0.9.0") == 1);
    CHECK(compareVersions("1.0.0", "0.99.99") == 1);

    // Missing parts are zero, so these name the same build.
    CHECK(compareVersions("0.55", "0.55.0") == 0);

    // A pre-release is OLDER than the release of the same number. Without
    // this, someone on a nightly would be offered the stable that superseded
    // it - and someone on that stable would be offered the nightly back.
    CHECK(compareVersions("0.56.0-nightly.20260819.abc1234", "0.56.0") == -1);
    CHECK(compareVersions("0.56.0", "0.56.0-nightly.20260819.abc1234") == 1);
    CHECK(compareVersions("0.56.0-nightly.20260819.abc1234", "0.55.0") == 1);
    // Two nightlies of the same version order by suffix, which starts with the
    // date.
    CHECK(compareVersions("0.56.0-nightly.20260820.aaa", "0.56.0-nightly.20260819.zzz") == 1);

    // Junk does not crash and does not invent an ordering.
    CHECK(compareVersions("", "0.55.0") == -1);
    CHECK(compareVersions("not-a-version", "0.55.0") == -1);
}

void testAGoodManifestIsAccepted() {
    UpdateInfo info;
    std::string err;
    CHECK(cascade::core::parseUpdateManifest(manifest(), "0.50.0", info, err));
    CHECK(err.empty());
    CHECK(info.version == "0.56.0");
    CHECK(info.newer);
    CHECK(info.critical);
    CHECK(info.sizeBytes == 3274221u);
    CHECK(info.notes.size() == 1);
    if (info.notes.size() == 1) {
        CHECK(info.notes[0].notes.size() == 2);
        CHECK(info.notes[0].critical);
    }
}

void testTheVersionDecisionIsMadeHereNotByTheServer() {
    // The manifest claims newer:true, but this build IS 0.56.0. A server that
    // got it wrong - or a stale cache, or someone able to answer for it - must
    // not be able to talk a current build into "updating" to itself, nor an
    // newer one into going backwards.
    UpdateInfo info;
    std::string err;
    CHECK(cascade::core::parseUpdateManifest(manifest("0.56.0"), "0.56.0", info, err));
    CHECK(!info.newer);
    CHECK(!info.critical);  // an update that is not newer is never critical

    CHECK(cascade::core::parseUpdateManifest(manifest("0.54.0"), "0.56.0", info, err));
    CHECK(!info.newer);
}

void testAManifestWithoutAChecksumIsRefused() {
    // The digest is the thing that finally decides whether downloaded bytes
    // may become an executable. Without one there is nothing to decide with.
    UpdateInfo info;
    std::string err;
    const char* bad[] = {
        "",                                    // absent
        "393e5fd9",                            // too short
        "393e5fd91b7b2292611c52af7e9f2db1e2c730d78f1639adefceaf0fb5cca0eaZZ",  // too long
        "393e5fd91b7b2292611c52af7e9f2db1e2c730d78f1639adefceaf0fb5cca0eg",    // not hex
    };
    for (const char* s : bad) {
        const bool ok = cascade::core::parseUpdateManifest(
            manifest("0.56.0", "https://foxsdr.com/download/x.exe", s), "0.50.0", info, err);
        if (ok) {
            std::printf("FAIL accepted a manifest with checksum \"%s\"\n", s);
        }
        CHECK(!ok);
        CHECK(!err.empty());
    }
}

void testAManifestPointingSomewhereElseIsRefused() {
    // A manifest is exactly what an attacker able to answer for the endpoint
    // would control, so the URL in it is checked rather than trusted. The
    // sha256 would still have to match, but an update must never even ATTEMPT
    // a download from somewhere unrelated.
    UpdateInfo info;
    std::string err;
    const char* bad[] = {
        "http://foxsdr.com/download/x.exe",       // not https
        "https://example.com/x.exe",              // another host
        "https://evilfoxsdr.com/x.exe",           // suffix trick a naive check allows
        "https://foxsdr.com.attacker.net/x.exe",  // prefix trick
        "",                                       // absent
    };
    for (const char* u : bad) {
        const bool ok = cascade::core::parseUpdateManifest(manifest("0.56.0", u), "0.50.0", info,
                                                           err);
        if (ok) {
            std::printf("FAIL accepted an update URL of \"%s\"\n", u);
        }
        CHECK(!ok);
    }
    // A subdomain of the real host is fine - downloads may move to one.
    CHECK(cascade::core::parseUpdateManifest(
        manifest("0.56.0", "https://dl.foxsdr.com/download/x.exe"), "0.50.0", info, err));
}

void testTheUpdateHostTestAndTheHttpClientAgreeAboutTheHost() {
    // F3 (review R1, 0.99.114): the host was "everything up to the first '/'", but a URL's authority also ends at '?' and '#', and WinHTTP reads it that way. So
    // "https://other.example?.foxsdr.com/x" looked like a foxsdr.com subdomain to this test and like other.example to the client. The host is now cut at '/', '?'
    // or '#' (the plugin store's own host function), and user-info and backslash tricks are refused outright.
    UpdateInfo info;
    std::string err;
    const char* bad[] = {
        "https://other.example?.foxsdr.com/x.exe",         // query hides a foxsdr.com-looking suffix
        "https://other.example#.foxsdr.com/x.exe",         // fragment does the same
        "https://other.example?x=1.foxsdr.com",            // no slash at all
        "https://other.example\\.foxsdr.com/x.exe",        // a backslash: a browser reads it as a slash
        "https://foxsdr.com@other.example/x.exe",          // user-info: the host is other.example
        "https://other.example@a.foxsdr.com/x.exe",        // user-info in front of a foxsdr.com host: refused outright, not parsed
        "https://foxsdr.com:8443/x.exe",                   // a port
        "https://foxsdr.com./x.exe",                       // a trailing dot
        "https://evilfoxsdr.com?.foxsdr.com/x.exe",
    };
    for (const char* u : bad) {
        const bool ok = cascade::core::parseUpdateManifest(manifest("0.56.0", u), "0.50.0", info, err);
        if (ok) { std::printf("FAIL accepted an update URL of \"%s\"\n", u); }
        CHECK(!ok);
    }
    const char* good[] = {
        "https://foxsdr.com/download/u/foxsdr-setup-0.56.0.exe",
        "https://dl.foxsdr.com/download/x.exe",
        "https://foxsdr.com/x.exe?download=1",             // a query on the real host is the real host
        "https://foxsdr.com",
    };
    for (const char* u : good) {
        const bool ok = cascade::core::parseUpdateManifest(manifest("0.56.0", u), "0.50.0", info, err);
        if (!ok) { std::printf("FAIL refused an update URL of \"%s\": %s\n", u, err.c_str()); }
        CHECK(ok);
    }
    // downloadUpdate re-checks the same rule for an UpdateInfo built by hand
    UpdateInfo hostile;
    hostile.version = "0.56.0";
    hostile.sha256 = "393e5fd91b7b2292611c52af7e9f2db1e2c730d78f1639adefceaf0fb5cca0ea";
    hostile.url = "https://other.example?.foxsdr.com/x.exe";
    hostile.newer = true;
    std::string path;
    CHECK(!cascade::core::downloadUpdate(hostile, path, err));
    CHECK(err.find("refusing an update URL") != std::string::npos);
}

void testVersionGrammar() {
    using cascade::core::wellFormedVersion;
    // The two shapes the project actually publishes.
    CHECK(wellFormedVersion("0.58.0"));
    CHECK(wellFormedVersion("0.57.0-nightly.20260819.b97092e"));
    CHECK(wellFormedVersion("1"));
    CHECK(wellFormedVersion("1.2"));
    CHECK(wellFormedVersion("10.0.4.2"));

    for (const char* v : kHostileVersions) {
        if (wellFormedVersion(v)) {
            std::printf("FAIL wellFormedVersion accepted \"%s\"\n", v);
        }
        CHECK(!wellFormedVersion(v));
    }

    // Structurally unparseable, which a bare charset filter would wave through
    // because every character in them is in [0-9A-Za-z.-].
    const char* const malformed[] = {
        "..", "...", ".", "-", "1..2", ".1.2", "1.2.", "1.2.3-", "1.2.3-a..b",
        "1.2.3-.a", "1.2.3-a.", "v1.2.3", "1.2.3-nightly-x", "1.2.3+build7",
        "not-a-version", "1.2.3.4.5", "1234567890.0.0",
    };
    for (const char* v : malformed) {
        if (wellFormedVersion(v)) {
            std::printf("FAIL wellFormedVersion accepted \"%s\"\n", v);
        }
        CHECK(!wellFormedVersion(v));
    }

    // Long enough to be a path all by itself.
    CHECK(!wellFormedVersion(std::string(100, '1')));

    // THE 64-CHARACTER CAP ON ITS OWN. Every other long string here is already
    // refused by an earlier rule - 100 digits fails "1 to 9 digits per part"
    // before length is ever consulted - so the cap has been shadowed and could
    // be deleted without turning anything red. A pre-release suffix is
    // grammar-valid at ANY length, which makes it the one shape where nothing
    // but the cap can object: these two strings differ by a single 'a'.
    const std::string prefix = "1.2.3-";  // 6 characters, then alnum segment
    const std::string atCap = prefix + std::string(58, 'a');
    const std::string overCap = prefix + std::string(59, 'a');
    CHECK(atCap.size() == 64u);
    CHECK(overCap.size() == 65u);
    CHECK(wellFormedVersion(atCap));    // exactly at the cap: accepted
    CHECK(!wellFormedVersion(overCap));  // one over: only the cap refuses it
}

void testAManifestWithAHostileVersionIsRefused() {
    // The version is the one manifest field that becomes a FILESYSTEM PATH -
    // the installer is named after it and then executed - so a manifest that
    // smuggles a traversal into it must be refused whole, not sanitised.
    UpdateInfo info;
    std::string err;
    for (const char* v : kHostileVersions) {
        const bool ok = cascade::core::parseUpdateManifest(manifest(jsonEscaped(v)), "0.50.0",
                                                           info, err);
        if (ok) {
            std::printf("FAIL accepted a manifest naming version \"%s\"\n", v);
        }
        CHECK(!ok);
        CHECK(!err.empty());
    }
}

void testLegitimateVersionsStillGetThrough() {
    // Both real shapes: a release, and the nightly form the site publishes.
    UpdateInfo info;
    std::string err;
    CHECK(cascade::core::parseUpdateManifest(manifest("0.58.0"), "0.50.0", info, err));
    CHECK(err.empty());
    CHECK(info.version == "0.58.0");
    CHECK(info.newer);

    const std::string nightly = "0.57.0-nightly.20260819.b97092e";
    CHECK(cascade::core::parseUpdateManifest(manifest(nightly), "0.50.0", info, err));
    CHECK(err.empty());
    CHECK(info.version == nightly);
    CHECK(info.newer);
}

void testDownloadRefusesAHostileVersion() {
    // downloadUpdate is public, so it re-checks the version the same way it
    // re-checks the host, and does it before the path exists rather than after.
    for (const char* v : kHostileVersions) {
        UpdateInfo info;
        std::string path;
        std::string err;
        info.newer = true;
        info.version = v;
        info.url = "https://foxsdr.com/download/x.exe";
        info.sha256 = "393e5fd91b7b2292611c52af7e9f2db1e2c730d78f1639adefceaf0fb5cca0ea";
        const bool ok = cascade::core::downloadUpdate(info, path, err);
        if (ok) {
            std::printf("FAIL downloaded an update named \"%s\"\n", v);
        }
        CHECK(!ok);
        CHECK(path.empty());
        // Refused for BEING an unusable version, not incidentally by the
        // network failing after the path was already built.
        if (err.find("does not parse") == std::string::npos) {
            std::printf("FAIL version \"%s\" was not refused as a version: %s\n", v, err.c_str());
        }
        CHECK(err.find("does not parse") != std::string::npos);
    }
}

void testRubbishDoesNotCrashIt() {
    UpdateInfo info;
    std::string err;
    const char* bad[] = {
        "", "not json at all", "[]", "null", "{}", "{\"version\":\"\"}",
        "{\"version\":\"0.56.0\"}",  // no url, no sha
    };
    for (const char* s : bad) {
        CHECK(!cascade::core::parseUpdateManifest(s, "0.50.0", info, err));
        CHECK(!err.empty());
    }
}

// A FIELD OF THE WRONG TYPE is a refusal, never an exception.
//
// parseUpdateManifest runs on a worker thread (UpdateCheckTask) and the GUI
// thread collects the result with future::get(), which rethrows whatever left
// the worker - on the one thread that must not be taken down by a web server's
// answer. nlohmann's value(key, default) does not return the default for a
// present-but-wrong-typed field, it THROWS (type_error 302), so a service that
// answered {"version": 5} or {"url": null} used to end the process. Found by
// the update_manifest fuzz target (tests/fuzz); the inputs below are in its
// regression corpus too.
void testWrongTypedFieldsAreRefusedNotThrown() {
    const char* wrong[] = {
        "{\"version\":5}",
        "{\"version\":null}",
        "{\"version\":[\"0.56.0\"]}",
        "{\"version\":\"0.56.0\",\"url\":null,\"sha256\":null}",
        "{\"version\":\"0.56.0\",\"url\":7,\"sha256\":\"x\"}",
        "{\"version\":\"0.56.0\",\"url\":\"https://foxsdr.com/download/x.exe\",\"sha256\":{}}",
    };
    for (const char* s : wrong) {
        UpdateInfo info;
        std::string err;
        bool threw = false;
        bool ok = true;
        try {
            ok = cascade::core::parseUpdateManifest(s, "0.50.0", info, err);
        } catch (...) {
            threw = true;
        }
        if (threw) { std::printf("FAIL parseUpdateManifest threw on: %s\n", s); }
        CHECK(!threw);
        CHECK(!ok);
        CHECK(!err.empty());
    }

    // In the notes, a wrong-typed field is as good as an absent one: that note
    // loses what it cannot say and the manifest - whose version and checksum are
    // still actionable - is kept, as a malformed note already was.
    const std::string m =
        "{\"version\":\"0.56.0\","
        "\"url\":\"https://foxsdr.com/download/x.exe\","
        "\"sha256\":\"393e5fd91b7b2292611c52af7e9f2db1e2c730d78f1639adefceaf0fb5cca0ea\","
        "\"notes\":[{\"version\":1,\"date\":2,\"critical\":\"yes\",\"notes\":[\"no version\"]},"
        "{\"version\":\"0.56.0\",\"date\":null,\"critical\":null,\"notes\":[\"kept\"]}]}";
    UpdateInfo info;
    std::string err;
    bool threw = false;
    bool ok = false;
    try {
        ok = cascade::core::parseUpdateManifest(m, "0.50.0", info, err);
    } catch (...) {
        threw = true;
    }
    CHECK(!threw);
    CHECK(ok);
    CHECK(info.notes.size() == 1);
    if (info.notes.size() == 1) {
        CHECK(info.notes[0].version == "0.56.0");
        CHECK(info.notes[0].date.empty());
        CHECK(!info.notes[0].critical);
    }
}

void testNotesSurviveAndMalformedOnesAreDropped() {
    // A note with no text is not shown as an empty bullet; a whole manifest is
    // not thrown away because one note was malformed, because the version and
    // checksum are still actionable.
    const std::string m =
        "{\"version\":\"0.56.0\","
        "\"url\":\"https://foxsdr.com/download/x.exe\","
        "\"sha256\":\"393e5fd91b7b2292611c52af7e9f2db1e2c730d78f1639adefceaf0fb5cca0ea\","
        "\"notes\":[{\"version\":\"0.56.0\",\"notes\":[\"a real one\"]},"
        "{\"version\":\"\",\"notes\":[\"no version\"]},"
        "{\"version\":\"0.55.0\",\"notes\":[]},"
        "\"not an object\"]}";
    UpdateInfo info;
    std::string err;
    CHECK(cascade::core::parseUpdateManifest(m, "0.50.0", info, err));
    CHECK(info.notes.size() == 1);
    if (info.notes.size() == 1) {
        CHECK(info.notes[0].notes.size() == 1);
    }
}

// THE KILL SWITCH (field-early-warning). The service can withdraw a release: it stops offering it,
// lists it in `withdrawn`, and says `current_withdrawn` when the version asking is one of them. The
// copy checks the list ITSELF - a stale or mistaken answer must not be able to talk it into a
// version the service has pulled - and shows a gentle notice when the version it is running is on it.
std::string withWithdrawn(const std::string& version, const std::string& withdrawnJson,
                          const std::string& extra = std::string()) {
    return std::string("{\"ok\":true,\"version\":\"") + version + "\"," +
           "\"url\":\"https://foxsdr.com/download/foxsdr-setup-" + version + ".exe\"," +
           "\"sha256\":\"" + kSha + "\",\"size\":3274221,\"newer\":true,\"notes\":[]," +
           "\"messages\":[],\"withdrawn\":" + withdrawnJson + extra + "}";
}

void testAWithdrawnVersionIsNotOfferedWhateverTheServerSays() {
    UpdateInfo info;
    std::string err;
    // The service named 0.56.0 as the update AND as withdrawn (a stale answer, a mistake): not offered.
    CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.56.0", "[\"0.56.0\"]"), "0.50.0", info, err));
    CHECK(info.version == "0.56.0");
    CHECK(info.offerWithdrawn);
    CHECK(!info.newer);          // `newer` is false though the service said true and 0.56.0 > 0.50.0
    CHECK(!info.critical);
    CHECK(info.withdrawn == std::vector<std::string>({"0.56.0"}));
    CHECK(!info.runningWithdrawn);
    // ...and a download of it is refused outright, not only because `newer` is false.
    std::string path;
    UpdateInfo forced = info;
    forced.newer = true;         // a caller that built it by hand
    CHECK(!cascade::core::downloadUpdate(forced, path, err));
    CHECK(path.empty());
    CHECK(err.find("withdrawn") != std::string::npos);
    // A version that is not on the list is offered as before.
    CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.56.0", "[\"0.55.0\"]"), "0.50.0", info, err));
    CHECK(info.newer && !info.offerWithdrawn);
    CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.56.0", "[]"), "0.50.0", info, err));
    CHECK(info.newer && !info.offerWithdrawn && info.withdrawn.empty() && !info.runningWithdrawn);
    // No list at all (every answer before the switch existed) changes nothing.
    CHECK(cascade::core::parseUpdateManifest(manifest(), "0.50.0", info, err));
    CHECK(info.newer && !info.offerWithdrawn && !info.runningWithdrawn && info.withdrawn.empty());
}

void testTheRunningVersionBeingWithdrawnIsKnownFromTheListOrTheFlag() {
    UpdateInfo info;
    std::string err;
    // The version running is on the list, and a good newer one is offered: both facts.
    CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.57.0", "[\"0.56.0\"]"), "0.56.0", info, err));
    CHECK(info.runningWithdrawn);
    CHECK(info.newer && !info.offerWithdrawn);
    // ...or the service said so, with no list entry for it (a copy it cannot place in the list).
    CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.57.0", "[]", ",\"current_withdrawn\":true"), "0.56.0", info, err));
    CHECK(info.runningWithdrawn && info.withdrawn.empty());
    // Not on the list, not flagged: nothing.
    CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.57.0", "[\"0.55.0\"]"), "0.56.0", info, err));
    CHECK(!info.runningWithdrawn);
    // The flag has to be a JSON boolean: a string, a number and null are not "yes".
    for (const char* extra : {",\"current_withdrawn\":\"true\"", ",\"current_withdrawn\":1", ",\"current_withdrawn\":null",
                              ",\"current_withdrawn\":[true]", ",\"current_withdrawn\":false"}) {
        CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.57.0", "[]", extra), "0.56.0", info, err));
        if (info.runningWithdrawn) { std::printf("FAIL %s read as withdrawn\n", extra); }
        CHECK(!info.runningWithdrawn);
    }
    // Running a version that is withdrawn with nothing newer to offer is still told.
    CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.56.0", "[\"0.56.0\"]"), "0.56.0", info, err));
    CHECK(info.runningWithdrawn && info.offerWithdrawn && !info.newer);
    // A pre-release matches only itself.
    CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.57.0", "[\"0.56.0-nightly.20260819.b97092e\"]"), "0.56.0", info, err));
    CHECK(!info.runningWithdrawn);
    CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.57.0", "[\"0.56.0-nightly.20260819.b97092e\"]"),
                                              "0.56.0-nightly.20260819.b97092e", info, err));
    CHECK(info.runningWithdrawn);
}

void testAHostileOrMalformedWithdrawnListIsKeptOneEntryAtATimeAndBounded() {
    UpdateInfo info;
    std::string err;
    // The list is data from a service over the network: a wrong type is no list, an entry that is not
    // a well-formed version is dropped (and never compared), and none of it refuses the manifest.
    for (const char* bad : {"\"0.56.0\"", "{\"0.56.0\":true}", "5", "null", "true"}) {
        CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.56.0", bad), "0.50.0", info, err));
        CHECK(info.withdrawn.empty() && info.newer && !info.offerWithdrawn);
    }
    CHECK(cascade::core::parseUpdateManifest(
        withWithdrawn("0.56.0", "[5,null,\"\",\"..\\\\..\\\\evil\",\"1.2.3/../x\",\"0.55.0 \",[\"0.56.0\"],\"0.54.0\",\"0.56.0\"]"),
        "0.50.0", info, err));
    CHECK(info.withdrawn == std::vector<std::string>({"0.54.0", "0.56.0"}));
    CHECK(info.offerWithdrawn && !info.newer);
    // Bounded: a list longer than kMaxWithdrawn is cut, newest-first as the service writes it.
    std::string many = "[";
    for (int i = 0; i < 100; ++i) { many += std::string(i ? "," : "") + "\"0.1." + std::to_string(i) + "\""; }
    many += "]";
    CHECK(cascade::core::parseUpdateManifest(withWithdrawn("0.56.0", many), "0.50.0", info, err));
    CHECK(info.withdrawn.size() == cascade::core::kMaxWithdrawn);
    CHECK(!info.withdrawn.empty() && info.withdrawn.front() == "0.1.0" && info.withdrawn.back() == "0.1.31");
    CHECK(info.newer);
}


// ---- A VERSION PER PLATFORM (0.99.118) ------------------------------------------------------------------------------------------------------
// The top-level fields are the Windows installer's. Until now every copy compared that version with its own, so a Linux copy was told that a release with no Linux
// build was newer than what it ran. `versions` is the per-platform list; nothing new is sent to get it.

// The site's answer for a day when Windows has moved on to 0.99.118 and the newest Linux build is 0.99.116. `versionsMember` is spliced in verbatim ("" = the
// answer as the site sends it today).
std::string platformAnswer(const std::string& versionsMember, const std::string& extra = std::string()) {
    return std::string("{\"ok\":true,\"version\":\"0.99.118\",") +
           "\"url\":\"https://foxsdr.com/download/foxsdr-setup-0.99.118.exe\"," +
           "\"sha256\":\"" + kSha + "\",\"size\":30000000,\"newer\":true,\"critical\":true," +
           "\"notes\":[{\"version\":\"0.99.118\",\"date\":\"d\",\"critical\":true,\"notes\":[\"windows only fix\"]}," +
           "{\"version\":\"0.99.117\",\"date\":\"d\",\"notes\":[\"also windows only\"]}," +
           "{\"version\":\"0.99.116\",\"date\":\"d\",\"notes\":[\"the linux build's own line\"]}]," +
           "\"messages\":[{\"id\":\"abc12345\",\"date\":\"d\",\"lines\":[\"hello\"]}]" +
           (versionsMember.empty() ? std::string() : ",\"versions\":" + versionsMember) + extra + "}";
}
constexpr const char* kBothPlatforms = "{\"windows\":\"0.99.118\",\"linux\":\"0.99.116\"}";

std::vector<std::string> noteVersions(const UpdateInfo& info) {
    std::vector<std::string> v;
    for (const auto& n : info.notes) { v.push_back(n.version); }
    return v;
}

bool sameOffer(const UpdateInfo& a, const UpdateInfo& b) {
    return a.newer == b.newer && a.critical == b.critical && a.version == b.version && a.url == b.url && a.sha256 == b.sha256 && a.sizeBytes == b.sizeBytes &&
           noteVersions(a) == noteVersions(b) && a.offerWithdrawn == b.offerWithdrawn && a.runningWithdrawn == b.runningWithdrawn && idsOf(a) == idsOf(b);
}

void testALinuxCopyIsNotToldOfAWindowsOnlyRelease() {
    using cascade::core::UpdatePlatform;
    UpdateInfo info;
    std::string err;
    // on the newest Linux build: nothing is newer, whatever Windows has
    CHECK(cascade::core::parseUpdateManifest(platformAnswer(kBothPlatforms), "0.99.116", info, err, UpdatePlatform::Linux));
    CHECK(!info.newer);
    CHECK(!info.critical);
    CHECK(info.version == "0.99.116");
    CHECK(info.url.empty() && info.sha256.empty() && info.sizeBytes == 0);   // the answer holds no Linux installer
    CHECK((idsOf(info) == std::vector<std::string>{"abc12345"}));            // the team's message still arrives

    // behind the newest Linux build: told of THAT one, with its notes and none of the Windows-only ones
    CHECK(cascade::core::parseUpdateManifest(platformAnswer(kBothPlatforms), "0.99.115", info, err, UpdatePlatform::Linux));
    CHECK(info.newer);
    CHECK(info.version == "0.99.116");
    CHECK((noteVersions(info) == std::vector<std::string>{"0.99.116"}));
    CHECK(!info.critical);   // the critical line belongs to a release this copy is not offered
    CHECK(info.url.empty() && info.sha256.empty() && info.sizeBytes == 0);
    std::string path;
    std::string derr;
    CHECK(!cascade::core::downloadUpdate(info, path, derr));   // and nothing can be downloaded from it
    CHECK(path.empty());

    // a critical line inside what IS offered still counts
    CHECK(cascade::core::parseUpdateManifest(platformAnswer("{\"linux\":\"0.99.118\"}"), "0.99.115", info, err, UpdatePlatform::Linux));
    CHECK(info.newer && info.critical && info.version == "0.99.118");
    CHECK((noteVersions(info) == std::vector<std::string>{"0.99.118", "0.99.117", "0.99.116"}));

    // a Linux build ahead of the Windows one is offered too
    CHECK(cascade::core::parseUpdateManifest(platformAnswer("{\"windows\":\"0.99.118\",\"linux\":\"0.99.120\"}"), "0.99.118", info, err, UpdatePlatform::Linux));
    CHECK(info.newer && info.version == "0.99.120");
}

void testWindowsReadsOnlyTheTopLevelFields() {
    using cascade::core::UpdatePlatform;
    UpdateInfo today;
    UpdateInfo info;
    std::string err;
    CHECK(cascade::core::parseUpdateManifest(platformAnswer(""), "0.99.117", today, err, UpdatePlatform::Windows));
    CHECK(today.newer && today.version == "0.99.118" && !today.url.empty() && today.sizeBytes == 30000000u);
    // the new member, in any shape, changes nothing on Windows - a wrong "windows" entry included
    for (const char* member : {kBothPlatforms, "{\"linux\":\"0.99.116\"}", "{}", "{\"windows\":\"0.99.1\",\"linux\":\"0.99.116\"}", "{\"windows\":5}", "null",
                               "[]", "\"0.99.1\""}) {
        CHECK(cascade::core::parseUpdateManifest(platformAnswer(member), "0.99.117", info, err, UpdatePlatform::Windows));
        CHECK(sameOffer(info, today));
    }
    // and this build's default platform is the one it was compiled for
#if defined(_WIN32)
    CHECK(cascade::core::thisUpdatePlatform() == UpdatePlatform::Windows);
#else
    CHECK(cascade::core::thisUpdatePlatform() == UpdatePlatform::Linux);
#endif
}

void testTodaysAnswerIsReadAsBeforeOnLinux() {
    using cascade::core::UpdatePlatform;
    UpdateInfo windows;
    UpdateInfo linux_;
    std::string err;
    // no `versions`, or one that is not an object: both platforms see the same thing, as every copy does today
    for (const char* member : {"", "null", "[]", "\"0.99.116\"", "7", "true"}) {
        CHECK(cascade::core::parseUpdateManifest(platformAnswer(member), "0.99.116", windows, err, UpdatePlatform::Windows));
        CHECK(cascade::core::parseUpdateManifest(platformAnswer(member), "0.99.116", linux_, err, UpdatePlatform::Linux));
        CHECK(linux_.newer && linux_.version == "0.99.118");
        CHECK(sameOffer(linux_, windows));
    }
}

void testAVersionsListWithNothingUsableForThisPlatformOffersNothing() {
    using cascade::core::UpdatePlatform;
    UpdateInfo info;
    std::string err;
    // an object that has no good entry for Linux says there is nothing for Linux: never the Windows version instead
    for (const char* member : {"{}", "{\"windows\":\"0.99.118\"}", "{\"linux\":\"\"}", "{\"linux\":null}", "{\"linux\":99}", "{\"linux\":\"..\"}",
                               "{\"linux\":\"0.99.x\"}", "{\"linux\":\"0.99.116 \"}", "{\"linux\":\"../../evil\"}", "{\"Linux\":\"0.99.120\"}"}) {
        CHECK(cascade::core::parseUpdateManifest(platformAnswer(member), "0.99.100", info, err, UpdatePlatform::Linux));
        CHECK(!info.newer);
        CHECK(!info.critical);
        CHECK(info.url.empty() && info.sha256.empty());
        CHECK(info.notes.empty());
        CHECK((idsOf(info) == std::vector<std::string>{"abc12345"}));
    }
    // the refusals of the top-level fields are what they were, on Linux too
    std::string bad = platformAnswer(kBothPlatforms);
    bad.replace(bad.find("https://foxsdr.com/"), std::string("https://foxsdr.com/").size(), "https://other.example/");
    CHECK(!cascade::core::parseUpdateManifest(bad, "0.99.100", info, err, UpdatePlatform::Linux));
    CHECK(!info.newer);
}

void testTheKillSwitchAppliesToThePlatformsOwnVersion() {
    using cascade::core::UpdatePlatform;
    UpdateInfo info;
    std::string err;
    // the Linux build offered has been withdrawn: not offered
    CHECK(cascade::core::parseUpdateManifest(platformAnswer(kBothPlatforms, ",\"withdrawn\":[\"0.99.116\"]"), "0.99.115", info, err, UpdatePlatform::Linux));
    CHECK(info.offerWithdrawn && !info.newer);
    // a withdrawn WINDOWS release does not take the Linux one away
    CHECK(cascade::core::parseUpdateManifest(platformAnswer(kBothPlatforms, ",\"withdrawn\":[\"0.99.118\"]"), "0.99.115", info, err, UpdatePlatform::Linux));
    CHECK(!info.offerWithdrawn && info.newer && info.version == "0.99.116");
    // the running version withdrawn is still said, with or without anything for this platform
    CHECK(cascade::core::parseUpdateManifest(platformAnswer("{}", ",\"withdrawn\":[\"0.99.115\"]"), "0.99.115", info, err, UpdatePlatform::Linux));
    CHECK(info.runningWithdrawn && !info.newer);
}

void testDownloadRefusesWithoutAnUpdate() {
    // downloadUpdate is public, so it re-checks rather than trusting that its
    // caller went through parseUpdateManifest.
    UpdateInfo info;
    std::string path;
    std::string err;
    CHECK(!cascade::core::downloadUpdate(info, path, err));  // newer == false
    CHECK(path.empty());

    info.newer = true;
    info.version = "0.56.0";
    info.url = "https://example.com/x.exe";
    info.sha256 = "393e5fd91b7b2292611c52af7e9f2db1e2c730d78f1639adefceaf0fb5cca0ea";
    CHECK(!cascade::core::downloadUpdate(info, path, err));  // wrong host
    CHECK(path.empty());
}

void testDownloadHonoursACancelFlag() {
    // THE FAILURE THIS GUARDS. downloadUpdate went through the STATIC
    // PluginRepo::fetchVerifiedFile, which passed no cancel flag at all, so
    // nothing could reach the transfer once it started. The download future is
    // an AppWindow member and its destructor blocks until the worker returns,
    // so closing the application mid-update parked the GUI thread in
    // ~AppWindow for the rest of the download — the window gone, the process
    // still there, indistinguishable from a hang.
    //
    // A flag that is already set is refused BEFORE the connection is made,
    // which is both the honest behaviour (a cancel that arrived while this
    // thread was still setting up is still a cancel) and what makes this test
    // deterministic: no network is touched, on any machine, ever.
    UpdateInfo info;
    info.newer = true;
    info.version = "0.59.0";
    info.url = "https://foxsdr.com/download/foxsdr-setup-0.59.0.exe";
    info.sha256 = "393e5fd91b7b2292611c52af7e9f2db1e2c730d78f1639adefceaf0fb5cca0ea";

    std::atomic<float> progress{0.5f};  // a stale reading from an earlier try
    std::atomic<bool> cancel{true};
    std::string path = "stale";
    std::string err;
    const bool ok = cascade::core::downloadUpdate(info, path, err, &progress, &cancel);
    if (ok || err != "cancelled") {
        std::printf("FAIL a pre-set cancel gave ok=%d err=\"%s\"\n", ok ? 1 : 0, err.c_str());
    }
    CHECK(!ok);
    CHECK(err == "cancelled");
    CHECK(path.empty());
    // And the bar is reset rather than left showing the previous attempt's
    // half-full state, which is what a re-press would otherwise start from.
    CHECK(progress.load() == 0.0f);

    // The pair is optional, and omitting it must behave exactly as before:
    // this refusal is the version gate, unchanged.
    UpdateInfo none;
    std::string p2;
    std::string e2;
    CHECK(!cascade::core::downloadUpdate(none, p2, e2));
    CHECK(p2.empty());
}

// A STALLED CHECK, as a fake: the work blocks on a gate the test holds, which
// is what a GET stuck inside WinHttpReceiveResponse looks like from outside.
// The gate also opens by itself after kFailsafe, so the UNFIXED code - whose
// owner waits for the worker - finishes the test red instead of hanging it.
struct CheckGate {
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    std::atomic<bool> returned{false};
};
constexpr auto kFailsafe = std::chrono::milliseconds(3000);

cascade::core::UpdateCheckTask::Work gatedCheck(const std::shared_ptr<CheckGate>& g) {
    return [g]() {
        {
            std::unique_lock<std::mutex> lk(g->m);
            g->cv.wait_for(lk, kFailsafe, [&g] { return g->open; });
        }
        cascade::core::UpdateCheckOutcome o;
        o.ok = true;
        o.info.newer = true;
        o.info.version = "9.9.9";
        g->returned.store(true);
        return o;
    };
}

void openGate(CheckGate& g) {
    {
        std::lock_guard<std::mutex> lk(g.m);
        g.open = true;
    }
    g.cv.notify_all();
}

void testAStalledCheckDoesNotHoldTeardown() {
    // THE FAILURE THIS GUARDS (bug hunt 2026-09-24, updater-installer-1). The
    // once-per-launch check ran in a std::async future that was an AppWindow
    // member; that future's destructor waits for the worker, and nothing could
    // make a GET stalled in WinHTTP return early. Quitting while foxsdr.com was
    // slow therefore sat in ~AppWindow for WinHTTP's own timeouts.
    //
    // DETERMINISTIC: the worker cannot return before the test opens the gate,
    // and the test opens it only after the owner is gone - so a destructor that
    // waits for the worker is caught every time, by the failsafe's full length.
    using clock = std::chrono::steady_clock;
    const auto gate = std::make_shared<CheckGate>();
    auto t0 = clock::now();
    {
        cascade::core::UpdateCheckTask task;
        task.start(gatedCheck(gate));
        CHECK(task.running());
        t0 = clock::now();
    }  // the application quits here, with the check still stalled
    const auto heldMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count();
    const bool stillStalled = !gate->returned.load();
    std::printf("  teardown with a stalled check took %lld ms (grace %lld ms)%s\n",
                static_cast<long long>(heldMs),
                static_cast<long long>(cascade::core::UpdateCheckTask::kQuitGrace.count()),
                stillStalled ? "" : " - it waited for the worker");
    CHECK(stillStalled);
    CHECK(heldMs < 1500);
    CHECK(heldMs >= cascade::core::UpdateCheckTask::kQuitGrace.count() - 20);

    // THE ABANDONED WORKER STILL FINISHES, on its own, into its own result -
    // nothing it touches went with the owner.
    openGate(*gate);
    const auto deadline = clock::now() + std::chrono::seconds(5);
    while (!gate->returned.load() && clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(gate->returned.load());
}

void testACheckThatFinishesIsHandedOver() {
    // The ordinary path: poll() hands the outcome over exactly once and never
    // blocks while the work is still running.
    const auto gate = std::make_shared<CheckGate>();
    cascade::core::UpdateCheckTask task;
    cascade::core::UpdateCheckOutcome out;
    CHECK(!task.poll(out));  // nothing started
    task.start(gatedCheck(gate));
    CHECK(!task.poll(out));  // started, still stalled: no answer, no wait
    // A second start while one is in flight is ignored, not a second request.
    std::atomic<bool> secondRan{false};
    task.start([&secondRan] {
        secondRan.store(true);
        return cascade::core::UpdateCheckOutcome{};
    });
    openGate(*gate);
    bool got = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!got && std::chrono::steady_clock::now() < deadline) {
        got = task.poll(out);
        if (!got) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    }
    CHECK(got);
    CHECK(out.ok);
    CHECK(out.info.version == "9.9.9");
    CHECK(!task.running());
    CHECK(!task.poll(out));  // once
    CHECK(!secondRan.load());
    // Nothing running: reap is immediate and says so.
    CHECK(task.reap());
}

// --- TEAM MESSAGES (0.99.79) --------------------------------------------------------
//
// The owner (2026-10-14): "the broadcast system for the software should send the broadcast
// out even if there isn't an update; it should post to the user, then they click Seen and
// it doesn't show up again". Until 0.99.79 a broadcast rode inside the release notes and
// was shown only by the banner of an update that exists. The site now sends it as its own
// `messages` array, and these are the parser's half of that: every field, the case that
// motivated it (no update), and the answers that must be dropped without costing the
// manifest or the messages beside them.

void testTeamMessagesAreParsed() {
    const std::string m = withMessages(
        "[" + msg("k3f9x2ab", {"Server maintenance tonight.", "Back by 9."}, true, "2026-10-14") +
        "," + msg("q7w1z0cd", {"On holiday until the 20th."}, false, "2026-10-12") + "]");
    UpdateInfo info;
    std::string err;
    CHECK(cascade::core::parseUpdateManifest(m, "0.99.79", info, err));
    CHECK(err.empty());
    CHECK(info.messages.size() == 2u);
    if (info.messages.size() == 2u) {
        const TeamMessage& a = info.messages[0];
        const std::vector<std::string> aLines = {"Server maintenance tonight.", "Back by 9."};
        CHECK(a.id == "k3f9x2ab");
        CHECK(a.date == "2026-10-14");
        CHECK(a.lines == aLines);
        CHECK(a.important);
        // Order is the server's (newest first) and is kept.
        const TeamMessage& b = info.messages[1];
        const std::vector<std::string> bLines = {"On holiday until the 20th."};
        CHECK(b.id == "q7w1z0cd");
        CHECK(b.date == "2026-10-12");
        CHECK(b.lines == bLines);
        CHECK(!b.important);
    }

    // A service older than site 2.77.0 sends no such field, and an empty array is none:
    // both are an ordinary manifest.
    CHECK(cascade::core::parseUpdateManifest(manifest(), "0.50.0", info, err));
    CHECK(info.messages.empty());
    CHECK(cascade::core::parseUpdateManifest(withMessages("[]"), "0.99.79", info, err));
    CHECK(info.messages.empty());
}

void testAMessageIsParsedWhenThereIsNoUpdate() {
    // THE MOTIVATING BOUNDARY. A copy on the newest version is told "no update", and the
    // message must come through anyway - that is the whole request. Older than the running
    // build, the same build, and newer: the messages are the same in all three.
    const std::string one = "[" + msg("k3f9x2ab", {"Away until the 20th."}) + "]";
    struct Case {
        const char* offered;
        bool newer;
    };
    const Case cases[] = {{"0.56.0", false}, {"0.99.79", false}, {"99.0.0", true}};
    for (const Case& c : cases) {
        UpdateInfo info;
        std::string err;
        CHECK(cascade::core::parseUpdateManifest(withMessages(one, c.offered), "0.99.79", info,
                                                 err));
        if (info.newer != c.newer) {
            std::printf("FAIL offered %s against 0.99.79: newer=%d\n", c.offered,
                        info.newer ? 1 : 0);
        }
        CHECK(info.newer == c.newer);
        CHECK(info.messages.size() == 1u);
        // An "important" message is not a "critical" update: the two are separate, and a
        // message must not make an up-to-date copy read as one that needs replacing.
        CHECK(!info.critical);
    }

    // ...and an important one on a copy with nothing to update does not make it critical.
    UpdateInfo info;
    std::string err;
    CHECK(cascade::core::parseUpdateManifest(
        withMessages("[" + msg("imp1", {"Do not update yet."}, true) + "]", "0.99.79"),
        "0.99.79", info, err));
    CHECK(info.messages.size() == 1u && info.messages[0].important);
    CHECK(!info.newer);
    CHECK(!info.critical);
}

void testMalformedMessagesAreDroppedAndTheirNeighboursKept() {
    // Each of these is dropped ALONE - the manifest and the good messages around them
    // survive, the policy malformed notes already follow.
    const std::string longId(41, 'a');
    const std::string m = withMessages(
        "[" + msg("ok1", {"first"}) +                                  //
        ",{\"date\":\"2026-10-14\",\"lines\":[\"no id\"]}" +           // no id
        ",{\"id\":\"emptylines\",\"lines\":[]}" +                      // empty lines
        ",{\"id\":\"nolines\"}" +                                      // no lines at all
        ",{\"id\":\"blank\",\"lines\":[\"\",\"\"]}" +                  // only blank lines
        ",{\"id\":\"nonstr\",\"lines\":[1,null,{},[]]}" +              // no string among them
        ",{\"id\":\"a/b\",\"lines\":[\"slash\"]}" +                    // id with a slash
        ",{\"id\":\"a.b\",\"lines\":[\"dot\"]}" +                      // id with a dot
        ",{\"id\":\"..\",\"lines\":[\"dots\"]}" +                      // the parent directory
        ",{\"id\":\"a b\",\"lines\":[\"space\"]}" +                    // id with a space
        ",{\"id\":\"\",\"lines\":[\"empty id\"]}" +                    // empty id
        ",{\"id\":\"" + longId + "\",\"lines\":[\"long id\"]}" +       // 41 characters
        ",\"not an object\",7,null,[]," +                              // not objects
        "{\"id\":\"mixed\",\"lines\":[\"one\",5,null,\"\",\"two\"]}," + // strings kept
        msg("ok2", {"second"}) + "]");
    UpdateInfo info;
    std::string err;
    bool threw = false;
    bool ok = false;
    try {
        ok = cascade::core::parseUpdateManifest(m, "0.99.79", info, err);
    } catch (...) {
        threw = true;
    }
    CHECK(!threw);
    CHECK(ok);
    const std::vector<std::string> wantIds = {"ok1", "mixed", "ok2"};
    if (idsOf(info) != wantIds) {
        std::printf("FAIL kept %zu messages, ids:", info.messages.size());
        for (const std::string& id : idsOf(info)) { std::printf(" %s", id.c_str()); }
        std::printf("\n");
    }
    CHECK(idsOf(info) == wantIds);
    if (info.messages.size() == 3u) {
        // Only the strings of a mixed list, and not the blank one.
        const std::vector<std::string> mixed = {"one", "two"};
        CHECK(info.messages[1].lines == mixed);
    }
}

void testTeamMessageBounds() {
    using cascade::core::kMaxTeamMessageDateBytes;
    using cascade::core::kMaxTeamMessageLineBytes;
    using cascade::core::kMaxTeamMessageLines;
    using cascade::core::kMaxTeamMessages;
    CHECK(kMaxTeamMessages == 10u);
    CHECK(kMaxTeamMessageLines == 20u);
    CHECK(kMaxTeamMessageLineBytes == 1000u);
    CHECK(kMaxTeamMessageDateBytes == 32u);

    UpdateInfo info;
    std::string err;

    // ELEVEN messages keep TEN, the first ten.
    {
        std::string arr = "[";
        for (int i = 0; i < 11; ++i) {
            if (i != 0) { arr += ","; }
            arr += msg("m" + std::to_string(i), {"line"});
        }
        arr += "]";
        CHECK(cascade::core::parseUpdateManifest(withMessages(arr), "0.99.79", info, err));
        CHECK(info.messages.size() == kMaxTeamMessages);
        if (info.messages.size() == kMaxTeamMessages) {
            CHECK(info.messages.front().id == "m0");
            CHECK(info.messages.back().id == "m9");
        }
    }
    // The ten are the first ten USABLE ones: a malformed entry does not use up a place.
    {
        std::string arr = "[{\"id\":\"bad/1\",\"lines\":[\"x\"]},{\"id\":\"bad2\",\"lines\":[]}";
        for (int i = 0; i < 10; ++i) { arr += "," + msg("g" + std::to_string(i), {"line"}); }
        arr += "]";
        CHECK(cascade::core::parseUpdateManifest(withMessages(arr), "0.99.79", info, err));
        CHECK(info.messages.size() == kMaxTeamMessages);
        if (info.messages.size() == kMaxTeamMessages) { CHECK(info.messages.back().id == "g9"); }
    }

    // TWENTY-FIVE lines keep TWENTY, the first twenty.
    {
        std::vector<std::string> lines;
        for (int i = 0; i < 25; ++i) { lines.push_back("line " + std::to_string(i)); }
        CHECK(cascade::core::parseUpdateManifest(
            withMessages("[" + msg("many", lines) + "]"), "0.99.79", info, err));
        CHECK(info.messages.size() == 1u);
        if (info.messages.size() == 1u) {
            CHECK(info.messages[0].lines.size() == kMaxTeamMessageLines);
            if (info.messages[0].lines.size() == kMaxTeamMessageLines) {
                CHECK(info.messages[0].lines.front() == "line 0");
                CHECK(info.messages[0].lines.back() == "line 19");
            }
        }
    }

    // A LINE IS CLIPPED TO 1000 BYTES, on a UTF-8 boundary.
    {
        const std::string exact(1000, 'x');
        const std::string over(3000, 'y');
        // 998 ASCII bytes + a two-byte letter: exactly 1000, nothing to clip.
        const std::string twoByteFits = std::string(998, 'a') + "\xC3\xA9";
        // 999 ASCII bytes + a three-byte euro sign: 1002 bytes, and byte 1000 is in the
        // middle of the euro, so the whole character goes and 999 bytes remain.
        const std::string euroStraddles = std::string(999, 'b') + "\xE2\x82\xAC";
        // A line of two-byte letters, 1200 bytes: clipped to 1000 (500 letters) and not 999.
        std::string accents;
        for (int i = 0; i < 600; ++i) { accents += "\xC3\xA9"; }
        CHECK(cascade::core::parseUpdateManifest(
            withMessages("[" + msg("clip", {exact, over, twoByteFits, euroStraddles, accents}) +
                         "]"),
            "0.99.79", info, err));
        CHECK(info.messages.size() == 1u);
        if (info.messages.size() == 1u && info.messages[0].lines.size() == 5u) {
            const std::vector<std::string>& l = info.messages[0].lines;
            CHECK(l[0] == exact);
            CHECK(l[1].size() == kMaxTeamMessageLineBytes);
            CHECK(l[1] == std::string(1000, 'y'));
            CHECK(l[2] == twoByteFits);
            CHECK(l[3] == std::string(999, 'b'));
            CHECK(l[4].size() == 1000u);
            // No lead byte without its continuation: the clip never leaves half a letter.
            CHECK(l[4].size() % 2 == 0 && l[4].compare(l[4].size() - 2, 2, "\xC3\xA9") == 0);
        } else {
            std::printf("FAIL the clipped message did not come back with five lines\n");
            CHECK(false);
        }
    }

    // THE DATE is informational and clipped to 32 bytes.
    {
        const std::string longDate(60, '2');
        CHECK(cascade::core::parseUpdateManifest(
            withMessages("[" + msg("dated", {"line"}, false, longDate) + "]"), "0.99.79", info,
            err));
        CHECK(info.messages.size() == 1u);
        if (info.messages.size() == 1u) {
            CHECK(info.messages[0].date == std::string(kMaxTeamMessageDateBytes, '2'));
        }
    }
}

// ---- THE SAME MESSAGE IN OTHER LANGUAGES (`tr`, site 2.134.0; lane BL2, 0.99.121) ----------------------------------------------------------------------------------
// The owner's order (11 Dec 2026): "each lang get the broadcast in its own langs". The answer carries every language's lines in one optional member beside `lines`; the copy picks its
// own and SENDS NOTHING NEW. Like the rest of the messages, `tr` is data from a service over the network: kept or dropped one piece at a time, bounded, and never a reason to refuse the
// answer or lose the message.

// One message object whose "tr" value is `trJson` verbatim (an empty `trJson` leaves the member out).
std::string msgWithTr(const std::string& id, const std::vector<std::string>& lines, const std::string& trJson) {
    std::string out = msg(id, lines);
    if (!trJson.empty()) { out.insert(out.size() - 1, ",\"tr\":" + trJson); }
    return out;
}

std::string jstr(const std::string& s) { return "\"" + jsonEscaped(s) + "\""; }

// A "tr" object from (code, lines) pairs.
std::string trObject(const std::vector<std::pair<std::string, std::vector<std::string>>>& langs) {
    std::string out = "{";
    for (std::size_t i = 0; i < langs.size(); ++i) {
        if (i != 0) { out += ","; }
        out += jstr(langs[i].first) + ":[";
        for (std::size_t j = 0; j < langs[i].second.size(); ++j) {
            if (j != 0) { out += ","; }
            out += jstr(langs[i].second[j]);
        }
        out += "]";
    }
    return out + "}";
}

void testTranslationsAreParsed() {
    UpdateInfo info;
    std::string err;
    const std::string m = withMessages("[" + msgWithTr("k3f9x2ab", {"Server maintenance tonight.", "Back by 9."},
                                                       trObject({{"de", {"Wartung heute Nacht.", "Um 9 zurueck."}}, {"ja", {"\xE3\x83\xA1\xE3\x83\xB3\xE3\x83\x86"}}})) +
                                       "," + msg("q7w1z0cd", {"No translation here."}) + "]");
    CHECK(cascade::core::parseUpdateManifest(m, "0.99.121", info, err));
    CHECK(info.messages.size() == 2u);
    if (info.messages.size() != 2u) { return; }
    const TeamMessage& a = info.messages[0];
    const std::vector<std::string> enLines = {"Server maintenance tonight.", "Back by 9."};
    CHECK(a.lines == enLines);   // `lines` is untouched: it is the fallback and what every older copy shows
    CHECK(a.translations.size() == 2u);
    if (a.translations.size() == 2u) {
        const std::vector<std::string> de = {"Wartung heute Nacht.", "Um 9 zurueck."};
        const std::vector<std::string> ja = {"\xE3\x83\xA1\xE3\x83\xB3\xE3\x83\x86"};
        CHECK(a.translations.at("de") == de);
        CHECK(a.translations.at("ja") == ja);
    }
    // A broadcast nobody translated has none (the member is simply absent).
    CHECK(info.messages[1].translations.empty());
}

void testTranslationBounds() {
    using cascade::core::kMaxTeamMessageLanguages;
    using cascade::core::kMaxLanguageCodeBytes;
    using cascade::core::kMaxTeamMessageLineBytes;
    using cascade::core::kMaxTeamMessageLines;
    CHECK(kMaxTeamMessageLanguages == 40u);
    CHECK(kMaxLanguageCodeBytes == 12u);
    UpdateInfo info;
    std::string err;

    // FORTY-FIVE languages keep FORTY (the first forty, in the order the object is read).
    {
        std::vector<std::pair<std::string, std::vector<std::string>>> langs;
        for (int i = 0; i < 45; ++i) { langs.push_back({"l" + std::string(i < 10 ? "0" : "") + std::to_string(i), {"text"}}); }
        CHECK(cascade::core::parseUpdateManifest(withMessages("[" + msgWithTr("many", {"en"}, trObject(langs)) + "]"), "0.99.121", info, err));
        CHECK(info.messages.size() == 1u);
        if (info.messages.size() == 1u) {
            CHECK(info.messages[0].translations.size() == kMaxTeamMessageLanguages);
            CHECK(info.messages[0].translations.count("l00") == 1u);
            CHECK(info.messages[0].translations.count("l39") == 1u);
            CHECK(info.messages[0].translations.count("l40") == 0u);
        }
    }
    // Entries that are not kept do not use up one of the forty places: three unusable ones, then forty-five good ones keep forty.
    {
        std::vector<std::pair<std::string, std::vector<std::string>>> langs;
        for (int i = 0; i < 3; ++i) { langs.push_back({"a" + std::to_string(i), {}}); }
        for (int i = 0; i < 45; ++i) { langs.push_back({"b" + std::string(i < 10 ? "0" : "") + std::to_string(i), {"text"}}); }
        CHECK(cascade::core::parseUpdateManifest(withMessages("[" + msgWithTr("many2", {"en"}, trObject(langs)) + "]"), "0.99.121", info, err));
        CHECK(info.messages.size() == 1u);
        if (info.messages.size() == 1u) {
            CHECK(info.messages[0].translations.size() == kMaxTeamMessageLanguages);
            CHECK(info.messages[0].translations.count("b39") == 1u);
            CHECK(info.messages[0].translations.count("a0") == 0u);
        }
    }
    // EACH LANGUAGE'S LINES: twenty-five keep twenty; a line is clipped to 1000 bytes on a UTF-8 boundary; a blank line and a non-string are skipped.
    {
        std::vector<std::string> lines;
        for (int i = 0; i < 25; ++i) { lines.push_back("line " + std::to_string(i)); }
        const std::string euroStraddles = std::string(999, 'b') + "\xE2\x82\xAC";
        const std::string over(3000, 'y');
        std::string deArr = "[";
        for (std::size_t i = 0; i < lines.size(); ++i) { deArr += (i != 0 ? "," : "") + jstr(lines[i]); }
        deArr += "]";
        const std::string trJson = "{\"de\":" + deArr + ",\"fr\":[" + jstr(euroStraddles) + "," + jstr(over) + ",\"\",5,null,\"ok\"]}";
        CHECK(cascade::core::parseUpdateManifest(withMessages("[" + msgWithTr("lines", {"en"}, trJson) + "]"), "0.99.121", info, err));
        CHECK(info.messages.size() == 1u);
        if (info.messages.size() == 1u) {
            const auto& t = info.messages[0].translations;
            CHECK(t.count("de") == 1u && t.count("fr") == 1u);
            if (t.count("de") == 1u) {
                CHECK(t.at("de").size() == kMaxTeamMessageLines);
                CHECK(t.at("de").front() == "line 0" && t.at("de").back() == "line 19");
            }
            if (t.count("fr") == 1u) {
                const std::vector<std::string>& fr = t.at("fr");
                CHECK(fr.size() == 3u);   // the clipped euro line, the clipped long line, "ok"
                if (fr.size() == 3u) {
                    CHECK(fr[0] == std::string(999, 'b'));   // byte 1000 is inside the euro sign: the whole character goes
                    CHECK(fr[1] == std::string(kMaxTeamMessageLineBytes, 'y'));
                    CHECK(fr[2] == "ok");
                }
            }
        }
    }
}

void testABadKeyOrValueIsDroppedAlone() {
    UpdateInfo info;
    std::string err;
    // A key that is not a plausible language code is dropped; its good neighbours stay.
    {
        const std::string keys[] = {"", "x y", "de_DE", "a-b-c", "-de", "de-", "abcdefghijklm", "d\xC3\xA9", "de/../x", "de\"", "zh-CN verylong"};
        for (const std::string& bad : keys) {
            const std::string tr = "{" + jstr(bad) + ":[\"bad\"],\"de\":[\"gut\"],\"pt-BR\":[\"bom\"],\"abcdefghijkl\":[\"twelve\"]}";
            bool threw = false;
            bool ok = false;
            try {
                ok = cascade::core::parseUpdateManifest(withMessages("[" + msgWithTr("keys", {"en"}, tr) + "]"), "0.99.121", info, err);
            } catch (...) { threw = true; }
            CHECK(!threw);
            CHECK(ok);
            CHECK(info.messages.size() == 1u);
            if (info.messages.size() != 1u) { continue; }
            const auto& t = info.messages[0].translations;
            if (t.count(bad) != 0u || t.count("de") != 1u || t.count("pt-BR") != 1u || t.count("abcdefghijkl") != 1u || t.size() != 3u) {
                std::printf("FAIL the key %s was not dropped alone (kept %zu)\n", jstr(bad).c_str(), t.size());
            }
            CHECK(t.count(bad) == 0u);
            CHECK(t.count("de") == 1u && t.count("pt-BR") == 1u && t.count("abcdefghijkl") == 1u);
            CHECK(t.size() == 3u);
        }
    }
    // A value that is not a list with a line in it is dropped alone.
    {
        const std::string tr =
            "{\"es\":\"text\",\"fr\":5,\"it\":null,\"ko\":{\"a\":1},\"ja\":[1,2],\"lt\":[],\"lv\":[\"\",\"\"],\"nl\":[\"ok\"]}";
        bool threw = false;
        bool ok = false;
        try {
            ok = cascade::core::parseUpdateManifest(withMessages("[" + msgWithTr("vals", {"en"}, tr) + "]"), "0.99.121", info, err);
        } catch (...) { threw = true; }
        CHECK(!threw);
        CHECK(ok);
        CHECK(info.messages.size() == 1u);
        if (info.messages.size() == 1u) {
            const auto& t = info.messages[0].translations;
            CHECK(t.size() == 1u);
            CHECK(t.count("nl") == 1u);
        }
    }
    // A `tr` that is not an object is ignored: the message stands with its English, the answer is not refused.
    {
        const char* const shapes[] = {"[\"de\"]", "\"de\"", "5", "null", "true", "[]", "[{\"de\":[\"x\"]}]"};
        for (const char* s : shapes) {
            bool threw = false;
            bool ok = false;
            try {
                ok = cascade::core::parseUpdateManifest(withMessages("[" + msgWithTr("shape", {"English line"}, s) + "]"), "0.99.121", info, err);
            } catch (...) { threw = true; }
            if (threw) { std::printf("FAIL parseUpdateManifest threw on tr: %s\n", s); }
            CHECK(!threw);
            CHECK(ok);
            CHECK(info.messages.size() == 1u);
            if (info.messages.size() == 1u) {
                CHECK(info.messages[0].translations.empty());
                const std::vector<std::string> en = {"English line"};
                CHECK(info.messages[0].lines == en);
            }
        }
    }
    // A translation never rescues a message with no English line (the message is dropped as before), and never costs the one beside it.
    {
        const std::string both = "[" + msgWithTr("noeng", {}, trObject({{"de", {"x"}}})) + "," + msgWithTr("fine", {"English"}, trObject({{"de", {"y"}}})) + "]";
        CHECK(cascade::core::parseUpdateManifest(withMessages(both), "0.99.121", info, err));
        CHECK(info.messages.size() == 1u);
        if (info.messages.size() == 1u) { CHECK(info.messages[0].id == "fine"); }
    }
}

void testTheCardPicksItsOwnLanguage() {
    using cascade::core::teamMessageLines;
    TeamMessage m;
    m.id = "k3f9x2ab";
    m.lines = {"English one", "English two"};
    m.translations["de"] = {"Deutsch eins"};
    m.translations["pt-BR"] = {"Brasil um", "Brasil dois", "Brasil tres"};
    m.translations["es"] = {};            // an empty translation
    m.translations["fr"] = {"", ""};      // no usable line
    const std::vector<std::string> en = {"English one", "English two"};

    // The exact code, whole: the translation's own lines, even when it has fewer lines than the English.
    const std::vector<std::string> de = {"Deutsch eins"};
    CHECK(teamMessageLines(m, "de") == de);
    const std::vector<std::string> br = {"Brasil um", "Brasil dois", "Brasil tres"};
    CHECK(teamMessageLines(m, "pt-BR") == br);
    // A code with no translation, an empty one and one with no usable line show the English.
    CHECK(teamMessageLines(m, "ja") == en);
    CHECK(teamMessageLines(m, "es") == en);
    CHECK(teamMessageLines(m, "fr") == en);
    // English, and no code at all, are the English text.
    CHECK(teamMessageLines(m, "en") == en);
    CHECK(teamMessageLines(m, "") == en);
    // pt-BR and pt-PT are different languages here: no guessing between them, and no guessing from the bare language or from another case.
    CHECK(teamMessageLines(m, "pt-PT") == en);
    CHECK(teamMessageLines(m, "pt") == en);
    CHECK(teamMessageLines(m, "PT-BR") == en);
    CHECK(teamMessageLines(m, "DE") == en);
    CHECK(teamMessageLines(m, "de-AT") == en);
    // The fallback is the message's own list, not a copy.
    CHECK(&teamMessageLines(m, "ja") == &m.lines);

    // An answer with no `tr` behaves as it did: every language shows `lines`.
    TeamMessage plain;
    plain.id = "plain";
    plain.lines = {"Only English"};
    for (const char* code : {"de", "pt-BR", "en", "", "zh-CN"}) { CHECK(teamMessageLines(plain, code) == plain.lines); }

    // Parsed from an answer and picked: the whole path, with `en` never needing a key.
    UpdateInfo info;
    std::string err;
    CHECK(cascade::core::parseUpdateManifest(
        withMessages("[" + msgWithTr("m1", {"Hello", "World"}, trObject({{"de", {"Hallo", "Welt"}}, {"pt-BR", {"Ola"}}})) + "]"), "0.99.121", info, err));
    CHECK(info.messages.size() == 1u);
    if (info.messages.size() == 1u) {
        const std::vector<std::string> helloDe = {"Hallo", "Welt"};
        const std::vector<std::string> helloEn = {"Hello", "World"};
        CHECK(teamMessageLines(info.messages[0], "de") == helloDe);
        CHECK(teamMessageLines(info.messages[0], "pt-PT") == helloEn);
        CHECK(teamMessageLines(info.messages[0], "en") == helloEn);
    }
}

// NOTHING NEW IS SENT: the request is the update address, "?v=" and the running version - and "&channel=beta" for the beta channel, as it has been since 0.99.88. Nothing of the
// language rides in it (the site never learns which language a copy uses), and the function that makes it takes none.
void testTheRequestCarriesTheVersionAndNothingElse() {
    CHECK(cascade::core::updateRequestUrl("https://foxsdr.com/api/update", "0.99.121", "") == "https://foxsdr.com/api/update?v=0.99.121");
    CHECK(cascade::core::updateRequestUrl("https://foxsdr.com/api/update", "0.99.121", cascade::core::updateChannelParam("stable")) ==
          "https://foxsdr.com/api/update?v=0.99.121");
    CHECK(cascade::core::updateRequestUrl("https://foxsdr.com/api/update", "0.99.121", cascade::core::updateChannelParam("beta")) ==
          "https://foxsdr.com/api/update?v=0.99.121&channel=beta");
    const std::string url = cascade::core::updateRequestUrl("https://foxsdr.com/api/update", "0.99.121", "");
    CHECK(url.find("lang") == std::string::npos && url.find('&') == std::string::npos);
}

void testWrongTypedMessageFieldsAreNotAnError() {
    // The manifest is parsed on the check's worker thread and collected with future::get(),
    // which rethrows: nothing in "messages" may throw, whatever type it is.
    const char* const shapes[] = {
        "5", "\"text\"", "null", "true", "{\"id\":\"a\",\"lines\":[\"b\"]}",
        "[{\"id\":5,\"lines\":[\"x\"]}]",
        "[{\"id\":null,\"lines\":[\"x\"]}]",
        "[{\"id\":[\"a\"],\"lines\":[\"x\"]}]",
        "[{\"id\":\"a\",\"lines\":\"x\"}]",
        "[{\"id\":\"a\",\"lines\":{\"0\":\"x\"}}]",
        "[{\"id\":\"a\",\"lines\":null}]",
    };
    for (const char* s : shapes) {
        UpdateInfo info;
        std::string err;
        bool threw = false;
        bool ok = false;
        try {
            ok = cascade::core::parseUpdateManifest(withMessages(s), "0.99.79", info, err);
        } catch (...) {
            threw = true;
        }
        if (threw) { std::printf("FAIL parseUpdateManifest threw on messages: %s\n", s); }
        CHECK(!threw);
        // The manifest's download fields are good, so the manifest stands...
        CHECK(ok);
        // ...and none of those is a message.
        if (!info.messages.empty()) { std::printf("FAIL kept a message out of: %s\n", s); }
        CHECK(info.messages.empty());
    }

    // A wrong-typed OPTIONAL field costs only itself: the message is kept without it.
    UpdateInfo info;
    std::string err;
    bool threw = false;
    bool ok = false;
    try {
        ok = cascade::core::parseUpdateManifest(
            withMessages("[{\"id\":\"a\",\"date\":5,\"important\":\"yes\",\"lines\":[\"kept\"]},"
                         "{\"id\":\"b\",\"date\":null,\"important\":null,\"lines\":[\"kept\"]}]"),
            "0.99.79", info, err);
    } catch (...) {
        threw = true;
    }
    CHECK(!threw);
    CHECK(ok);
    CHECK(info.messages.size() == 2u);
    for (const TeamMessage& t : info.messages) {
        CHECK(t.date.empty());
        CHECK(!t.important);
    }
}

void testMessageIdGrammar() {
    using cascade::core::wellFormedMessageId;
    CHECK(wellFormedMessageId("k3f9x2ab"));  // what the server's randomID(8) makes
    CHECK(wellFormedMessageId("a"));
    CHECK(wellFormedMessageId("A-Z_0-9"));
    CHECK(wellFormedMessageId(std::string(40, 'a')));  // exactly at the bound

    const std::string hostile[] = {
        "",                       // nothing at all
        "..",                     // the parent directory
        ".",                      //
        "a/b",                    // a separator
        "a\\b",                   //
        "a.b",                    // a dot
        "a b",                    // a space
        "a\"b",                   // a quote, which would break the JSON it is written into
        "a\nb",                   // a control character
        "caf\xC3\xA9",            // a letter outside ASCII
        std::string(41, 'a'),     // one over the bound
        std::string("a\0b", 3),   // an embedded NUL
    };
    for (const std::string& id : hostile) {
        if (wellFormedMessageId(id)) {
            std::printf("FAIL wellFormedMessageId accepted \"%s\" (%zu bytes)\n", id.c_str(),
                        id.size());
        }
        CHECK(!wellFormedMessageId(id));
    }
}

void setEnvVar(const char* name, const std::string& value) {
#ifdef _WIN32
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

void testTheCannedManifestSeam() {
    // FOXSDR_FAKE_UPDATE_MANIFEST makes checkForUpdate read a file instead of the network
    // (the application's --frames runs cannot reach foxsdr.com: fetchText refuses anything
    // that is not https). The endpoint below is a `.invalid` name that can never resolve, and
    // the empty one is refused before any request: an answer that comes back is, by
    // construction, the file's.
    const fs::path dir = fs::temp_directory_path() / ("cascade-updater-fake-" +
                                                      std::to_string(TEST_GETPID()));
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path file = dir / "manifest.json";
    {
        std::ofstream f(file, std::ios::binary | std::ios::trunc);
        f << withMessages("[" + msg("k3f9x2ab", {"Canned."}, true) + "]", "0.56.0");
    }

    // Unset or empty: off.
    setEnvVar("FOXSDR_FAKE_UPDATE_MANIFEST", "");
    CHECK(!cascade::core::updateManifestFakeSet());
    UpdateInfo info;
    std::string err;
    // Off, an empty endpoint is the ordinary refusal - nothing was read from anywhere.
    CHECK(!cascade::core::checkForUpdate("", "0.99.79", "", info, err));
    CHECK(err == "no update endpoint configured");

    // Set: on, and the file's manifest is the answer.
    setEnvVar("FOXSDR_FAKE_UPDATE_MANIFEST", file.string());
    CHECK(cascade::core::updateManifestFakeSet());
    CHECK(cascade::core::checkForUpdate("https://foxsdr.invalid/api/update", "0.99.79", "", info,
                                        err));
    CHECK(err.empty());
    CHECK(!info.newer);  // 0.56.0 against 0.99.79
    CHECK(info.messages.size() == 1u);
    if (info.messages.size() == 1u) {
        CHECK(info.messages[0].id == "k3f9x2ab");
        CHECK(info.messages[0].important);
    }
    // No URL is built at all, so not even an empty endpoint matters.
    info = UpdateInfo{};
    CHECK(cascade::core::checkForUpdate("", "0.99.79", "", info, err));
    CHECK(info.messages.size() == 1u);

    // A file that is not there is an ordinary FAILED check, with its own words.
    setEnvVar("FOXSDR_FAKE_UPDATE_MANIFEST", (dir / "absent.json").string());
    CHECK(cascade::core::updateManifestFakeSet());
    CHECK(!cascade::core::checkForUpdate("https://foxsdr.invalid/api/update", "0.99.79", "",
                                         info, err));
    CHECK(err == "the canned update manifest could not be read");
    CHECK(info.messages.empty());

    // A file that is not a manifest fails the way the real answer would.
    const fs::path junk = dir / "junk.json";
    {
        std::ofstream f(junk, std::ios::binary | std::ios::trunc);
        f << "this is not json";
    }
    setEnvVar("FOXSDR_FAKE_UPDATE_MANIFEST", junk.string());
    CHECK(!cascade::core::checkForUpdate("https://foxsdr.invalid/api/update", "0.99.79", "",
                                         info, err));
    CHECK(err.find("not JSON") != std::string::npos);

    setEnvVar("FOXSDR_FAKE_UPDATE_MANIFEST", "");
    CHECK(!cascade::core::updateManifestFakeSet());
    fs::remove_all(dir, ec);
}

void testEndpointIsHttpsAndOnTheProjectsDomain() {
    // THE DEFAULT is what this asks about. The release gate's own environment (suite.bat, and every driver built on it) points FOXSDR_UPDATE_URL at the discard port
    // so that nothing leaves the machine, and updateEndpoint() honours that override while the test seams are open - so the override is set aside for the look and put
    // back, and the test no longer reads red in the one environment that is meant to be the standard one (it read red in every full-suite run since the check was written).
    const char* const kept = std::getenv("FOXSDR_UPDATE_URL");
    const bool hadOverride = kept != nullptr;
    const std::string keptValue = hadOverride ? kept : "";
    setEnvVar("FOXSDR_UPDATE_URL", "");
    const std::string url = cascade::core::updateEndpoint();
    if (hadOverride) { setEnvVar("FOXSDR_UPDATE_URL", keptValue); }
    CHECK(url.rfind("https://", 0) == 0);
    CHECK(url.find("foxsdr.com") != std::string::npos);
    std::printf("  update endpoint: %s\n", url.c_str());
}

// THE REMOTE FEATURE SWITCHES (0.99.118, the first-launch tour): the answer's "off" member names features the service has switched off. ON is shown by the member's ABSENCE (or by a list
// that does not name the feature); anything the parser cannot read as a list of words switches every switchable feature off.
void testTheAnswerSwitchesFeaturesOff() {
    // an answer with the member `member` (verbatim JSON, "" = no member at all)
    const auto parsed = [](const std::string& member) {
        std::string body = manifest();
        if (!member.empty()) { body.insert(body.size() - 1, ",\"off\":" + member); }
        UpdateInfo info;
        std::string error;
        const bool ok = cascade::core::parseUpdateManifest(body, "0.55.0", info, error);
        if (!ok) { std::printf("      refused: %s for %s\n", error.c_str(), member.c_str()); }
        CHECK(ok);   // the switch never decides whether the answer as a whole is usable
        return info;
    };
    using cascade::core::featureSwitchedOff;
    CHECK(!featureSwitchedOff(parsed(""), "tour"));                       // no member: nothing is off
    CHECK(!featureSwitchedOff(parsed("[]"), "tour"));                     // an empty list: nothing is off
    CHECK(featureSwitchedOff(parsed("[\"tour\"]"), "tour"));
    CHECK(featureSwitchedOff(parsed("[\"popup\",\"tour\"]"), "tour"));
    CHECK(!featureSwitchedOff(parsed("[\"popup\"]"), "tour"));            // an unknown word switches nothing else off
    CHECK(!featureSwitchedOff(parsed("[\"tours\",\"tou\",\"TOUR\"]"), "tour"));   // the word exactly
    // one bad entry is skipped alone: its neighbours count
    CHECK(featureSwitchedOff(parsed("[7,null,\"\",\"has space\",\"tour\"]"), "tour"));
    CHECK(parsed("[7,\"UPPER\",\"ok-word-2\",\"abcdefghijklmnopqrstuvwxy\",\"abcdefghijklmnopqrstuvwx\"]").off ==
          (std::vector<std::string>{"ok-word-2", "abcdefghijklmnopqrstuvwx"}));   // 24 characters is the longest word, 25 is dropped
    // A MEMBER THAT CANNOT BE READ AS A LIST switches off: this switch must fail towards "off"
    for (const char* bad : {"\"tour\"", "true", "1", "null", "{\"tour\":true}"}) {
        const bool off = featureSwitchedOff(parsed(bad), "tour");
        if (!off) { std::printf("      \"off\":%s did not switch the tour off\n", bad); }
        CHECK(off);
    }
    // a list longer than the service would write cannot be trusted to be whole: off
    std::string sixteen = "[", seventeen = "[";
    for (int i = 0; i < 17; ++i) {
        const std::string w = "\"w" + std::to_string(i) + "\"";
        if (i < 16) { sixteen += (i ? "," : "") + w; }
        seventeen += (i ? "," : "") + w;
    }
    sixteen += "]";
    seventeen += "]";
    CHECK(!featureSwitchedOff(parsed(sixteen), "tour"));
    CHECK(featureSwitchedOff(parsed(seventeen), "tour"));
    // a refused answer carries no switch, and parsing into a used object forgets the last one
    UpdateInfo used = parsed("[\"tour\"]");
    std::string error;
    CHECK(cascade::core::parseUpdateManifest(manifest(), "0.55.0", used, error));
    CHECK(used.off.empty() && !featureSwitchedOff(used, "tour"));
}

}  // namespace

int main() {
    testUpdateChannelParameter();
    testVersionOrdering();
    testAGoodManifestIsAccepted();
    testTheVersionDecisionIsMadeHereNotByTheServer();
    testAManifestWithoutAChecksumIsRefused();
    testAManifestPointingSomewhereElseIsRefused();
    testTheUpdateHostTestAndTheHttpClientAgreeAboutTheHost();
    testVersionGrammar();
    testAManifestWithAHostileVersionIsRefused();
    testLegitimateVersionsStillGetThrough();
    testDownloadRefusesAHostileVersion();
    testRubbishDoesNotCrashIt();
    testWrongTypedFieldsAreRefusedNotThrown();
    testNotesSurviveAndMalformedOnesAreDropped();
    testDownloadRefusesWithoutAnUpdate();
    testAWithdrawnVersionIsNotOfferedWhateverTheServerSays();
    testTheRunningVersionBeingWithdrawnIsKnownFromTheListOrTheFlag();
    testAHostileOrMalformedWithdrawnListIsKeptOneEntryAtATimeAndBounded();
    testALinuxCopyIsNotToldOfAWindowsOnlyRelease();
    testWindowsReadsOnlyTheTopLevelFields();
    testTodaysAnswerIsReadAsBeforeOnLinux();
    testAVersionsListWithNothingUsableForThisPlatformOffersNothing();
    testTheKillSwitchAppliesToThePlatformsOwnVersion();
    testDownloadHonoursACancelFlag();
    testACheckThatFinishesIsHandedOver();
    testAStalledCheckDoesNotHoldTeardown();
    testTeamMessagesAreParsed();
    testAMessageIsParsedWhenThereIsNoUpdate();
    testMalformedMessagesAreDroppedAndTheirNeighboursKept();
    testTeamMessageBounds();
    testTranslationsAreParsed();
    testTranslationBounds();
    testABadKeyOrValueIsDroppedAlone();
    testTheCardPicksItsOwnLanguage();
    testTheRequestCarriesTheVersionAndNothingElse();
    testWrongTypedMessageFieldsAreNotAnError();
    testMessageIdGrammar();
    testTheCannedManifestSeam();
    testEndpointIsHttpsAndOnTheProjectsDomain();
    testTheAnswerSwitchesFeaturesOff();
    return testSummary("test_updater");
}
