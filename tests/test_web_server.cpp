// Tests for the web server (net/web_server.hpp), driven over real HTTP against
// a real listener on loopback.
//
// WHY OVER THE WIRE RATHER THAN AGAINST THE CLASS. The bind policy is already
// unit-tested in isolation (tests/test_web_policy.cpp); what cannot be proved
// that way is that the server actually WIRES the decision to the request path —
// that a 401 really comes back without a cookie, that the cookie the login
// hands out really opens the gate, and that logging out really shuts it again.
// Those are properties of the assembled thing, and a mock would only restate
// the assumption being tested.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#define TEST_GETPID _getpid
#else
#include <sys/resource.h>
#include <unistd.h>
#define TEST_GETPID getpid
#endif

// Must match every other TU in the program that includes httplib.h on
// non-Windows (plugin_repo.cpp, crash_upload.cpp, telemetry.cpp, and
// web_server.cpp itself), or a client/server layout mismatch reproduces a
// SEGV inside ClientImpl::create_client_socket - see the comment in
// web_server.cpp for the ASan trace this was found from.
#if !defined(_WIN32)
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif
#endif
#include <httplib.h>
#include <nlohmann/json.hpp>

#include "core/app_commands.hpp"
#include "core/health_events.hpp"
#include "core/plugin_abi.h"
#include "core/plugin_ui.hpp"
#include "core/telemetry.hpp"
#include "dsp/demod.hpp"
// For kTxLicenceNotice: the page's transmit sentence is pinned against the
// desktop page's own constant rather than against a copy of the words.
#include "gui/transmit_page.hpp"
#include "engine/fox_engine_api.hpp"
#include "net/web_auth.hpp"
#include "net/web_server.hpp"
#include "test_check.hpp"

using namespace cascade::net;
namespace fs = std::filesystem;

namespace {

constexpr char kPassword[] = "a-good-long-password";

std::string realRecord() {
    PasswordRecord rec;
    std::string error;
    if (!hashPassword(kPassword, rec, error)) {
        return std::string();
    }
    return rec.serialize();
}

// Finds a port this machine will actually let us have. Fixed ports collide with
// whatever the developer already has listening and with a second copy of this
// suite; scanning avoids both without needing the policy to accept port 0.
int startOnFreePort(WebServer& server, WebServerConfig cfg, std::string& error, bool openControl = true) {
    // R1: a server with no password is read-only. The tests below that are about what a control DOES run an open server on purpose; the R1
    // tests at the end of this file pass openControl = false and prove the read-only rule itself.
    server.allowOpenControlForTests(openControl);
    for (int port = 18073; port < 18173; ++port) {
        cfg.port = port;
        if (server.start(cfg, error)) {
            return port;
        }
        // A policy refusal will fail identically on every port, so stop rather
        // than grinding through a hundred of them.
        if (!server.decision().allowed()) {
            return -1;
        }
    }
    return -1;
}

WebServerConfig loopbackConfig() {
    WebServerConfig cfg;
    cfg.enabled = true;
    cfg.bindAddress = "127.0.0.1";
    cfg.username = "admin";
    return cfg;
}

// Pulls the session token out of a Set-Cookie header.
std::string tokenFromSetCookie(const std::string& setCookie) {
    const std::string prefix = "foxsdr_session=";
    if (setCookie.rfind(prefix, 0) != 0) {
        return std::string();
    }
    const std::size_t end = setCookie.find(';');
    const std::size_t from = prefix.size();
    return setCookie.substr(from, (end == std::string::npos ? setCookie.size() : end) - from);
}

std::string loginBody(const std::string& user, const std::string& password) {
    return std::string("{\"username\":\"") + user + "\",\"password\":\"" + password + "\"}";
}

RadioStatus sampleStatus() {
    RadioStatus s;
    s.running = true;
    s.centerHz = 100000000.0;
    s.sampleRateHz = 2000000.0;
    s.vfoOffsetHz = 300000.0;
    s.bandwidthHz = 150000.0;
    s.mode = "WFM";
    s.sourceName = "SigGen";
    s.signalDb = -42.5f;
    // AWAY FROM THE DEFAULT ("nixie"), so the status assertion below proves
    // the field is SERIALISED rather than merely matching what a page with no
    // field at all would fall back to.
    s.tunerDisplayStyle = "neon";
    return s;
}

void testLoopbackWithoutPasswordServesOpenly() {
    WebServer server;
    server.setStatusProvider([]() { return sampleStatus(); });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    CHECK(server.running());
    CHECK(server.boundPort() == port);
    CHECK(!server.decision().authRequired);
    CHECK(!server.decision().reachableOffMachine);

    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    auto page = cli.Get("/");
    CHECK(static_cast<bool>(page));
    if (page) {
        CHECK(page->status == 200);
        CHECK(page->body.find("FoxSDR") != std::string::npos);
        // The strict policy the three-route split exists to allow.
        const std::string csp = page->get_header_value("Content-Security-Policy");
        CHECK(csp.find("default-src 'none'") != std::string::npos);
        CHECK(csp.find("frame-ancestors 'none'") != std::string::npos);
        CHECK(csp.find("unsafe-inline") == std::string::npos);
        CHECK(page->get_header_value("X-Content-Type-Options") == "nosniff");
    }

    auto css = cli.Get("/app.css");
    auto js = cli.Get("/app.js");
    CHECK(static_cast<bool>(css));
    CHECK(static_cast<bool>(js));
    // THE READOUT'S THREE FACES have to be IN the sheet and IN the script,
    // not only in the status payload: the style travels as a data attribute
    // and CSS is what turns it into a look, so a sheet that lost those rules
    // leaves a remote that accepts the setting and ignores it - and, like the
    // font routes above, does so silently.
    if (css) {
        CHECK(css->body.find("#freqDigits[data-style=\"neon\"]") != std::string::npos);
        CHECK(css->body.find("#freqDigits[data-style=\"plain\"]") != std::string::npos);
    }
    if (js) {
        CHECK(js->body.find("tunerDisplayStyle") != std::string::npos);
        CHECK(js->body.find("dataset.style") != std::string::npos);
    }

    // THE THREE FACES, and the policy that lets the browser fetch them.
    //
    // Both halves are asserted because BOTH fail SILENTLY. A missing route
    // gives the page a 404 it never reports; a CSP without font-src blocks the
    // fetch outright under default-src 'none', and either way the page simply
    // renders in the visitor's system font and looks almost right. Nothing goes
    // red, nothing is logged, and the only symptom is that the remote interface
    // is not lettered like the bench - which is exactly the complaint that led
    // to this being added, and would be unfindable without these four lines.
    {
        const std::string csp = page ? page->get_header_value("Content-Security-Policy") : "";
        CHECK(csp.find("font-src 'self'") != std::string::npos);
    }
    for (const char* path : {"/font/ui.ttf", "/font/legend.ttf", "/font/reading.ttf"}) {
        auto font = cli.Get(path);
        CHECK(static_cast<bool>(font));
        if (font) {
            CHECK(font->status == 200);
            // A TrueType file starts with 0x00010000; anything else means the
            // route answered with something that is not a font.
            CHECK(font->body.size() > 1024);
            CHECK(font->body.size() >= 4 && static_cast<unsigned char>(font->body[0]) == 0x00 &&
                  static_cast<unsigned char>(font->body[1]) == 0x01 &&
                  static_cast<unsigned char>(font->body[2]) == 0x00 &&
                  static_cast<unsigned char>(font->body[3]) == 0x00);
        }
    }

    // No cookie, and the API answers anyway: this binding requires no auth.
    auto status = cli.Get("/api/status");
    CHECK(static_cast<bool>(status));
    if (status) {
        CHECK(status->status == 200);
        CHECK(status->body.find("\"mode\":\"WFM\"") != std::string::npos);
        CHECK(status->body.find("\"centerHz\":1") != std::string::npos);
        // THE FREQUENCY READOUT'S FACE reaches the browser (GitHub issue #1).
        // The remote draws its own ten-digit readout, so the choice made at the
        // desk has to travel or the setting would be a desk-only preference
        // with a second, silently different readout beside it.
        CHECK(status->body.find("\"tunerDisplayStyle\":\"neon\"") != std::string::npos);
    }

    server.stop();
    CHECK(!server.running());
}

void testPasswordGateOnLoopback() {
    WebServerConfig cfg = loopbackConfig();
    cfg.passwordRecord = realRecord();
    CHECK(!cfg.passwordRecord.empty());

    WebServer server;
    server.setStatusProvider([]() { return sampleStatus(); });
    std::string error;
    const int port = startOnFreePort(server, cfg, error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    // A password is set, so it is enforced even here (policy rule 3).
    CHECK(server.decision().authRequired);

    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    // Locked without a cookie.
    auto denied = cli.Get("/api/status");
    CHECK(static_cast<bool>(denied));
    if (denied) {
        CHECK(denied->status == 401);
    }

    // A fabricated cookie must not open it.
    const httplib::Headers forgedHeaders = {{"Cookie", "foxsdr_session=not-a-real-token"}};
    auto forged = cli.Get("/api/status", forgedHeaders);
    CHECK(static_cast<bool>(forged));
    if (forged) {
        CHECK(forged->status == 401);
    }

    // The session endpoint is reachable unauthenticated and reports the truth.
    auto session = cli.Get("/api/session");
    CHECK(static_cast<bool>(session));
    if (session) {
        CHECK(session->status == 200);
        CHECK(session->body.find("\"authRequired\":true") != std::string::npos);
        CHECK(session->body.find("\"authenticated\":false") != std::string::npos);
    }

    // Wrong password. The derivation count is sampled around each of the two
    // failing logins below because the identical BODY they return is only half
    // of not distinguishing them — see the assertion after them.
    const std::uint64_t beforeBad = pbkdf2CallCount();
    auto bad = cli.Post("/api/login", loginBody("admin", "wrong-password-here"),
                        "application/json");
    const std::uint64_t badCost = pbkdf2CallCount() - beforeBad;
    CHECK(static_cast<bool>(bad));
    if (bad) {
        CHECK(bad->status == 401);
        CHECK(bad->get_header_value("Set-Cookie").empty());
    }

    // Right password, wrong user — and the message must not distinguish them.
    const std::uint64_t beforeWrongUser = pbkdf2CallCount();
    auto wrongUser = cli.Post("/api/login", loginBody("root", kPassword),
                              "application/json");
    const std::uint64_t wrongUserCost = pbkdf2CallCount() - beforeWrongUser;
    CHECK(static_cast<bool>(wrongUser));
    if (wrongUser) {
        CHECK(wrongUser->status == 401);
        CHECK(bad && wrongUser->body == bad->body);
    }

    // The wrong user name must cost the same NUMBER of key derivations as the
    // wrong password, or the two cases tell themselves apart by TIMING and the
    // shared message above buys nothing. verifyLogin() guarantees this and is
    // tested directly in test_web_auth.cpp — what is pinned HERE is that the
    // HTTP handler actually CALLS it: reverting this route to the short-
    // circuiting `user == expectedUser && verifyPassword(...)` spelling leaves
    // every other assertion in this suite green and drops this one to zero.
    // Counted, not timed, so a loaded machine cannot make it flake; the client
    // is synchronous and single-threaded, so each Post's derivation has landed
    // before the sample after it is taken.
    CHECK(badCost == 1u);
    CHECK(wrongUserCost == badCost);

    // A form-encoded post is refused before any password work happens (CSRF).
    auto wrongType = cli.Post("/api/login", "username=admin&password=x",
                              "application/x-www-form-urlencoded");
    CHECK(static_cast<bool>(wrongType));
    if (wrongType) {
        CHECK(wrongType->status == 415);
    }

    // Correct credentials.
    auto ok = cli.Post("/api/login", loginBody("admin", kPassword), "application/json");
    CHECK(static_cast<bool>(ok));
    std::string token;
    if (ok) {
        CHECK(ok->status == 200);
        token = tokenFromSetCookie(ok->get_header_value("Set-Cookie"));
        CHECK(!token.empty());
        // The cookie must carry the flags that make it hard to steal or
        // replay from another origin.
        const std::string cookie = ok->get_header_value("Set-Cookie");
        CHECK(cookie.find("HttpOnly") != std::string::npos);
        CHECK(cookie.find("SameSite=Strict") != std::string::npos);
    }
    CHECK(server.sessionCount() == 1);

    const httplib::Headers authed = {{"Cookie", "foxsdr_session=" + token}};

    auto allowed = cli.Get("/api/status", authed);
    CHECK(static_cast<bool>(allowed));
    if (allowed) {
        CHECK(allowed->status == 200);
        CHECK(allowed->body.find("\"sourceName\":\"SigGen\"") != std::string::npos);
    }

    // Logging out closes it again. The cookie must be sent WITH the logout, or
    // the server has no token to revoke — the browser client does this through
    // credentials:'same-origin', and omitting it here originally made this
    // assertion fail against a server that was behaving correctly.
    auto out = cli.Post("/api/logout", authed, "", "application/json");
    CHECK(static_cast<bool>(out));
    if (out) {
        CHECK(out->status == 200);
    }
    auto afterLogout = cli.Get("/api/status", authed);
    CHECK(static_cast<bool>(afterLogout));
    if (afterLogout) {
        // The token was revoked server-side, so presenting it again fails even
        // though the client still holds the string.
        CHECK(afterLogout->status == 401);
    }

    server.stop();
}

void testLoginThrottleOverHttp() {
    WebServerConfig cfg = loopbackConfig();
    cfg.passwordRecord = realRecord();

    WebServer server;
    std::string error;
    const int port = startOnFreePort(server, cfg, error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }

    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    for (std::size_t i = 0; i < kMaxLoginAttempts; ++i) {
        auto r = cli.Post("/api/login", loginBody("admin", "definitely-wrong"),
                          "application/json");
        CHECK(static_cast<bool>(r));
        if (r) {
            CHECK(r->status == 401);
        }
    }
    // The next attempt is refused before the password is even checked.
    auto blocked = cli.Post("/api/login", loginBody("admin", "definitely-wrong"),
                            "application/json");
    CHECK(static_cast<bool>(blocked));
    if (blocked) {
        CHECK(blocked->status == 429);
        CHECK(!blocked->get_header_value("Retry-After").empty());
    }
    // Even the CORRECT password is refused while the client is throttled —
    // otherwise the limit would only slow down an attacker who never guesses
    // right, which is not the interesting case.
    auto correctButBlocked =
        cli.Post("/api/login", loginBody("admin", kPassword), "application/json");
    CHECK(static_cast<bool>(correctButBlocked));
    if (correctButBlocked) {
        CHECK(correctButBlocked->status == 429);
    }

    server.stop();
}

void testSessionExpiresOnTheInjectedClock() {
    WebServerConfig cfg = loopbackConfig();
    cfg.passwordRecord = realRecord();

    std::atomic<std::int64_t> fakeNow{1000};
    WebServer server;
    CHECK(server.setClock([&fakeNow]() { return fakeNow.load(); }));

    std::string error;
    const int port = startOnFreePort(server, cfg, error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }

    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    auto ok = cli.Post("/api/login", loginBody("admin", kPassword), "application/json");
    CHECK(static_cast<bool>(ok));
    std::string token;
    if (ok) {
        CHECK(ok->status == 200);
        token = tokenFromSetCookie(ok->get_header_value("Set-Cookie"));
    }
    const httplib::Headers authed = {{"Cookie", "foxsdr_session=" + token}};

    auto before = cli.Get("/api/status", authed);
    CHECK(static_cast<bool>(before));
    if (before) {
        CHECK(before->status == 200);
    }

    // Step past the session lifetime.
    fakeNow.store(1000 + kSessionTtlSeconds);

    auto after = cli.Get("/api/status", authed);
    CHECK(static_cast<bool>(after));
    if (after) {
        CHECK(after->status == 401);
    }

    server.stop();
}

void testOffMachineBindWithoutPasswordNeverListens() {
    WebServerConfig cfg = loopbackConfig();
    cfg.bindAddress = "0.0.0.0";  // no password set

    WebServer server;
    std::string error;
    const int port = startOnFreePort(server, cfg, error);
    CHECK(port < 0);
    CHECK(!server.running());
    CHECK(server.boundPort() == -1);
    CHECK(!error.empty());
    CHECK(server.decision().verdict == BindVerdict::RefusedPasswordRequired);
    // The refusal must be the POLICY's, not a failed bind — the distinction
    // the header promises callers can make.
    CHECK(!server.decision().allowed());
}

// --- THE ENGINE SESSION (stage 5d) ------------------------------------------
//
// The server speaks to the engine through ONE session it opens when it has bound and closes when it stops (net/web_session.hpp). The engine's
// side is stood in here by a stub that RECORDS what the server does with it, so these tests hold what is the SERVER'S: the route's order of
// business (auth, content type, strict parse, the 409 gate, the hand-over), the heartbeat from the status route and from nothing else, the
// session's open and close. What the engine does with the commands - the profile, the key rules, the pass - is held by
// tests/test_engine_api_05a.cpp, test_remote_control_pull.cpp and test_remote_key_release.cpp against the real thing.

struct SessionLog {
    std::mutex m;
    std::atomic<int> opened{0};
    std::atomic<int> closed{0};
    std::atomic<int> heartbeats{0};
    std::atomic<int> polls{0};
    std::atomic<int> contexts{0};
    std::vector<std::string> labels;                                              // under m
    std::vector<std::vector<cascade::core::cmd::QueuedCommand>> batches;          // under m: one entry per submit, in order
    // What the stub gives back. Set before the server starts.
    std::vector<std::uint64_t> ids{11, 22, 33};   // the ids behind the bookmark rows
    double scanStartHz = 144.0e6, scanStopHz = 146.0e6, scanStepHz = 12.5e3;
    bool contextWorks = true;
    bool refuseOpen = false;                       // the engine has no session to give
    std::atomic<const char*> refusal{""};          // changeRefusal for the owner's page ("" = transmit closed); set by a test while the server runs
    std::atomic<const char*> listenerRefusal{""};  // ...and for a listener's
    std::atomic<int> listenerBatches{0};
    int takes = -1;                                // how many commands submit reports taken; -1: all of them
    // THE STREAMS (stage 5e): the page's spectrum and audio are read through the session. The stub answers from what a test sets.
    std::function<bool(SpectrumSnapshot&)> spectrum;   // set before the server starts; called with the cursor in io.seq
    std::vector<std::uint64_t> spectrumSince;          // under m: the cursor of every readSpectrum, in order
    AudioRing audio;                                   // what readAudio serves (a test writes it); one leading frame, as the table has
    std::vector<std::uint64_t> audioCursors;           // under m: the cursor each readAudio was called with, in order
    std::atomic<int> audioReads{0};
    bool audioRefused = false;                         // readAudio answers negative (the engine will not serve it)
    SessionLog() {
        const float lead = 0.0f;
        audio.write(&lead, 1);
    }

    std::size_t batchCount() {
        std::lock_guard<std::mutex> lk(m);
        return batches.size();
    }
    std::vector<cascade::core::cmd::QueuedCommand> batch(std::size_t i) {
        std::lock_guard<std::mutex> lk(m);
        return i < batches.size() ? batches[i] : std::vector<cascade::core::cmd::QueuedCommand>{};
    }
    std::vector<std::uint32_t> opsOf(std::size_t i) {
        std::vector<std::uint32_t> ops;
        for (const auto& q : batch(i)) { ops.push_back(q.c.op); }
        return ops;
    }
};

class StubSession final : public WebSession {
public:
    explicit StubSession(std::shared_ptr<SessionLog> log) : log_(std::move(log)) {}
    ~StubSession() override { log_->closed.fetch_add(1); }
    void heartbeat() override { log_->heartbeats.fetch_add(1); }
    bool context(bool bookmarkIds, bool scanRange, WebControlContext& out) override {
        log_->contexts.fetch_add(1);
        if (!log_->contextWorks) { return false; }
        if (bookmarkIds) { out.bookmarkIdByRow = log_->ids; }
        if (scanRange) {
            out.scanStartHz = log_->scanStartHz;
            out.scanStopHz = log_->scanStopHz;
            out.scanStepHz = log_->scanStepHz;
        }
        return true;
    }
    int submit(const std::vector<cascade::core::cmd::QueuedCommand>& commands) override {
        std::lock_guard<std::mutex> lk(log_->m);
        log_->batches.push_back(commands);
        return log_->takes < 0 ? static_cast<int>(commands.size()) : log_->takes;
    }
    const char* changeRefusal(bool listener) override { return listener ? log_->listenerRefusal : log_->refusal; }
    int submitListener(const std::vector<cascade::core::cmd::QueuedCommand>& commands) override {
        log_->listenerBatches.fetch_add(1);
        return submit(commands);
    }
    int pollResults(std::vector<FoxCommandResult>*) override {
        log_->polls.fetch_add(1);
        return 0;
    }
    bool readSpectrum(SpectrumSnapshot& io) override {
        {
            std::lock_guard<std::mutex> lk(log_->m);
            log_->spectrumSince.push_back(io.seq);
        }
        return log_->spectrum ? log_->spectrum(io) : false;
    }
    int readAudio(std::uint64_t* cursor, float* out, std::size_t cap, std::uint64_t* dropped) override {
        log_->audioReads.fetch_add(1);
        if (log_->audioRefused) { return -1; }
        {
            std::lock_guard<std::mutex> lk(log_->m);
            log_->audioCursors.push_back(*cursor);
        }
        if (*cursor == 0) {  // join LIVE, as the table does: nothing copied, the cursor set to the present
            *cursor = log_->audio.written();
            return 0;
        }
        std::uint64_t d = 0;
        const std::size_t n = log_->audio.read(*cursor, out, cap, d);
        if (dropped != nullptr) { *dropped = d; }
        return static_cast<int>(n);
    }

private:
    std::shared_ptr<SessionLog> log_;
};

// The opener a server is given: counts the session it opens (and the label), refuses when told to.
WebSessionOpener stubOpener(const std::shared_ptr<SessionLog>& log) {
    return [log](const std::string& label) -> std::unique_ptr<WebSession> {
        if (log->refuseOpen) { return nullptr; }
        log->opened.fetch_add(1);
        {
            std::lock_guard<std::mutex> lk(log->m);
            log->labels.push_back(label);
        }
        return std::make_unique<StubSession>(log);
    };
}

void testSpectrumEndpoint() {
    WebServer server;
    // The engine's session reports a fresh frame once, then nothing newer - the contract of the table's read_spectrum (a cursor at or past
    // the newest frame is "no change"). Since stage 5e the page's frame is read through the session, whatever the window is doing.
    auto log = std::make_shared<SessionLog>();
    log->spectrum = [](SpectrumSnapshot& inOut) {
        if (inOut.seq >= 7) {
            return false;
        }
        inOut.seq = 7;
        inOut.centerHz = 100000000.0;
        inOut.spanHz = 2000000.0;
        inOut.dbBins.assign(8, kSpectrumDbMax);   // full scale
        inOut.dbBins[0] = kSpectrumDbMin;         // and one at the floor
        return true;
    };
    CHECK(server.setSessionOpener(stubOpener(log)));

    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    auto fresh = cli.Get("/api/spectrum?since=0");
    CHECK(static_cast<bool>(fresh));
    if (fresh) {
        CHECK(fresh->status == 200);
        CHECK(fresh->body.find("\"fresh\":true") != std::string::npos);
        CHECK(fresh->body.find("\"seq\":7") != std::string::npos);
        CHECK(fresh->body.find("\"bins\":") != std::string::npos);
        // 8 bins: floor then seven at full scale -> 0x00 then 7 x 0xFF.
        std::vector<std::uint8_t> expected(8, 0xFF);
        expected[0] = 0x00;
        CHECK(fresh->body.find(base64Encode(expected)) != std::string::npos);
    }

    // Asking again with the cursor the server just handed back yields no frame.
    auto stale = cli.Get("/api/spectrum?since=7");
    CHECK(static_cast<bool>(stale));
    if (stale) {
        CHECK(stale->status == 200);
        CHECK(stale->body.find("\"fresh\":false") != std::string::npos);
        CHECK(stale->body.find("\"bins\":") == std::string::npos);
    }

    // A nonsense cursor must not throw out of the handler.
    auto junk = cli.Get("/api/spectrum?since=not-a-number");
    CHECK(static_cast<bool>(junk));
    if (junk) {
        CHECK(junk->status == 200);
    }

    server.stop();
}

void testAServedSpectrumFrameIsAStageOfTheSession() {
    // THE USAGE RECORD (field-early-warning): a session that is used through the web interface
    // reaches the output when a browser is served a spectrum picture - `reached.webspectrum`, once a
    // session. A poll that has nothing new for the browser (a stale cursor) is not "served".
    namespace health = cascade::core::health;
    auto g = health::globalLedger();
    g->reset();
    health::resetReachedForTest();
    g->arm("", cascade::core::newInstallId(), false);
    WebServer server;
    // (Since stage 5e the page's frame is read through the engine's session: the stand-in session reports one frame, then nothing newer.)
    auto log = std::make_shared<SessionLog>();
    log->spectrum = [](SpectrumSnapshot& inOut) {
        if (inOut.seq >= 7) {
            return false;
        }
        inOut.seq = 7;
        inOut.centerHz = 100000000.0;
        inOut.spanHz = 2000000.0;
        inOut.dbBins.assign(8, kSpectrumDbMax);
        return true;
    };
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    // A frame is served: the stage is reached, counted once.
    CHECK(!health::reached(health::Milestone::WebSpectrum));
    auto fresh = cli.Get("/api/spectrum?since=0");
    CHECK(static_cast<bool>(fresh));
    CHECK(health::reached(health::Milestone::WebSpectrum));
    CHECK(g->counts() == (health::Counts{{"reached.webspectrum", 1}}));
    auto again = cli.Get("/api/spectrum?since=0");
    CHECK(static_cast<bool>(again));
    CHECK(g->counts() == (health::Counts{{"reached.webspectrum", 1}}));
    // A poll with nothing new for the browser (its cursor is the newest frame) is answered and is
    // NOT a served frame: after a fresh start, only the poll that carried a picture counts.
    g->reset();
    health::resetReachedForTest();
    g->arm("", cascade::core::newInstallId(), false);
    auto none = cli.Get("/api/spectrum?since=7");
    CHECK(static_cast<bool>(none));
    if (none) { CHECK(none->body.find("\"fresh\":false") != std::string::npos); }
    CHECK(!health::reached(health::Milestone::WebSpectrum));
    CHECK(g->counts().empty());
    server.stop();
    g->reset();
    health::resetReachedForTest();
}

void testAHandlerThatThrowsIsCountedOnceASession() {
    // THE USAGE RECORD (0.99.65): the server survives a handler that throws, answering 500, and that is
    // a recovery - `recovered.webroute`, once a session, never the message (it can name a path). The
    // real trigger: a status provider that throws, behind the real route on a real socket.
    namespace health = cascade::core::health;
    auto g = health::globalLedger();
    g->reset();
    g->arm("", cascade::core::newInstallId(), false);
    WebServer server;
    server.setStatusProvider([]() -> RadioStatus {
        throw std::runtime_error("boom: C:\\Users\\someone\\secret.txt");
    });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    CHECK(g->counts().empty());
    auto first = cli.Get("/api/status");
    CHECK(static_cast<bool>(first));
    if (first) { CHECK(first->status == 500); }
    CHECK(g->counts() == (health::Counts{{"recovered.webroute", 1}}));
    auto second = cli.Get("/api/status");
    CHECK(static_cast<bool>(second));
    CHECK(g->counts() == (health::Counts{{"recovered.webroute", 1}}));     // once a session
    // A request that works counts nothing more, and the message is nowhere in what was counted.
    auto page = cli.Get("/");
    CHECK(static_cast<bool>(page));
    CHECK(health::encode(g->counts()).find("boom") == std::string::npos);
    server.stop();
    g->reset();
}

void testInvalidUtf8FromAPluginDoesNotKillTheApi() {
    // A DECODER PLUGIN MUST NOT BE ABLE TO TAKE DOWN THE BROWSER INTERFACE.
    // Decoders turn radio noise into text: POCSAG and RTTY will happily emit
    // whatever is on the air, and the Inmarsat-C decoder ships knowing its
    // constants are unverified. nlohmann THROWS on invalid UTF-8 by default,
    // so one stray byte above 127 in one decoded line would otherwise throw
    // inside the status handler and blank the whole readout — every panel,
    // not just that line.
    WebServer server;
    server.setStatusProvider([]() {
        RadioStatus s = sampleStatus();
        // A lone 0xFF and a truncated multi-byte sequence: neither is valid
        // UTF-8, and both are exactly what a misconfigured decoder emits.
        RadioStatus::DecodedLine bad;
        bad.plugin = "POCSAG";
        bad.text = std::string("noise \xFF\xFE then \xE2\x82 truncated");
        s.decoded.push_back(bad);
        // The same hazard by a different route: a track label from a plugin.
        RadioStatus::Track t;
        t.id = "ABC123";
        t.label = std::string("bad\xC3");
        t.plugin = "ADS-B";
        s.tracks.push_back(t);
        return s;
    });

    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    auto r = cli.Get("/api/status");
    CHECK(static_cast<bool>(r));
    if (r) {
        // The whole point: 200 with a usable body, not an empty 500.
        CHECK(r->status == 200);
        CHECK(!r->body.empty());
        // And the rest of the readout still arrived intact alongside it.
        CHECK(r->body.find("\"mode\":\"WFM\"") != std::string::npos);
        CHECK(r->body.find("POCSAG") != std::string::npos);
        CHECK(r->body.find("ABC123") != std::string::npos);
    }

    server.stop();
}

void testStaleCursorFromAPreviousRunRecovers() {
    // THE BUG THIS GUARDS. Frame sequence numbers restart at zero when the
    // application does, but a browser left open across a restart keeps its
    // cursor. Without the impossible-cursor reset it asks for ever for a
    // frame newer than any that will exist: the status poll keeps working, so
    // the page looks connected while the spectrum and waterfall are frozen
    // permanently, and only a manual reload recovers. Found by killing the
    // app under a live page and watching it never come back.
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    log->spectrum = [](SpectrumSnapshot& inOut) {
        // A freshly started receiver: its newest frame is sequence 5.
        if (inOut.seq >= 5) {
            return false;
        }
        inOut.seq = 5;
        inOut.centerHz = 100000000.0;
        inOut.spanHz = 2000000.0;
        inOut.dbBins.assign(8, kSpectrumDbMax);
        return true;
    };
    CHECK(server.setSessionOpener(stubOpener(log)));

    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    // A cursor from the previous run — far beyond anything this process has
    // produced. It must still be served a frame.
    auto stale = cli.Get("/api/spectrum?since=358049");
    CHECK(static_cast<bool>(stale));
    if (stale) {
        CHECK(stale->status == 200);
        CHECK(stale->body.find("\"fresh\":true") != std::string::npos);
        CHECK(stale->body.find("\"seq\":5") != std::string::npos);
    }

    // And normal cursor behaviour is untouched: having been given frame 5,
    // asking again with 5 yields nothing new rather than the same frame twice
    // (which would double every waterfall row).
    auto repeat = cli.Get("/api/spectrum?since=5");
    CHECK(static_cast<bool>(repeat));
    if (repeat) {
        CHECK(repeat->status == 200);
        CHECK(repeat->body.find("\"fresh\":false") != std::string::npos);
    }

    server.stop();
}

void testRestartRevokesSessions() {
    WebServerConfig cfg = loopbackConfig();
    cfg.passwordRecord = realRecord();

    WebServer server;
    std::string error;
    const int port = startOnFreePort(server, cfg, error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    auto ok = cli.Post("/api/login", loginBody("admin", kPassword), "application/json");
    CHECK(static_cast<bool>(ok));
    std::string token;
    if (ok) {
        token = tokenFromSetCookie(ok->get_header_value("Set-Cookie"));
    }
    CHECK(server.sessionCount() == 1);

    // Re-applying settings restarts the listener, and every session goes with
    // it — the binding or the password may have just changed.
    cfg.port = port;
    CHECK(server.start(cfg, error));
    CHECK(server.sessionCount() == 0);

    httplib::Client cli2("127.0.0.1", port);
    cli2.set_connection_timeout(5, 0);
    const httplib::Headers staleHeaders = {{"Cookie", "foxsdr_session=" + token}};
    auto after = cli2.Get("/api/status", staleHeaders);
    CHECK(static_cast<bool>(after));
    if (after) {
        CHECK(after->status == 401);
    }

    server.stop();
}

void testControlGoesToTheSession() {
    WebServer server;
    server.setStatusProvider([]() { return sampleStatus(); });
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    // A valid request is ACCEPTED (202, not 200 - it has not been carried out yet), translated here, on the HTTP thread, into the commands a
    // desktop widget would send, and handed to the engine's session in ONE batch, in the order the fields have always been applied.
    auto ok = cli.Post("/api/control", "{\"centerHz\":144800000,\"mode\":\"NFM\"}", "application/json");
    CHECK(static_cast<bool>(ok));
    if (ok) {
        CHECK(ok->status == 202);
        CHECK(ok->body.find("\"accepted\":true") != std::string::npos);
    }
    CHECK(log->batchCount() == 1);
    const std::vector<std::uint32_t> ops = log->opsOf(0);
    CHECK(ops.size() == 2);
    if (ops.size() == 2) {
        CHECK(ops[0] == FOXAPI_OP_SET_CENTRE);
        CHECK(ops[1] == FOXAPI_OP_SET_MODE);
        const auto b = log->batch(0);
        CHECK(b[0].c.num[0] == 144800000.0);
        CHECK(b[1].c.ival[0] == FOXAPI_DEMOD_NFM);
    }
    // The session is collected around the request (so a browser that only ever posts cannot fill it): once before, once after.
    CHECK(log->polls.load() >= 2);

    // A rejected request reaches the session at all: strict parse, unknown key = 400.
    auto bad = cli.Post("/api/control", "{\"gaain\":30}", "application/json");
    CHECK(static_cast<bool>(bad));
    if (bad) {
        CHECK(bad->status == 400);
    }
    // ...and so does an empty object, which a client that meant to say something did not.
    auto empty = cli.Post("/api/control", "{}", "application/json");
    CHECK(static_cast<bool>(empty));
    if (empty) {
        CHECK(empty->status == 400);
    }
    CHECK(log->batchCount() == 1);

    // Form-encoded is refused before anything is parsed (CSRF), and this is
    // the endpoint that moves the radio, so it matters more here than at login.
    auto wrongType = cli.Post("/api/control", "centerHz=144800000", "application/x-www-form-urlencoded");
    CHECK(static_cast<bool>(wrongType));
    if (wrongType) {
        CHECK(wrongType->status == 415);
    }
    CHECK(log->batchCount() == 1);

    // TRANSMIT (lane E20B): while the session says why this page may not change the receiver, a change is answered 409 with that sentence and nothing of it is
    // handed over; a request that only changes the listening still is; and a key release in a refused request is handed on alone.
    log->refusal = "Refused, nothing was changed: transmit is open (test)";
    auto held = cli.Post("/api/control", "{\"centerHz\":144800000}", "application/json");
    CHECK(static_cast<bool>(held));
    if (held) {
        CHECK(held->status == 409);
        CHECK(held->body.find("transmit is open (test)") != std::string::npos);
    }
    CHECK(log->batchCount() == 1);
    auto quiet = cli.Post("/api/control", "{\"volume\":0.25}", "application/json");
    CHECK(static_cast<bool>(quiet) && quiet->status == 202);
    CHECK(log->batchCount() == 2);
    auto release = cli.Post("/api/control", "{\"centerHz\":144800000,\"transmitPtt\":false}", "application/json");
    CHECK(static_cast<bool>(release) && release->status == 409);
    CHECK(log->batchCount() == 3);
    const std::vector<std::uint32_t> released = log->opsOf(2);
    CHECK(released.size() == 1u && released[0] == FOXAPI_OP_TX_PTT);
    if (released.size() == 1u) { CHECK(log->batch(2)[0].c.ival[0] == 0); }
    CHECK(log->listenerBatches.load() == 0);

    server.stop();
}

void testControlRequiresAuth() {
    WebServerConfig cfg = loopbackConfig();
    cfg.passwordRecord = realRecord();

    WebServer server;
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, cfg, error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    // THE ONE THAT MATTERS: an unauthenticated caller must not be able to move
    // the receiver, and must not get a command to the engine by trying.
    auto denied = cli.Post("/api/control", "{\"centerHz\":144800000}", "application/json");
    CHECK(static_cast<bool>(denied));
    if (denied) {
        CHECK(denied->status == 401);
    }
    CHECK(log->batchCount() == 0);
    CHECK(log->polls.load() == 0);

    auto login = cli.Post("/api/login", loginBody("admin", kPassword), "application/json");
    CHECK(static_cast<bool>(login));
    std::string token;
    if (login) {
        token = tokenFromSetCookie(login->get_header_value("Set-Cookie"));
    }
    const httplib::Headers authed = {{"Cookie", "foxsdr_session=" + token}};

    auto allowed = cli.Post("/api/control", authed, "{\"centerHz\":144800000}", "application/json");
    CHECK(static_cast<bool>(allowed));
    if (allowed) {
        CHECK(allowed->status == 202);
    }
    CHECK(log->batchCount() == 1);

    // BROWSER LOGINS ARE NOT ENGINE SESSIONS: the one session was opened by the server's start and nothing about a cookie touches it.
    CHECK(log->opened.load() == 1);
    httplib::Client second("127.0.0.1", port);
    auto login2 = second.Post("/api/login", loginBody("admin", kPassword), "application/json");
    CHECK(static_cast<bool>(login2));
    CHECK(log->opened.load() == 1);
    CHECK(log->closed.load() == 0);

    server.stop();
}

void testControlWithNoSessionIsRefused() {
    // A server with no opener serves everything else and answers a control request 503, never a 202 for a request nobody holds.
    WebServer server;
    server.setStatusProvider([]() { return sampleStatus(); });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    auto r = cli.Post("/api/control", "{\"centerHz\":144800000}", "application/json");
    CHECK(static_cast<bool>(r));
    if (r) {
        CHECK(r->status == 503);
    }
    auto st = cli.Get("/api/status");
    CHECK(static_cast<bool>(st));
    if (st) {
        CHECK(st->status == 200);
    }
    server.stop();
}

void testEverySubmitIsOneBatchAndNothingIsDropped() {
    // THE SERVER HOLDS NO QUEUE ANY MORE (it kept 64 and dropped the OLDEST past them; takePendingControls and kMaxQueuedControls are
    // gone): every request is handed to the session, in order. The bound is the engine's - 256 outstanding, the NEWEST answered BUSY - and
    // it is held at the table (tests/test_remote_control_pull.cpp C, test_internal_session_order.cpp C).
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    log->takes = 0;  // the session takes nothing at all (every command BUSY): the 202 is still the answer, a refusal is a result
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    constexpr std::size_t kSent = 200;
    for (std::size_t i = 0; i < kSent; ++i) {
        const std::string body = "{\"centerHz\":" + std::to_string(100000000 + i) + "}";
        auto r = cli.Post("/api/control", body, "application/json");
        CHECK(static_cast<bool>(r));
        if (r) {
            CHECK(r->status == 202);
        }
    }
    CHECK(log->batchCount() == kSent);
    // In order, the first and the last both there (nothing was dropped to make room).
    if (log->batchCount() == kSent) {
        CHECK(log->batch(0)[0].c.num[0] == 100000000.0);
        CHECK(log->batch(kSent - 1)[0].c.num[0] == static_cast<double>(100000000 + kSent - 1));
    }

    server.stop();
}

void testTheRowsAndTheRangeAreResolvedAtThePost() {
    // THE CONTEXT IS TAKEN WHEN THE REQUEST IS POSTED (stage 5d): the ids behind the browser's bookmark rows come from the block the status
    // is serving now, and a scan that is started carries the range the last publish stored - with the request's own range fields merged in.
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    auto tune = cli.Post("/api/control", "{\"bookmarkTune\":1}", "application/json");
    CHECK(static_cast<bool>(tune));
    if (tune) {
        CHECK(tune->status == 202);
    }
    auto remove = cli.Post("/api/control", "{\"bookmarkRemove\":2}", "application/json");
    CHECK(static_cast<bool>(remove));
    auto gone = cli.Post("/api/control", "{\"bookmarkTune\":9}", "application/json");  // a row that does not exist: id 0
    CHECK(static_cast<bool>(gone));
    CHECK(log->batchCount() == 3);
    if (log->batchCount() == 3) {
        CHECK(log->batch(0)[0].c.op == FOXAPI_OP_BOOKMARK_TUNE && log->batch(0)[0].c.ival[0] == 22);
        CHECK(log->batch(1)[0].c.op == FOXAPI_OP_BOOKMARK_REMOVE && log->batch(1)[0].c.ival[0] == 33);
        CHECK(log->batch(2)[0].c.op == FOXAPI_OP_BOOKMARK_TUNE && log->batch(2)[0].c.ival[0] == 0);
    }

    // A scan started with no range of its own carries the stored one; one that moves the start carries the new start and the stored rest.
    auto scan = cli.Post("/api/control", "{\"scannerActive\":true}", "application/json");
    CHECK(static_cast<bool>(scan));
    auto scan2 = cli.Post("/api/control", "{\"scannerActive\":true,\"scanStartHz\":145000000}", "application/json");
    CHECK(static_cast<bool>(scan2));
    CHECK(log->batchCount() == 5);
    if (log->batchCount() == 5) {
        const auto b3 = log->batch(3);
        CHECK(b3.size() == 1 && b3[0].c.op == FOXAPI_OP_SCANNER_RUN);
        if (b3.size() == 1) {
            CHECK(b3[0].c.num[0] == 144.0e6 && b3[0].c.num[1] == 146.0e6 && b3[0].c.num[2] == 12.5e3);
        }
        const auto b4 = log->batch(4);
        CHECK(b4.size() == 2 && b4[0].c.op == FOXAPP_OP_SCANNER_RANGE && b4[1].c.op == FOXAPI_OP_SCANNER_RUN);
        if (b4.size() == 2) {
            CHECK(b4[1].c.num[0] == 145.0e6 && b4[1].c.num[1] == 146.0e6 && b4[1].c.num[2] == 12.5e3);
        }
    }

    // A request that needs no context asks for none.
    const int before = log->contexts.load();
    auto vol = cli.Post("/api/control", "{\"volume\":0.5}", "application/json");
    CHECK(static_cast<bool>(vol));
    CHECK(log->contexts.load() == before);

    // A context that cannot be read (the publish kept overlapping the read) is 503, and NOTHING is handed over: not a scan on a range of zeros.
    log->contextWorks = false;
    const std::size_t batches = log->batchCount();
    auto scan3 = cli.Post("/api/control", "{\"scannerActive\":true}", "application/json");
    CHECK(static_cast<bool>(scan3));
    if (scan3) {
        CHECK(scan3->status == 503);
    }
    CHECK(log->batchCount() == batches);

    server.stop();
}

void testOnlyTheStatusPollIsTheHeartbeat() {
    // THE PAGE'S KEEP-ALIVE is the web session's own heartbeat, called for every AUTHORISED GET /api/status and for NOTHING ELSE: a PTT
    // re-assertion, a control request, a refused poll, any other route is not one (API 0.2: only the interface's own heartbeat counts -
    // tests/test_transmit_dead_man.cpp 7e holds what the engine does with a page that presses without polling).
    WebServerConfig cfg = loopbackConfig();
    cfg.passwordRecord = realRecord();
    WebServer server;
    server.setStatusProvider([]() {
        RadioStatus s = sampleStatus();
        s.transmitAvailable = true;  // a transmitter is open and the desk allows a remote key: the 409 gate lets the press through
        return s;
    });
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, cfg, error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);

    // Not signed in: refused, and not a beat.
    auto no = cli.Get("/api/status");
    CHECK(static_cast<bool>(no));
    if (no) {
        CHECK(no->status == 401);
    }
    CHECK(log->heartbeats.load() == 0);

    auto login = cli.Post("/api/login", loginBody("admin", kPassword), "application/json");
    CHECK(static_cast<bool>(login));
    std::string token;
    if (login) {
        token = tokenFromSetCookie(login->get_header_value("Set-Cookie"));
    }
    const httplib::Headers authed = {{"Cookie", "foxsdr_session=" + token}};
    CHECK(log->heartbeats.load() == 0);  // a login is not a beat

    // The control requests - a PTT press and re-assertions among them - are not beats.
    for (int i = 0; i < 5; ++i) {
        auto r = cli.Post("/api/control", authed, "{\"transmitPtt\":true}", "application/json");
        CHECK(static_cast<bool>(r));
        if (r) {
            CHECK(r->status == 202);
        }
    }
    auto vol = cli.Post("/api/control", authed, "{\"volume\":0.4}", "application/json");
    CHECK(static_cast<bool>(vol));
    // ...nor are the other reads of the page.
    auto sp = cli.Get("/api/spectrum?since=0", authed);
    CHECK(static_cast<bool>(sp));
    auto page = cli.Get("/", authed);
    CHECK(static_cast<bool>(page));
    CHECK(log->heartbeats.load() == 0);
    CHECK(log->batchCount() == 6);

    // An authorised status poll is one, each time.
    for (int i = 1; i <= 3; ++i) {
        auto st = cli.Get("/api/status", authed);
        CHECK(static_cast<bool>(st));
        if (st) {
            CHECK(st->status == 200);
        }
        CHECK(log->heartbeats.load() == i);
    }
    // ...and the poll collects the session's results as well (the one request a page keeps making).
    CHECK(log->polls.load() >= 3);

    server.stop();
}

void testTheSessionLivesAndDiesWithTheServer() {
    // ONE SESSION PER RUNNING SERVER, opened once the bind has succeeded and before a handler can run, closed when the server stops. A server
    // that never ran holds none and closes none; a restart (start stops a running server first) closes the old and opens a new; a start the
    // engine cannot give a session for is refused like a port that cannot be bound.
    WebServer neverRan;
    auto neverLog = std::make_shared<SessionLog>();
    CHECK(neverRan.setSessionOpener(stubOpener(neverLog)));
    neverRan.stop();  // (the stop() at the top of start() must not put a phantom close in front of a client's first request)
    CHECK(neverLog->opened.load() == 0 && neverLog->closed.load() == 0);

    WebServer server;
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    CHECK(log->opened.load() == 1);
    CHECK(log->closed.load() == 0);
    {
        std::lock_guard<std::mutex> lk(log->m);
        CHECK(log->labels.size() == 1 && log->labels[0] == "web");
    }
    // A browser comes, presses, and goes: the session is the server's, not the browser's.
    {
        httplib::Client cli("127.0.0.1", port);
        cli.set_connection_timeout(5, 0);
        auto ok = cli.Post("/api/control", "{\"transmitPtt\":false}", "application/json");
        CHECK(static_cast<bool>(ok));
    }
    CHECK(log->closed.load() == 0);

    // THE IDLE TICK: with no browser asking for anything the session's results are still collected (every 200 ms while the server runs),
    // so a session is never left holding results nobody reads; the tick ends with the server, before the session closes.
    {
        const int p0 = log->polls.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(750));
        CHECK(log->polls.load() >= p0 + 2);
    }

    // THE SERVER STOPS: the session closes, and with it whatever key it held - the engine opens that key at its next pass.
    server.stop();
    CHECK(log->closed.load() == 1);
    {
        const int p1 = log->polls.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        CHECK(log->polls.load() == p1);  // nothing polls a closed session
    }
    server.stop();  // (idempotent)
    CHECK(log->closed.load() == 1);

    // Started again: a new session. A restart in place (start while running) closes the old one first.
    CHECK(server.start([&] {
        WebServerConfig c = loopbackConfig();
        c.port = port;
        return c;
    }(), error));
    CHECK(log->opened.load() == 2);
    CHECK(log->closed.load() == 1);
    CHECK(server.start([&] {
        WebServerConfig c = loopbackConfig();
        c.port = port;
        return c;
    }(), error));
    CHECK(log->opened.load() == 3);
    CHECK(log->closed.load() == 2);
    server.stop();
    CHECK(log->closed.load() == 3);

    // The engine has no session to give: the start is refused, with a sentence, and nothing listens.
    WebServer refused;
    auto refusing = std::make_shared<SessionLog>();
    refusing->refuseOpen = true;
    CHECK(refused.setSessionOpener(stubOpener(refusing)));
    std::string why;
    const int p2 = startOnFreePort(refused, loopbackConfig(), why);
    CHECK(p2 < 0);
    CHECK(!refused.running());
    CHECK(why.find("session") != std::string::npos);
}

void testTileEndpoint() {
    WebServer server;
    RadioStatus withBasemap = sampleStatus();
    withBasemap.basemap.active = true;
    withBasemap.basemap.attribution = "(c) OpenStreetMap contributors";
    withBasemap.basemap.minZoom = 0;
    withBasemap.basemap.maxZoom = 19;
    withBasemap.basemap.tileSize = 256;
    server.setStatusProvider([withBasemap]() { return withBasemap; });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    // The status carries what the browser needs to plan fetches and to credit
    // the imagery — the attribution requirement must survive the transport.
    auto status = cli.Get("/api/status");
    CHECK(static_cast<bool>(status));
    if (status) {
        CHECK(status->body.find("\"basemap\"") != std::string::npos);
        CHECK(status->body.find("(c) OpenStreetMap contributors") != std::string::npos);
        CHECK(status->body.find("\"tileSize\":256") != std::string::npos);
    }

    // A tile the server does not hold answers 202 AND records the want.
    auto first = cli.Get("/api/tile/3/1/2");
    CHECK(static_cast<bool>(first));
    if (first) {
        CHECK(first->status == 202);
        CHECK(first->body.find("\"pending\":true") != std::string::npos);
    }
    // Asking twice records once: the pump must not fetch the same tile twice
    // because two polls raced.
    CHECK(static_cast<bool>(cli.Get("/api/tile/3/1/2")));
    std::vector<WebServer::TileRequest> wants = server.takePendingTileRequests();
    CHECK(wants.size() == 1);
    if (wants.size() == 1) {
        CHECK(wants[0].z == 3 && wants[0].x == 1 && wants[0].y == 2);
    }
    // Taking drains: the same want must not be served twice.
    CHECK(server.takePendingTileRequests().empty());

    // A published tile is served byte-for-byte as image/bmp.
    const std::vector<std::uint8_t> fakeBmp = {'B', 'M', 1, 2, 3, 4, 5};
    server.setTile(3, 1, 2, fakeBmp);
    auto served = cli.Get("/api/tile/3/1/2");
    CHECK(static_cast<bool>(served));
    if (served) {
        CHECK(served->status == 200);
        CHECK(served->get_header_value("Content-Type") == "image/bmp");
        CHECK(served->body.size() == fakeBmp.size());
        CHECK(std::equal(fakeBmp.begin(), fakeBmp.end(), served->body.begin(),
                         [](std::uint8_t a, char b) {
                             return a == static_cast<std::uint8_t>(b);
                         }));
    }

    // An EMPTY publish means the plugin said the tile will never exist: 404,
    // which is what stops the browser retrying it, and nothing re-recorded.
    server.setTile(3, 4, 5, {});
    auto missing = cli.Get("/api/tile/3/4/5");
    CHECK(static_cast<bool>(missing));
    if (missing) {
        CHECK(missing->status == 404);
    }
    CHECK(server.takePendingTileRequests().empty());

    // Addresses outside the XYZ grid are refused, not recorded: x and y are
    // bounded by 2^z, and z by any real tile server's range.
    auto badZ = cli.Get("/api/tile/23/0/0");
    CHECK(static_cast<bool>(badZ) && badZ->status == 400);
    auto badX = cli.Get("/api/tile/3/8/0");   // 2^3 tiles means x <= 7
    CHECK(static_cast<bool>(badX) && badX->status == 400);
    auto junk = cli.Get("/api/tile/3/nope/0");
    CHECK(static_cast<bool>(junk));
    if (junk) {
        CHECK(junk->status == 404);   // does not match the route's digit pattern
    }
    CHECK(server.takePendingTileRequests().empty());

    // clearTiles drops the stored tile AND the queue: after a plugin change
    // the old source's imagery must not be served as the new one's.
    server.clearTiles();
    auto afterClear = cli.Get("/api/tile/3/1/2");
    CHECK(static_cast<bool>(afterClear));
    if (afterClear) {
        CHECK(afterClear->status == 202);
    }
    CHECK(server.takePendingTileRequests().size() == 1);

    // The request queue is bounded; whatever is dropped costs the browser a
    // retry, not a tile.
    for (std::uint32_t i = 0; i < WebServer::kMaxQueuedTileRequests + 10; ++i) {
        auto r = cli.Get("/api/tile/10/" + std::to_string(i) + "/0");
        CHECK(static_cast<bool>(r) && r->status == 202);
    }
    CHECK(server.takePendingTileRequests().size() == WebServer::kMaxQueuedTileRequests);

    // The store is bounded too, evicting the least recently served: after
    // publishing one over the cap, the untouched oldest tile is gone (202
    // again) while a freshly served one survives.
    for (std::uint32_t i = 0; i < WebServer::kMaxStoredTiles; ++i) {
        server.setTile(15, i, 1, fakeBmp);
    }
    // Serve tile 0 so it is recently used; tile 1 becomes the oldest.
    CHECK(static_cast<bool>(cli.Get("/api/tile/15/0/1")));
    server.setTile(15, 30000, 2, fakeBmp);   // one over the cap
    auto evicted = cli.Get("/api/tile/15/1/1");
    CHECK(static_cast<bool>(evicted));
    if (evicted) {
        CHECK(evicted->status == 202);
    }
    auto kept = cli.Get("/api/tile/15/0/1");
    CHECK(static_cast<bool>(kept));
    if (kept) {
        CHECK(kept->status == 200);
    }

    server.stop();
}

void testTileRequiresAuth() {
    WebServerConfig cfg = loopbackConfig();
    cfg.passwordRecord = realRecord();

    WebServer server;
    std::string error;
    const int port = startOnFreePort(server, cfg, error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);

    // Tiles reveal where the user is looking; and an unauthenticated caller
    // must not be able to fill the request queue either.
    auto denied = cli.Get("/api/tile/3/1/2");
    CHECK(static_cast<bool>(denied));
    if (denied) {
        CHECK(denied->status == 401);
    }
    CHECK(server.takePendingTileRequests().empty());

    server.stop();
}

void testAudioStreamsRealSamples() {
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }

    // A constant 0.5 means every sample on the wire must be 16384 — a
    // deterministic check on the whole path (ring, cursor, float->PCM,
    // chunked transfer) rather than just "some bytes arrived".
    std::atomic<bool> producing{true};
    std::thread producer([&log, &producing]() {
        std::vector<float> block(480, 0.5f);   // 10 ms at 48 kHz
        while (producing.load()) {
            log->audio.write(block.data(), block.size());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });

    std::string received;
    {
        httplib::Client cli("127.0.0.1", port);
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(10, 0);
        auto res = cli.Get("/api/audio", [&received](const char* data, std::size_t len) {
            received.append(data, len);
            return received.size() < 2000;  // enough to prove it streams
        });
        // Returning false from a content receiver CANCELS the request, so the
        // result is Error::Canceled rather than a success — this stream has no
        // end of its own to reach. The proof that it worked is the bytes, which
        // are checked below.
        CHECK(!res);
        CHECK(res.error() == httplib::Error::Canceled);
    }
    producing.store(false);
    producer.join();

    CHECK(received.size() >= 2000);
    CHECK(received.size() % 2 == 0);
    std::size_t wrong = 0;
    for (std::size_t i = 0; i + 1 < received.size(); i += 2) {
        const auto lo = static_cast<std::uint8_t>(received[i]);
        const auto hi = static_cast<std::uint8_t>(received[i + 1]);
        const auto s = static_cast<std::int16_t>(
            static_cast<std::uint16_t>(lo) | (static_cast<std::uint16_t>(hi) << 8));
        if (s != 16384) {
            ++wrong;
        }
    }
    CHECK(wrong == 0);

    server.stop();
}

void testAudioRequiresAuth() {
    WebServerConfig cfg = loopbackConfig();
    cfg.passwordRecord = realRecord();

    WebServer server;
    std::string error;
    const int port = startOnFreePort(server, cfg, error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);

    // Audio is receiver output — what the set is actually hearing — so it is
    // gated exactly like everything else.
    auto denied = cli.Get("/api/audio");
    CHECK(static_cast<bool>(denied));
    if (denied) {
        CHECK(denied->status == 401);
    }
    CHECK(server.audioListeners() == 0);

    server.stop();
}

void testAudioListenerCap() {
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }

    std::atomic<bool> producing{true};
    std::thread producer([&log, &producing]() {
        std::vector<float> block(480, 0.25f);
        while (producing.load()) {
            log->audio.write(block.data(), block.size());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });

    // Occupy every slot.
    std::atomic<bool> holdOpen{true};
    std::atomic<int> streaming{0};
    std::vector<std::thread> listeners;
    for (std::size_t i = 0; i < WebServer::kMaxAudioListeners; ++i) {
        listeners.emplace_back([port, &holdOpen, &streaming]() {
            httplib::Client cli("127.0.0.1", port);
            cli.set_connection_timeout(5, 0);
            cli.set_read_timeout(30, 0);
            bool counted = false;
            cli.Get("/api/audio", [&](const char*, std::size_t) {
                if (!counted) {
                    counted = true;
                    streaming.fetch_add(1);
                }
                return holdOpen.load();
            });
        });
    }
    // Wait until every slot is genuinely in use, bounded so a failure reports
    // rather than hanging the suite.
    for (int i = 0; i < 200 && streaming.load() < static_cast<int>(WebServer::kMaxAudioListeners);
         ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    CHECK(streaming.load() == static_cast<int>(WebServer::kMaxAudioListeners));

    // One more must be refused rather than accepted and left to starve the
    // rest of the API of worker threads.
    {
        httplib::Client cli("127.0.0.1", port);
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(5, 0);
        auto extra = cli.Get("/api/audio");
        CHECK(static_cast<bool>(extra));
        if (extra) {
            CHECK(extra->status == 503);
        }
    }

    holdOpen.store(false);
    for (std::thread& t : listeners) {
        t.join();
    }
    producing.store(false);
    producer.join();

    server.stop();
}

// THE PAGE'S STREAMS ARE THE SESSION'S (stage 5e). What the server does with the session on the two stream routes, held with a stub that records
// it: the audio is joined LIVE (a cursor of 0 on the first read, never a position the server picked), one cursor per listener, a listener slot
// is released when the stream ends, a session that will not serve audio ends the stream, and a server with no session has none to give. The
// spectrum is read with the browser's own cursor (after the "from the future" reset), and a server with no session says "nothing new".
void testAudioJoinsLiveThroughTheSession() {
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    // A listener that joins a stream with history must hear what is being received NOW: the server hands the session a cursor of 0 ("join
    // live") and takes whatever the session gives back from there - never the two seconds the ring holds. 0.75 is history, 0.5 is live.
    {
        std::vector<float> history(24000, 0.75f);
        log->audio.write(history.data(), history.size());
    }
    std::atomic<bool> producing{true};
    std::thread producer([&log, &producing]() {
        std::vector<float> block(480, 0.5f);
        while (producing.load()) {
            log->audio.write(block.data(), block.size());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    std::string received;
    {
        httplib::Client cli("127.0.0.1", port);
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(10, 0);
        (void)cli.Get("/api/audio", [&received](const char* data, std::size_t len) {
            received.append(data, len);
            return received.size() < 4000;
        });
    }
    producing.store(false);
    producer.join();
    CHECK(received.size() >= 4000);
    std::size_t history = 0;
    for (std::size_t i = 0; i + 1 < received.size(); i += 2) {
        const auto s = static_cast<std::int16_t>(static_cast<std::uint16_t>(static_cast<std::uint8_t>(received[i])) |
                                                 (static_cast<std::uint16_t>(static_cast<std::uint8_t>(received[i + 1])) << 8));
        if (s == 24576) { ++history; }  // 0.75 * 32768
    }
    CHECK(history == 0);
    {
        std::lock_guard<std::mutex> lk(log->m);
        CHECK(!log->audioCursors.empty());
        if (!log->audioCursors.empty()) { CHECK(log->audioCursors.front() == 0u); }   // the first read joins live
        for (std::size_t i = 1; i < log->audioCursors.size(); ++i) { CHECK(log->audioCursors[i] != 0u); }  // and the cursor it set is kept
    }
    // The listener's slot is given back when the stream ends.
    for (int i = 0; i < 200 && server.audioListeners() != 0; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    CHECK(server.audioListeners() == 0);
    server.stop();
}

void testAudioEndsWhenTheSessionWillNotServeIt() {
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    log->audioRefused = true;   // the engine answers read_audio with an error
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);
    std::size_t bytes = 0;
    auto res = cli.Get("/api/audio", [&bytes](const char*, std::size_t len) {
        bytes += len;
        return true;
    });
    // The stream is ended by the server, not left open on a session that will never give a frame: no bytes, and the slot is given back.
    CHECK(bytes == 0);
    for (int i = 0; i < 200 && server.audioListeners() != 0; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    CHECK(server.audioListeners() == 0);
    (void)res;
    server.stop();
}

void testStreamsWithNoSession() {
    WebServer server;   // no opener: the server has no engine session to read from
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);
    // Audio: 503, the answer a control request gets, and no listener slot is taken.
    auto audio = cli.Get("/api/audio");
    CHECK(static_cast<bool>(audio));
    if (audio) { CHECK(audio->status == 503); }
    CHECK(server.audioListeners() == 0);
    // Spectrum: the long-poll's ordinary "nothing new", with the browser's cursor handed back.
    auto spec = cli.Get("/api/spectrum?since=0");
    CHECK(static_cast<bool>(spec));
    if (spec) {
        CHECK(spec->status == 200);
        CHECK(spec->body.find("\"fresh\":false") != std::string::npos);
    }
    server.stop();
}

void testSpectrumIsReadWithTheBrowsersCursor() {
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    log->spectrum = [](SpectrumSnapshot& io) {
        io.seq += 1;   // every ask finds a newer frame: what the session saw is exactly the cursor the server passed
        io.dbBins.assign(4, kSpectrumDbMax);
        return true;
    };
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    // The server has served nothing yet: a cursor of 41 is "from the future" (a previous run's) and is reset to 0 before the session is asked.
    auto first = cli.Get("/api/spectrum?since=41");
    CHECK(static_cast<bool>(first));
    if (first) { CHECK(first->body.find("\"seq\":1") != std::string::npos); }
    // Having been given 1, the browser's 1 is passed through as it is.
    auto second = cli.Get("/api/spectrum?since=1");
    CHECK(static_cast<bool>(second));
    if (second) { CHECK(second->body.find("\"seq\":2") != std::string::npos); }
    {
        std::lock_guard<std::mutex> lk(log->m);
        CHECK(log->spectrumSince.size() == 2u);
        if (log->spectrumSince.size() == 2u) {
            CHECK(log->spectrumSince[0] == 0u);
            CHECK(log->spectrumSince[1] == 1u);
        }
    }
    server.stop();
}

// ---------------------------------------------------------------------------
// The served client script
// ---------------------------------------------------------------------------
// WHY A REAL PARSE AND NOT A SUBSTRING CHECK. app.js is assembled from a
// handful of raw string literals, and nothing about how it is spliced together
// is checked by the C++ type system: a section left out of the join, a stray
// brace, an editing accident inside a literal. All of those still serve a
// 200 with plausible-looking content, and the script then dies at the first
// bad statement, taking every handler registered below it with it - which is
// how a whole feature disappears from the page with no server-side symptom.
// Only parsing the assembled article can see that, so the suite parses it.
//
// Skipped, loudly, when node is not installed: a test that silently passes
// because its tool is missing is worse than no test.

// Fetches /app.js from a freshly started loopback server. Empty on failure.
std::string fetchAppJs() {
    WebServer server;
    server.setStatusProvider([]() { return sampleStatus(); });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    if (port <= 0) {
        return std::string();
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);
    auto res = cli.Get("/app.js");
    std::string body;
    if (res && res->status == 200) {
        body = res->body;
    }
    server.stop();
    return body;
}

fs::path scratchDir() {
    const fs::path dir =
        fs::temp_directory_path() / ("cascade_webjs_" + std::to_string(TEST_GETPID()));
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

bool writeFile(const fs::path& p, const std::string& text) {
    std::ofstream out(p.string(), std::ios::binary);
    if (!out) {
        return false;
    }
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p.string(), std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Runs a command with stdout+stderr captured to `log`. Returns the exit status.
int runCaptured(const std::string& command, const fs::path& log, std::string& out) {
    const std::string full = command + " > \"" + log.string() + "\" 2>&1";
    const int rc = std::system(full.c_str());
    out = readFile(log);
    return rc;
}

bool haveNode(const fs::path& dir) {
    std::string ignored;
    return runCaptured("node --version", dir / "node_version.txt", ignored) == 0;
}

void testServedScriptParses() {
    const std::string js = fetchAppJs();
    CHECK(js.size() > 10000u);  // the whole client, not one truncated section

    const fs::path dir = scratchDir();
    if (!haveNode(dir)) {
        std::printf("SKIP testServedScriptParses: node is not on PATH\n");
        return;
    }
    const fs::path jsPath = dir / "app.js";
    CHECK(writeFile(jsPath, js));

    std::string output;
    const int rc = runCaptured("node --check \"" + jsPath.string() + "\"",
                               dir / "check.txt", output);
    // The parse error, not just "it failed": the line number is what makes a
    // truncated literal diagnosable.
    if (rc != 0) {
        std::printf("node --check failed:\n%s\n", output.c_str());
    }
    CHECK(rc == 0);
}

// The pan is bound to POINTER events, which is what makes it work under a
// finger. Structural, because the failure it guards is structural: a page that
// binds only mousedown/mousemove pans under a mouse and is completely inert on
// a touchscreen, and every one of these tokens is load-bearing for that.
void testMapPanIsBoundToPointerEvents() {
    const std::string js = fetchAppJs();
    CHECK(js.find("$('map').addEventListener('pointerdown'") != std::string::npos);
    CHECK(js.find("window.addEventListener('pointermove'") != std::string::npos);
    CHECK(js.find("'pointerup', 'pointercancel'") != std::string::npos);
    CHECK(js.find("setPointerCapture") != std::string::npos);
    // And NOT the mouse-only binding it replaced, which would silently take
    // the gesture back on a desktop while leaving touch broken.
    CHECK(js.find("$('map').addEventListener('mousedown'") == std::string::npos);

    // touch-action:none on the canvas, or the browser claims the drag as a
    // page scroll before a single pointermove is delivered.
    WebServer server;
    server.setStatusProvider([]() { return sampleStatus(); });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port > 0) {
        httplib::Client cli("127.0.0.1", port);
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(5, 0);
        auto css = cli.Get("/app.css");
        CHECK(static_cast<bool>(css));
        if (css) {
            CHECK(css->status == 200);
            // INSIDE THE #map RULE, not merely somewhere in the file: the
            // comment above that rule names the property too, so a plain
            // substring search passes with the declaration deleted - which it
            // did, the first time this was written.
            // Anchored at the start of a line so it is the canvas's OWN rule,
            // not the `body[data-view="map"] #map` override that precedes it.
            const std::string sel = "\n#map { ";
            const std::size_t at = css->body.find(sel);
            CHECK(at != std::string::npos);
            const std::size_t end =
                (at == std::string::npos) ? std::string::npos : css->body.find('}', at);
            CHECK(end != std::string::npos);
            const std::string rule = (at == std::string::npos || end == std::string::npos)
                                         ? std::string()
                                         : css->body.substr(at, end - at);
            CHECK(rule.find("touch-action:none") != std::string::npos);
        }
    }
    server.stop();
}

// EVERY RADIO KIND THE APPLICATION CAN OPEN IS A RADIO TO THE PAGE TOO.
//
// The page hides its antenna, rate and gain rows unless the open source is a
// radio, and until 0.91.0 that test was one comparison against "soapy". It is
// now nine kinds, and the failure mode of getting it wrong is silent and
// specific: an Airspy opens, streams, and shows a browser with no gain
// controls and no antenna row at all, with nothing anywhere saying why. That
// is exactly the kind of omission a suite can be structurally blind to,
// because nothing else on the page changes.
//
// A TEXT TEST, and its limits are stated rather than hidden: it proves the
// list the page carries and that both decisions go through the one helper, not
// that a browser renders correctly. What it catches is the regression that
// actually happens - a sixth driver added to the application and not to this
// list, or a hard-coded comparison creeping back in beside the helper.
void testEveryNativeKindCountsAsARadioOnThePage() {
    const std::string js = fetchAppJs();

    // The list itself, one kind at a time so a failure names the missing one.
    const std::size_t at = js.find("const RADIO_KINDS = [");
    CHECK(at != std::string::npos);
    const std::size_t end = (at == std::string::npos) ? std::string::npos : js.find(']', at);
    CHECK(end != std::string::npos);
    const std::string list = (at == std::string::npos || end == std::string::npos)
                                 ? std::string()
                                 : js.substr(at, end - at);
    CHECK(list.find("'soapy'") != std::string::npos);
    CHECK(list.find("'rtlsdr'") != std::string::npos);
    CHECK(list.find("'hackrf'") != std::string::npos);
    CHECK(list.find("'airspy'") != std::string::npos);
    CHECK(list.find("'airspyhf'") != std::string::npos);
    CHECK(list.find("'sdrplay'") != std::string::npos);
    CHECK(list.find("'mirisdr'") != std::string::npos);
    CHECK(list.find("'rx888'") != std::string::npos);
    CHECK(list.find("'pluto'") != std::string::npos);

    // ...and both places that ask the question go through it. The second is
    // the one that matters: `isDevice` is what shows or hides the rows.
    CHECK(js.find("function isRadioKind(k)") != std::string::npos);
    CHECK(js.find("const isDevice = isRadioKind(s.sourceKind);") != std::string::npos);
    CHECK(js.find("sel.value = isRadioKind(s.sourceKind)") != std::string::npos);
    // The chain this replaced must not come back alongside it - a page with
    // both would look correct and behave by whichever ran last.
    CHECK(js.find("s.sourceKind === 'rtlsdr' ||") == std::string::npos);
}

// A GAIN'S UNIT REACHES THE BROWSER, AND THE PAGE USES IT.
//
// The native Airspy R2/Mini's five gains are register steps and table
// indices, not decibels (source::GainUnit), and this page lettered every gain
// " dB" until 0.92.0 - so a remote user saw "LNA 7 dB" for step 7. The status
// now carries the unit beside the number rather than changing what the number
// means, because an already-loaded page still reads `db` where it always was.
//
// Both halves are asserted, because each fails silently on its own: a server
// that stops sending the field leaves the page falling back to "dB" with
// nothing said, and a page that stops reading it does the same while the JSON
// is perfectly correct.
void testGainUnitsReachTheBrowser() {
    WebServer server;
    server.setStatusProvider([]() {
        RadioStatus s = sampleStatus();
        s.sourceKind = "airspy";
        // One of each, deliberately in one status: a radio whose stages were
        // all one unit could not tell a hard-coded answer from a real one.
        s.gains.push_back({"TUNER", 30.0, "dB"});
        s.gains.push_back({"LINEARITY", 12.0, "step"});
        return s;
    });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }

    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    auto status = cli.Get("/api/status");
    CHECK(static_cast<bool>(status));
    if (status) {
        CHECK(status->status == 200);
        // PARSED, not grepped: the pairing is the whole point, and two
        // substrings found anywhere in the body would not prove that the
        // step belongs to LINEARITY rather than to TUNER.
        const nlohmann::json j = nlohmann::json::parse(status->body, nullptr, false);
        CHECK(!j.is_discarded());
        const nlohmann::json gains =
            j.is_discarded() ? nlohmann::json::array() : j.value("gains", nlohmann::json::array());
        CHECK(gains.size() == 2);
        if (gains.size() == 2) {
            // The old field, unchanged and carrying the same number it always
            // did - this is the compatibility promise, not a formality.
            CHECK(gains[0].value("name", std::string()) == "TUNER");
            CHECK(gains[0].value("db", 0.0) == 30.0);
            CHECK(gains[0].value("unit", std::string()) == "dB");
            CHECK(gains[1].value("name", std::string()) == "LINEARITY");
            CHECK(gains[1].value("db", 0.0) == 12.0);
            CHECK(gains[1].value("unit", std::string()) == "step");
        }
    }
    server.stop();

    // ...and the page letters by it, in BOTH places the value is written -
    // from each poll, and while a slider is being dragged. A page where those
    // two disagreed would change units the moment the user let go.
    const std::string js = fetchAppJs();
    CHECK(js.find("function gainText(v, unit)") != std::string::npos);
    CHECK(js.find("unit === 'step'") != std::string::npos);
    CHECK(js.find("gainText(inp.value, inp.dataset.unit)") != std::string::npos);
    CHECK(js.find("gainText(g.db.toFixed(0), g.unit") != std::string::npos);
    // The unconditional " dB" this replaced must not come back beside it: a
    // page carrying both would look right and behave by whichever ran last.
    CHECK(js.find("inp.value + ' dB'") == std::string::npos);
    CHECK(js.find("g.db.toFixed(0) + ' dB'") == std::string::npos);
}

// THE BROWSER MUST FADE ON THE SAME CURVE THE DESKTOP DOES. Two views of one
// set of targets that disagree about which are current is worse than either
// rule alone, so this runs the SERVED helper under node and compares it, value
// for value, with core::trackPresentation - the desktop's own function.
void testTrackFadeMatchesTheDesktopRule() {
    const std::string js = fetchAppJs();
    CHECK(js.find("function trackAlpha(") != std::string::npos);

    const fs::path dir = scratchDir();
    if (!haveNode(dir)) {
        std::printf("SKIP testTrackFadeMatchesTheDesktopRule: node is not on PATH\n");
        return;
    }
    const fs::path jsPath = dir / "app_fade.js";
    CHECK(writeFile(jsPath, js));

    // Lifts the three constants and the function out of the served script and
    // calls them. Extraction rather than execution because the script's own
    // top level touches the DOM, which node has not got.
    const char* kDriver = R"NODE(
const fs = require('fs');
const src = fs.readFileSync(process.argv[2], 'utf8');
function block(name) {
  const i = src.indexOf('function ' + name + '(');
  if (i < 0) throw new Error('missing function ' + name);
  let depth = 0, opened = false;
  for (let j = i; j < src.length; j++) {
    if (src[j] === '{') { depth++; opened = true; }
    else if (src[j] === '}') { depth--; if (opened && depth === 0) return src.slice(i, j + 1); }
  }
  throw new Error('unterminated function ' + name);
}
function decl(name) {
  const m = src.match(new RegExp('^const ' + name + ' = .*;$', 'm'));
  if (!m) throw new Error('missing const ' + name);
  return m[0];
}
const prelude = [decl('TRACK_FADE_MS'), decl('TRACK_DROP_MS'),
                 decl('TRACK_MIN_ALPHA'), block('trackAlpha')].join('\n');
const alpha = new Function(prelude + '\nreturn trackAlpha;')();
const out = [];
for (const arg of process.argv.slice(3)) {
  const parts = arg.split(':');
  out.push(alpha(Number(parts[0]), Number(parts[1])).toFixed(6));
}
console.log(out.join(' '));
)NODE";
    const fs::path driver = dir / "fade_driver.js";
    CHECK(writeFile(driver, kDriver));

    // Every boundary that matters, for every kind the host names plus one it
    // does not: fresh, the fade instant, the middle of the ramp, one
    // millisecond before the drop, the drop instant, and past it.
    struct Case {
        std::uint64_t ageMs;
        std::uint32_t kind;
    };
    const std::vector<Case> cases = {
        {0, CASCADE_TRACK_AIRCRAFT},        {29999, CASCADE_TRACK_AIRCRAFT},
        {30000, CASCADE_TRACK_AIRCRAFT},    {45000, CASCADE_TRACK_AIRCRAFT},
        {59999, CASCADE_TRACK_AIRCRAFT},    {60000, CASCADE_TRACK_AIRCRAFT},
        {3600000, CASCADE_TRACK_AIRCRAFT},  {0, CASCADE_TRACK_VESSEL},
        {420000, CASCADE_TRACK_VESSEL},     {600000, CASCADE_TRACK_VESSEL},
        {1800000, CASCADE_TRACK_STATION},   {2700000, CASCADE_TRACK_STATION},
        {3600000, CASCADE_TRACK_STATION},   {120000, CASCADE_TRACK_SATELLITE},
        {360000, CASCADE_TRACK_SATELLITE},  {600000, CASCADE_TRACK_SATELLITE},
        {0, 99u},                           {2700000, 99u},
        {3600000, 99u},
    };

    std::string args;
    for (const Case& c : cases) {
        args += " " + std::to_string(c.ageMs) + ":" + std::to_string(c.kind);
    }
    std::string output;
    const int rc = runCaptured("node \"" + driver.string() + "\" \"" + jsPath.string() + "\"" + args,
                               dir / "fade.txt", output);
    if (rc != 0) {
        std::printf("fade driver failed:\n%s\n", output.c_str());
    }
    CHECK(rc == 0);

    std::vector<double> served;
    {
        std::istringstream in(output);
        double v = 0.0;
        while (in >> v) {
            served.push_back(v);
        }
    }
    // Whole-container comparison of the SIZE first, and then indexing that the
    // size has been checked against - never assertions guarded by a size CHECK
    // that would run out of bounds in exactly the failing run.
    CHECK(served.size() == cases.size());
    if (served.size() == cases.size()) {
        for (std::size_t i = 0; i < cases.size(); ++i) {
            const cascade::core::TrackPresentation p =
                cascade::core::trackPresentation(cases[i].ageMs, cases[i].kind);
            const double want = p.visible ? static_cast<double>(p.alpha) : 0.0;
            const bool same = std::fabs(served[i] - want) < 1e-4;
            if (!same) {
                std::printf("fade mismatch age=%llu kind=%u served=%.6f desktop=%.6f\n",
                            static_cast<unsigned long long>(cases[i].ageMs),
                            static_cast<unsigned>(cases[i].kind), served[i], want);
            }
            CHECK(same);
        }
    }
}

// The three helpers below all answer with an EMPTY OBJECT rather than a null
// json when they find nothing, and check is_object() before reading. Both are
// deliberate: nlohmann's value() THROWS on a null, so a helper that returned
// one would turn the failing run - the only run with anything to report - into
// an uncaught exception instead of a named broken expectation.

// How many elements tagged `tag` the subtree at `el` holds, itself included.
// Recursive because "there is no picture in this tile" has to be true of the
// WHOLE tile: an <img> one level deeper would be just as broken and invisible
// to a check on the first child.
std::size_t countTag(const nlohmann::json& el, const std::string& tag) {
    if (!el.is_object()) {
        return 0u;
    }
    std::size_t n = (el.value("tag", std::string()) == tag) ? 1u : 0u;
    const nlohmann::json kids = el.value("kids", nlohmann::json::array());
    if (kids.is_array()) {
        for (const nlohmann::json& kid : kids) {
            n += countTag(kid, tag);
        }
    }
    return n;
}

// The first child of `tile` with this tag, or an empty object when it has none.
nlohmann::json childWithTag(const nlohmann::json& tile, const std::string& tag) {
    if (tile.is_object()) {
        const nlohmann::json kids = tile.value("kids", nlohmann::json::array());
        if (kids.is_array()) {
            for (const nlohmann::json& kid : kids) {
                if (kid.is_object() && kid.value("tag", std::string()) == tag) {
                    return kid;
                }
            }
        }
    }
    return nlohmann::json::object();
}

// The first child of `tile` with this class, or an empty object when it has none.
nlohmann::json childWithClass(const nlohmann::json& tile, const std::string& cls) {
    if (tile.is_object()) {
        const nlohmann::json kids = tile.value("kids", nlohmann::json::array());
        if (kids.is_array()) {
            for (const nlohmann::json& kid : kids) {
                if (kid.is_object() && kid.value("cls", std::string()) == cls) {
                    return kid;
                }
            }
        }
    }
    return nlohmann::json::object();
}

// hasPicture as the status states it, with `fallback` when the entry does not
// state it at all. Callers pass the OPPOSITE of what they expect, so a status
// that has dropped the field fails the check rather than reading as whatever
// the check happened to want.
bool hasPictureFlag(const nlohmann::json& entry, bool fallback) {
    if (!entry.is_object() || !entry.contains("hasPicture") ||
        !entry["hasPicture"].is_boolean()) {
        return fallback;
    }
    return entry["hasPicture"].get<bool>();
}

// THE PICTURES PANEL MUST NOT CLAIM A PICTURE IT HAS NOT GOT.
//
// Every image-decoder instance is published as a slot the moment it is fitted,
// so a decoder that has decoded nothing is an ordinary state and not an edge
// case - it is what every one of them looks like until the first frame lands.
// The panel used to answer it by hanging an <img> on /api/image/<n>, which
// answers 404 for a slot with no bitmap, under a caption reading
// "0x0  (receiving)": a broken-image icon and a claim that a picture was
// arriving, before a single sample had been decoded.
//
// Two halves, because the defect spans both. The status has to SAY which slots
// have pixels behind them, from the same vector the image endpoint serves
// from, and the page has to ACT on it. Either half alone leaves the icon on
// the screen.
void testEmptyImageSlotIsNotDrawnAsAPicture() {
    WebServer server;
    RadioStatus withImages = sampleStatus();
    withImages.images.push_back({"sstv", 3, 2, true, 7});    // decoded something
    withImages.images.push_back({"apt", 0, 0, false, 0});    // fitted, decoded nothing
    withImages.images.push_back({"pocsag", 0, 0, false, 0});  // announced, not published
    server.setStatusProvider([withImages]() { return withImages; });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }

    // Two slots published against three in the status: the third stands for
    // the frame in which a new decoder has been announced but its picture not
    // yet encoded, which must read as "no picture" and not as a missing file.
    std::vector<WebImage> published(2);
    published[0].plugin = "sstv";
    published[0].width = 3;
    published[0].height = 2;
    published[0].complete = true;
    published[0].revision = 7;
    published[0].bmp = {'B', 'M', 1, 2, 3};
    published[1].plugin = "apt";
    server.setImages(published);

    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);

    auto status = cli.Get("/api/status");
    CHECK(static_cast<bool>(status));
    nlohmann::json images = nlohmann::json::array();
    if (status) {
        CHECK(status->status == 200);
        const nlohmann::json j = nlohmann::json::parse(status->body, nullptr, false);
        CHECK(!j.is_discarded());
        if (!j.is_discarded() && j.contains("images") && j["images"].is_array()) {
            images = j["images"];
        }
    }
    CHECK(images.size() == 3);
    if (images.size() == 3) {
        CHECK(hasPictureFlag(images[0], false));
        CHECK(!hasPictureFlag(images[1], true));
        CHECK(!hasPictureFlag(images[2], true));
    }

    // The flag and the endpoint are one fact stated twice, so whatever the
    // status says about a slot, /api/image/<i> must answer the same way.
    auto served = cli.Get("/api/image/0");
    CHECK(static_cast<bool>(served) && served->status == 200);
    auto emptySlot = cli.Get("/api/image/1");
    CHECK(static_cast<bool>(emptySlot) && emptySlot->status == 404);
    auto unpublished = cli.Get("/api/image/2");
    CHECK(static_cast<bool>(unpublished) && unpublished->status == 404);
    server.stop();

    // --- and now the page, which is where the icon actually appeared --------
    const std::string js = fetchAppJs();
    CHECK(js.find("function reflectImages(") != std::string::npos);

    const fs::path dir = scratchDir();
    if (!haveNode(dir)) {
        std::printf("SKIP testEmptyImageSlotIsNotDrawnAsAPicture (page half): "
                    "node is not on PATH\n");
        return;
    }
    const fs::path jsPath = dir / "app_images.js";
    CHECK(writeFile(jsPath, js));

    // Lifts reflectImages out of the served script and runs it against a DOM
    // small enough to fit here, then prints what it built. Extraction rather
    // than execution for the same reason the fade driver does it: the script's
    // top level touches a document node has not got.
    const char* kDriver = R"NODE(
const fs = require('fs');
const src = fs.readFileSync(process.argv[2], 'utf8');
function block(name) {
  const i = src.indexOf('function ' + name + '(');
  if (i < 0) throw new Error('missing function ' + name);
  let depth = 0, opened = false;
  for (let j = i; j < src.length; j++) {
    if (src[j] === '{') { depth++; opened = true; }
    else if (src[j] === '}') { depth--; if (opened && depth === 0) return src.slice(i, j + 1); }
  }
  throw new Error('unterminated function ' + name);
}
function letDecl(name) {
  const m = src.match(new RegExp('^let ' + name + ' = .*;$', 'm'));
  if (!m) throw new Error('missing let ' + name);
  return m[0];
}
const stub = `
function El(tag) { this.tag = tag; this.children = []; this.className = ''; }
El.prototype.appendChild = function (c) { this.children.push(c); };
Object.defineProperty(El.prototype, 'innerHTML', {
  set: function (v) { if (v === '') { this.children = []; } },
  get: function () { return ''; } });
const wrap = new El('div');
wrap.hidden = null;
wrap.classList = { toggle: function (name, on) { wrap.hidden = on; } };
const box = new El('div');
function $(id) { return id === 'imagesWrap' ? wrap : box; }
const document = { createElement: function (t) { return new El(t); } };
`;
const api = new Function(stub + '\n' + letDecl('lastImageKey') + '\n' +
                         block('reflectImages') +
                         '\nreturn { reflect: reflectImages, box: box, wrap: wrap };')();
api.reflect({ images: [
  { plugin: 'sstv', width: 320, height: 256, complete: false, revision: 5, hasPicture: true },
  { plugin: 'apt', width: 0, height: 0, complete: false, revision: 0, hasPicture: false }
] });
function dump(el) {
  return { tag: el.tag, cls: el.className,
           src: el.src === undefined ? '' : el.src,
           text: el.textContent === undefined ? '' : el.textContent,
           kids: el.children.map(dump) };
}
console.log(JSON.stringify({ hidden: api.wrap.hidden, tiles: api.box.children.map(dump) }));
)NODE";
    const fs::path driver = dir / "images_driver.js";
    CHECK(writeFile(driver, kDriver));

    std::string output;
    const int rc = runCaptured("node \"" + driver.string() + "\" \"" + jsPath.string() + "\"",
                               dir / "images.txt", output);
    if (rc != 0) {
        std::printf("images driver failed:\n%s\n", output.c_str());
    }
    CHECK(rc == 0);

    // The driver prints one line of JSON and stderr lands in the same capture,
    // so take the LAST non-blank line: a node warning ahead of it would fail
    // the parse and read as a fault in the page.
    std::string lastLine;
    {
        std::istringstream in(output);
        std::string line;
        while (std::getline(in, line)) {
            if (line.find_first_not_of(" \t\r") != std::string::npos) {
                lastLine = line;
            }
        }
    }
    const nlohmann::json built = nlohmann::json::parse(lastLine, nullptr, false);
    CHECK(!built.is_discarded());
    if (built.is_discarded()) {
        std::printf("images driver output was not JSON:\n%s\n", output.c_str());
        return;
    }
    // The panel is still SHOWN: an empty slot is a real decoder waiting, and
    // hiding it would lose the only sign that one is fitted at all. Read as a
    // json rather than through value(), which throws on the null this starts
    // as if the toggle never ran.
    const nlohmann::json hidden =
        built.contains("hidden") ? built["hidden"] : nlohmann::json();
    CHECK(hidden.is_boolean() && hidden.get<bool>() == false);

    nlohmann::json tiles = nlohmann::json::array();
    if (built.contains("tiles") && built["tiles"].is_array()) {
        tiles = built["tiles"];
    }
    CHECK(tiles.size() == 2);
    if (tiles.size() == 2) {
        // The slot with pixels is drawn as a picture, aimed at its own index
        // and revision, and captioned with the size it really is.
        CHECK(countTag(tiles[0], "img") == 1u);
        CHECK(childWithTag(tiles[0], "img").value("src", std::string()) ==
              "/api/image/0?rev=5");
        CHECK(childWithClass(tiles[0], "cap").value("text", std::string()) ==
              "sstv  320x256  (receiving)");

        // The empty slot keeps its place and says what it is. No <img>
        // anywhere in it - there is nothing at /api/image/1 to put in one -
        // and its caption names the decoder and stops there. The two absence
        // checks are the rule itself, written down: no size where there is no
        // picture, and no claim that anything is being received.
        CHECK(countTag(tiles[1], "img") == 0u);
        const std::string emptyCap =
            childWithClass(tiles[1], "cap").value("text", std::string());
        CHECK(emptyCap == "apt");
        CHECK(emptyCap.find("receiving") == std::string::npos);
        CHECK(emptyCap.find("0x0") == std::string::npos);
        // And it is not simply blank: the stand-in element is there, saying so
        // in words. empty(), not is_null() - a missing child comes back as an
        // empty object from the helper above, and is_null() would pass on it.
        const nlohmann::json placeholder = childWithClass(tiles[1], "none");
        CHECK(!placeholder.empty());
        CHECK(placeholder.value("text", std::string()) == "no picture yet");
    }
}

// THE BROWSER'S WATERFALL IS A MEASUREMENT, and until this test it was the
// only one of the three in this product with nothing holding it to that.
//
// The rule is the same one tests/test_waterfall_view.cpp pins for the desktop:
// a waterfall encodes signal strength as brightness, so a STRONGER signal must
// never render DARKER than a weaker one. Break that and the picture still
// looks like a waterfall - it just answers the question wrongly, everywhere,
// with nothing on screen to say so.
//
// It is checked here rather than assumed because this ramp has already been
// rewritten once: it was a blue-to-red jet map, and was re-toned to phosphor
// so the page and the desktop read as one instrument. That change was correct
// and it was also exactly the kind of change that can quietly cost the
// property, since the old table happened to be monotone too.
//
// The endpoints are pinned as literals against the DESKTOP's documented
// anchors rather than by calling waterfallColor(): this test binary does not
// link the GUI, and dragging imgui into the web suite to compare five bytes
// would be a worse trade than writing them down with the reason.
void testServedWaterfallRampIsMonotone() {
    const std::string js = fetchAppJs();
    CHECK(js.find("function colormap(") != std::string::npos);
    CHECK(js.find("const WF_STOPS = ") != std::string::npos);

    const fs::path dir = scratchDir();
    if (!haveNode(dir)) {
        std::printf("SKIP testServedWaterfallRampIsMonotone: node is not on PATH\n");
        return;
    }
    const fs::path jsPath = dir / "app_wf.js";
    CHECK(writeFile(jsPath, js));

    // Lifts the table and the interpolator out of the served script and runs
    // the real one, rather than re-implementing it here - a re-implementation
    // would only ever prove that two copies of my own arithmetic agree.
    //
    // The result goes through a Uint8ClampedArray because that is what the
    // page writes into, and its rounding is half-to-EVEN. Checking the floats
    // instead would pass on a table whose rounded output dips.
    const char* kDriver = R"NODE(
const fs = require('fs');
const src = fs.readFileSync(process.argv[2], 'utf8');
function block(name) {
  const i = src.indexOf('function ' + name + '(');
  if (i < 0) throw new Error('missing function ' + name);
  let depth = 0, opened = false;
  for (let j = i; j < src.length; j++) {
    if (src[j] === '{') { depth++; opened = true; }
    else if (src[j] === '}') { depth--; if (opened && depth === 0) return src.slice(i, j + 1); }
  }
  throw new Error('unterminated function ' + name);
}
function decl(name) {
  const m = src.match(new RegExp('^const ' + name + ' = .*;$', 'm'));
  if (!m) throw new Error('missing const ' + name);
  return m[0];
}
const prelude = [decl('WF_STOPS'), block('colormap')].join(String.fromCharCode(10));
const cm = new Function(prelude + String.fromCharCode(10) + 'return colormap;')();
const px = new Uint8ClampedArray(3);
const out = [];
for (let n = 0; n < 256; n++) {
  const c = cm(n / 255);
  px[0] = c[0]; px[1] = c[1]; px[2] = c[2];
  out.push(px[0] + ' ' + px[1] + ' ' + px[2]);
}
console.log(out.join(String.fromCharCode(10)));
)NODE";
    const fs::path driver = dir / "wf_driver.js";
    CHECK(writeFile(driver, kDriver));

    std::string output;
    const int rc = runCaptured(
        "node \"" + driver.string() + "\" \"" + jsPath.string() + "\"", dir / "wf.txt", output);
    if (rc != 0) {
        std::printf("waterfall driver failed:\n%s\n", output.c_str());
    }
    CHECK(rc == 0);

    struct Rgb {
        int r = 0;
        int g = 0;
        int b = 0;
    };
    std::vector<Rgb> ramp;
    {
        std::istringstream in(output);
        Rgb c;
        while (in >> c.r >> c.g >> c.b) {
            ramp.push_back(c);
        }
    }
    // The size is checked FIRST and every index below is inside a block that
    // the size has already satisfied - never an assertion guarded by a size
    // CHECK that would then read out of bounds in exactly the failing run.
    CHECK(ramp.size() == 256u);
    if (ramp.size() != 256u) {
        return;
    }

    // The desktop's own anchors, from gui/waterfall_view.hpp's documented
    // contract: quiet phosphor at the floor, cream at full scale. The floor is
    // deliberately NOT black - a signal a few dB above the noise has to stay
    // visible against the panel behind it.
    CHECK(ramp.front().r == 6 && ramp.front().g == 20 && ramp.front().b == 10);
    CHECK(ramp.back().r == 240 && ramp.back().g == 235 && ramp.back().b == 180);

    // BT.601 luma, the same measure the desktop's test uses, across every one
    // of the 256 levels the page can actually emit.
    const auto luma = [](const Rgb& c) {
        return 0.299 * static_cast<double>(c.r) + 0.587 * static_cast<double>(c.g) +
               0.114 * static_cast<double>(c.b);
    };
    int dips = 0;
    for (std::size_t i = 1; i < ramp.size(); ++i) {
        if (luma(ramp[i]) < luma(ramp[i - 1]) - 1e-9) {
            if (dips < 4) {
                std::printf("waterfall ramp darkens at %zu: %.2f -> %.2f\n", i,
                            luma(ramp[i - 1]), luma(ramp[i]));
            }
            ++dips;
        }
    }
    CHECK(dips == 0);
    // And it must actually SPAN a range: a table that never darkens but also
    // never brightens would pass the check above and encode nothing.
    CHECK(luma(ramp.back()) - luma(ramp.front()) > 150.0);
}

// A plugin holding the speakers has to be VISIBLE from the browser, because
// the browser is the client that cannot see the bench.
//
// While a plugin declaring CASCADE_CAP_AUDIO_OUT is playing, its audio
// REPLACES the demodulated audio above the sink - so /api/audio carries the
// decoder and the frequency readout on the same page names a carrier nobody
// is listening to. Without a field saying which, a remote listener has no way
// at all to tell a decoded DAB programme from the radio having wandered, and
// no way to tell a decoder that cannot keep up (the plugin gap counters) from
// a device that is starving (audioUnderruns, published beside them).
//
// The other half of this test is that the audio-health block did not LOSE
// anything on the way: a page written against 0.92.0 reads these five names
// and would go silently blank on a rename, which is the failure mode a status
// endpoint has to be held to by name rather than by eye.
void testPluginAudioSourceReachesTheBrowser() {
    RadioStatus playing = sampleStatus();
    playing.audioUnderruns = 4;
    playing.audioPrimingCallbacks = 9;
    playing.audioRingMs = 41.0;
    playing.audioRingCapacityMs = 200.0;
    playing.audioLeadMs = 480;   // 0.99.73: the buffer in force (the Sinks rail's number)
    playing.audioSource = "Fake DAB";
    playing.audioPluginGaps = 3;
    playing.audioPluginGapFrames = 480;

    WebServer server;
    server.setStatusProvider([playing]() { return playing; });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);

    auto status = cli.Get("/api/status");
    CHECK(static_cast<bool>(status));
    if (status) {
        CHECK(status->status == 200);
        const nlohmann::json j = nlohmann::json::parse(status->body, nullptr, false);
        CHECK(!j.is_discarded());
        if (!j.is_discarded()) {
            CHECK(j.contains("audioSource"));
            CHECK(j.value("audioSource", std::string()) == "Fake DAB");
            CHECK(j.value("audioPluginGaps", 0ULL) == 3ULL);
            CHECK(j.value("audioPluginGapFrames", 0ULL) == 480ULL);
            // Every figure the audio-health block carried before, still
            // carried, under the same names and beside the new pair.
            CHECK(j.value("audioUnderruns", 0ULL) == 4ULL);
            CHECK(j.value("audioPrimingCallbacks", 0ULL) == 9ULL);
            CHECK(j.value("audioRingMs", -1.0) == 41.0);
            CHECK(j.value("audioRingCapacityMs", -1.0) == 200.0);
            // The buffer in force, milliseconds (0.99.73), beside the ring it sits in.
            CHECK(j.contains("audioLeadMs"));
            CHECK(j.value("audioLeadMs", -1) == 480);
            CHECK(j.contains("audioMutedBy"));
        }
    }
    server.stop();

    // AND THE ORDINARY CASE SAYS SO OUT LOUD. The receiver's own audio is
    // playing, and the field is present and EMPTY rather than absent: a page
    // that had to treat a missing key as "the receiver" could not tell this
    // build from one too old to know the question.
    WebServer plain;
    plain.setStatusProvider([]() { return sampleStatus(); });
    const int plainPort = startOnFreePort(plain, loopbackConfig(), error);
    CHECK(plainPort > 0);
    if (plainPort <= 0) {
        return;
    }
    httplib::Client plainCli("127.0.0.1", plainPort);
    plainCli.set_connection_timeout(5, 0);
    plainCli.set_read_timeout(5, 0);
    auto plainStatus = plainCli.Get("/api/status");
    CHECK(static_cast<bool>(plainStatus));
    if (plainStatus) {
        const nlohmann::json j = nlohmann::json::parse(plainStatus->body, nullptr, false);
        CHECK(!j.is_discarded());
        if (!j.is_discarded()) {
            CHECK(j.contains("audioSource"));
            CHECK(j.value("audioSource", std::string("unset")).empty());
            CHECK(j.value("audioPluginGaps", 1ULL) == 0ULL);
            CHECK(j.value("audioPluginGapFrames", 1ULL) == 0ULL);
        }
    }
    plain.stop();
}

// --- THE REMOTE TRANSMIT KEY (0.95.1) ---------------------------------------
//
// The one control in this API that puts RF out of a connector, so it is the
// one whose REFUSALS matter more than its acceptance. Everything below is
// driven over a real socket against a status provider that decides whether a
// transmitter exists - there is no radio here and nothing on this bench may
// transmit.

RadioStatus statusWithTransmitter() {
    RadioStatus s = sampleStatus();
    s.transmitAvailable = true;
    return s;
}

void testRemoteKeyRefusedWithNoTransmitter() {
    WebServer server;
    // The default: a receiver with no transmitter open, which is every
    // installation of this product that has never had a Pluto plugged in.
    server.setStatusProvider([]() { return sampleStatus(); });
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);

    auto refused = cli.Post("/api/control", "{\"transmitPtt\":true}", "application/json");
    CHECK(static_cast<bool>(refused));
    if (refused) {
        // 409, not 400: the request is well formed and would be honoured on a
        // receiver with a transmitter open. And a SENTENCE, not a bare status
        // - the page shows this to a person. (The sentence is pinned BYTE FOR BYTE since 5d: the gate is the UX check, the engine's key rules
        // the decision, and the words are what the page shows.)
        CHECK(refused->status == 409);
        const nlohmann::json j = nlohmann::json::parse(refused->body, nullptr, false);
        CHECK(!j.is_discarded());
        const std::string msg =
            j.is_discarded() ? std::string() : j.value("error", std::string());
        std::printf("remote key with no transmitter: %d \"%s\"\n", refused->status,
                    msg.c_str());
        CHECK(msg.find("no transmitter") != std::string::npos);
        CHECK(msg == "the key cannot be closed from here: there is no transmitter open, or remote transmit is not allowed at the desk");
    }
    // AND NOTHING WAS HANDED OVER. A refusal that still left the request with the engine would be a key closed one pass later, which is
    // the whole failure this endpoint exists to prevent.
    CHECK(log->batchCount() == 0);

    // A RELEASE IS NEVER REFUSED, whatever the status says. The page sends
    // false on blur, on visibilitychange and on pointerup, and a release that
    // could be rejected because the transmitter had just gone away would be a
    // release that never reached the application.
    auto release = cli.Post("/api/control", "{\"transmitPtt\":false}", "application/json");
    CHECK(static_cast<bool>(release));
    if (release) {
        CHECK(release->status == 202);
    }
    CHECK(log->batchCount() == 1);
    if (log->batchCount() == 1) {
        const std::vector<std::uint32_t> ops = log->opsOf(0);
        CHECK(ops.size() == 1 && ops[0] == FOXAPI_OP_TX_PTT);
        CHECK(log->batch(0)[0].c.ival[0] == 0);
    }

    server.stop();
}

void testRemoteKeyReachesTheSessionWhenATransmitterIsOpen() {
    WebServer server;
    server.setStatusProvider([]() { return statusWithTransmitter(); });
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);

    auto ok = cli.Post("/api/control", "{\"transmitPtt\":true}", "application/json");
    CHECK(static_cast<bool>(ok));
    if (ok) {
        CHECK(ok->status == 202);
    }
    CHECK(log->batchCount() == 1);
    if (log->batchCount() == 1) {
        const std::vector<std::uint32_t> ops = log->opsOf(0);
        CHECK(ops.size() == 1 && ops[0] == FOXAPI_OP_TX_PTT);
        CHECK(log->batch(0)[0].c.ival[0] == 1);
    }
    // THE KEY IS THE LAST OF A REQUEST'S COMMANDS, however the fields were written.
    auto both = cli.Post("/api/control", "{\"transmitPtt\":true,\"volume\":0.5,\"centerHz\":100000000}", "application/json");
    CHECK(static_cast<bool>(both));
    CHECK(log->batchCount() == 2);
    if (log->batchCount() == 2) {
        const std::vector<std::uint32_t> ops = log->opsOf(1);
        CHECK(!ops.empty() && ops.back() == FOXAPI_OP_TX_PTT);
    }

    // The latch is refused at the parse, so it never reaches the gate above -
    // and it is refused as a DECISION rather than as an unknown field.
    auto latch = cli.Post("/api/control", "{\"transmitLatch\":true}", "application/json");
    CHECK(static_cast<bool>(latch));
    if (latch) {
        CHECK(latch->status == 400);
        const nlohmann::json j = nlohmann::json::parse(latch->body, nullptr, false);
        const std::string msg =
            j.is_discarded() ? std::string() : j.value("error", std::string());
        std::printf("remote latch: %d \"%s\"\n", latch->status, msg.c_str());
        CHECK(msg.find("latch") != std::string::npos);
    }
    CHECK(log->batchCount() == 2);

    server.stop();
}

void testStoppingTheServerClosesTheSessionThatHoldsTheKey() {
    // Was testStoppingTheServerReleasesTheKey: the stop QUEUED a transmitPtt=false for the application to find. It queues nothing now (there
    // is no queue): the server's engine session closes when the server stops, and the engine's key rules open the key a closed session held
    // at the start of the next pass (tests/test_remote_key_release.cpp B and E hold that against the real engine).
    WebServer server;
    server.setStatusProvider([]() { return statusWithTransmitter(); });
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    {
        httplib::Client cli("127.0.0.1", port);
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(5, 0);
        auto ok = cli.Post("/api/control", "{\"transmitPtt\":true}", "application/json");
        CHECK(static_cast<bool>(ok));
    }
    // The engine has the key request, and the browser is (as far as this server knows) holding the key.
    CHECK(log->batchCount() == 1);
    CHECK(log->closed.load() == 0);

    // NOW THE SERVER STOPS - the settings panel turning it off, the password changing, the application shutting down. The browser is
    // still holding the key and can no longer say so, so the server lets the engine know the only way it can: its session closes. NOTHING
    // is handed over by the stop itself - no synthetic release, no second batch - and the session is closed exactly once.
    server.stop();
    CHECK(log->closed.load() == 1);
    CHECK(log->batchCount() == 1);
    std::printf("web server stop closed %d session(s) and handed over %zu more batch(es)\n", log->closed.load(), log->batchCount() - 1);
}

void testTransmitStatusFieldsReachTheBrowser() {
    WebServer server;
    RadioStatus onAir = sampleStatus();
    onAir.transmitting = true;
    onAir.transmitAvailable = true;
    onAir.transmitRemoteHoldMs = 1750;
    server.setStatusProvider([onAir]() { return onAir; });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);
    auto res = cli.Get("/api/status");
    CHECK(static_cast<bool>(res));
    if (res) {
        const nlohmann::json j = nlohmann::json::parse(res->body, nullptr, false);
        CHECK(!j.is_discarded());
        if (!j.is_discarded()) {
            CHECK(j.contains("transmitting"));
            CHECK(j.contains("transmitAvailable"));
            CHECK(j.contains("transmitRemoteHold"));
            CHECK(j.value("transmitting", false));
            CHECK(j.value("transmitAvailable", false));
            CHECK(j.value("transmitRemoteHold", 0) == 1750);
        }
    }
    server.stop();

    // THE ORDINARY CASE SAYS SO OUT LOUD, present and false rather than
    // absent: a page that had to treat a missing key as "no transmitter"
    // could not tell this build from one too old to know the question.
    WebServer quiet;
    quiet.setStatusProvider([]() { return sampleStatus(); });
    const int quietPort = startOnFreePort(quiet, loopbackConfig(), error);
    CHECK(quietPort > 0);
    if (quietPort <= 0) {
        return;
    }
    httplib::Client quietCli("127.0.0.1", quietPort);
    quietCli.set_connection_timeout(5, 0);
    quietCli.set_read_timeout(5, 0);
    auto quietRes = quietCli.Get("/api/status");
    CHECK(static_cast<bool>(quietRes));
    if (quietRes) {
        const nlohmann::json j = nlohmann::json::parse(quietRes->body, nullptr, false);
        CHECK(!j.is_discarded());
        if (!j.is_discarded()) {
            CHECK(j.contains("transmitAvailable"));
            CHECK(!j.value("transmitAvailable", true));
            CHECK(j.value("transmitRemoteHold", -1) == 0);
        }
    }
    quiet.stop();
}

// The key on the page, structurally - the same kind of check the map's pointer
// bindings get, and for the same reason: every token below is load-bearing for
// "a key that is HELD, and that lets go of itself".
void testThePageKeyIsHeldAndReleases() {
    const std::string js = fetchAppJs();
    CHECK(js.size() > 10000u);

    // It repeats while held, at the cadence the transmitter's hold is sized
    // against. A key sent once would open two seconds later, mid-sentence.
    CHECK(js.find("const PTT_REPEAT_MS = 500;") != std::string::npos);
    CHECK(js.find("setInterval(() => { pttSend(true); }, PTT_REPEAT_MS)") !=
          std::string::npos);
    CHECK(js.find("control({ transmitPtt: on })") != std::string::npos);
    // Pressed by pointer AND by touch.
    CHECK(js.find("b.addEventListener('pointerdown', pttPress)") != std::string::npos);
    CHECK(js.find("b.addEventListener('touchstart', pttPress, { passive: false })") !=
          std::string::npos);
    // Released by everything that can mean "this browser has stopped being a
    // hand on a key" - and released on the WINDOW, not on the button, or a
    // thumb dragged off the key would never deliver its pointerup.
    CHECK(js.find("window.addEventListener('pointerup', pttRelease)") != std::string::npos);
    CHECK(js.find("window.addEventListener('pointercancel', pttRelease)") !=
          std::string::npos);
    CHECK(js.find("window.addEventListener('blur', pttRelease)") != std::string::npos);
    CHECK(js.find("document.addEventListener('visibilitychange'") != std::string::npos);
    // The disabled state says WHY - since engine stage 4 either reason: no
    // transmitter, or the desk has not allowed remote transmit - and the page
    // lets go by itself when either goes away underneath a held key.
    CHECK(js.find("'not available - no transmitter open, or remote transmit not allowed at the desk'") !=
          std::string::npos);
    CHECK(js.find("if (!avail && pttDown) pttRelease();") != std::string::npos);
    // And the listeners are actually attached at load.
    CHECK(js.find("\npttSetup();") != std::string::npos);

    // THE SENTENCE IS THE DESKTOP'S SENTENCE, character for character. It is
    // the one piece of text in this product that is not about the product, and
    // two surfaces of the same transmitter must not say different things about
    // whose responsibility the radiation is.
    WebServer server;
    server.setStatusProvider([]() { return sampleStatus(); });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);
    auto page = cli.Get("/");
    CHECK(static_cast<bool>(page));
    if (page) {
        CHECK(page->status == 200);
        CHECK(page->body.find("id=\"ptt\"") != std::string::npos);
        // Disabled in the SERVED page, so a browser that never completes a
        // status poll cannot key anything.
        CHECK(page->body.find("id=\"ptt\" class=\"ptt\" disabled") != std::string::npos);
        const bool sameWords =
            page->body.find(cascade::gui::kTxLicenceNotice) != std::string::npos;
        std::printf("the page carries the desktop's licence sentence: %s\n",
                    sameWords ? "yes" : "NO");
        CHECK(sameWords);
    }
    server.stop();
}

// LOSING THE SESSION WHILE THE KEY IS HELD LETS GO OF IT.
//
// A web password changed at the desk (which revokes every session) or a
// session reaching its lifetime while somebody holds the browser's PTT: the
// next keep-alive POST answers 401, and control() stops the pollers and shows
// the sign-in form. Before 0.99.35 it did nothing about the key - and the ONE
// automatic release, reflectTransmit()'s "no transmitter" check, runs only
// from the status poller that 401 had just stopped. So pttTimer went on
// POSTing {transmitPtt:true} twice a second into a page showing its sign-in
// form, until the pointer happened to come up.
//
// Behavioural, through the SERVED functions: pttPress, pttRelease, pttSend,
// control and stopPolling are lifted out of /app.js and run under node against
// a fetch that answers 401 and timers the driver owns, so "is the keep-alive
// still live" is a count of intervals rather than a guess about time.
void testLosingTheSessionMidHoldLetsGoOfTheKey() {
    const std::string js = fetchAppJs();
    CHECK(js.size() > 10000u);

    const fs::path dir = scratchDir();
    if (!haveNode(dir)) {
        std::printf("SKIP testLosingTheSessionMidHoldLetsGoOfTheKey: node is not on PATH\n");
        return;
    }
    const fs::path jsPath = dir / "app_ptt401.js";
    CHECK(writeFile(jsPath, js));

    const char* kDriver = R"NODE(
const fs = require('fs');
const src = fs.readFileSync(process.argv[2], 'utf8');
// One function's source, with its `async` if it has one.
function block(name) {
  let i = src.indexOf('function ' + name + '(');
  if (i < 0) throw new Error('missing function ' + name);
  if (src.slice(i - 6, i) === 'async ') i -= 6;
  let depth = 0, opened = false;
  for (let j = i; j < src.length; j++) {
    if (src[j] === '{') { depth++; opened = true; }
    else if (src[j] === '}') { depth--; if (opened && depth === 0) return src.slice(i, j + 1); }
  }
  throw new Error('unterminated function ' + name);
}
function line(prefix) {
  const i = src.indexOf('\n' + prefix);
  if (i < 0) throw new Error('missing ' + prefix);
  return src.slice(i + 1, src.indexOf('\n', i + 1));
}
const stubs = `
const live = new Map(); let nextId = 1;
function setInterval(fn, ms) { const id = nextId++; live.set(id, fn); return id; }
function clearInterval(id) { live.delete(id); }
function setTimeout(fn, ms) { return 0; }
const posts = [];
let sessionChecks = 0;
async function fetch(url, opts) {
  posts.push(JSON.parse(opts.body));
  return { status: 401, ok: false, json: async () => ({}) };
}
async function refreshSession() { sessionChecks++; }
function setLinkUp(up) {}
function pollStatus() {}
function El() { this.disabled = false; this.textContent = '';
  this.classList = { add() {}, remove() {}, toggle() {} }; }
const els = { ptt: new El(), ctlError: new El() };
function $(id) { return els[id] || new El(); }
let timer = null;
let es = null, esRetry = null;  // the live-update stream (feat/web-bookmarks): stopPolling lets go of it
`;
const prelude = [stubs, line('const PTT_REPEAT_MS'), line('let pttDown'),
                 line('let specTimer'), block('pttSend'), block('pttPress'),
                 block('pttRelease'), block('control'), block('stopEvents'), block('stopPolling')].join('\n');
const run = new Function(prelude + `
return async function () {
  // The page is signed in and polling, and somebody is holding the key.
  timer = setInterval(() => {}, 250);
  specTimer = setInterval(() => {}, 66);
  pttPress({ cancelable: false });
  const heldBefore = pttDown;
  // Let the first keep-alive's 401 land and everything it awaits settle.
  for (let k = 0; k < 50; k++) await new Promise((r) => setImmediate(r));
  const postsAt401 = posts.length;
  // Time passes: every interval that is still live fires, twice.
  for (let round = 0; round < 2; round++) {
    for (const fn of Array.from(live.values())) fn();
    for (let k = 0; k < 50; k++) await new Promise((r) => setImmediate(r));
  }
  const keyedAfter = posts.slice(postsAt401).filter((p) => p.transmitPtt === true).length;
  const released = posts.filter((p) => p.transmitPtt === false).length;
  return 'heldBefore=' + (heldBefore ? 1 : 0) + ' pttDown=' + (pttDown ? 1 : 0) +
         ' live=' + live.size + ' keyedAfter401=' + keyedAfter + ' released=' + released +
         ' sessionChecks=' + sessionChecks;
};`)();
run().then((s) => console.log(s)).catch((e) => { console.error(e); process.exit(2); });
)NODE";
    const fs::path driver = dir / "ptt401_driver.js";
    CHECK(writeFile(driver, kDriver));

    std::string output;
    const int rc = runCaptured("node \"" + driver.string() + "\" \"" + jsPath.string() + "\"",
                               dir / "ptt401.txt", output);
    std::printf("session lost mid-hold: %s", output.c_str());
    CHECK(rc == 0);
    // THE CONTROL: the key really was held when the session went.
    CHECK(output.find("heldBefore=1") != std::string::npos);
    // And the 401 was seen as a lost session, which is the path under test.
    CHECK(output.find("sessionChecks=0") == std::string::npos);
    // THE CHECKS THIS TEST EXISTS FOR: the page let go of the key, nothing is
    // left ticking - not the keep-alive, not the pollers - and no assertion of
    // the key was sent after the server said the session had gone.
    CHECK(output.find("pttDown=0") != std::string::npos);
    CHECK(output.find("live=0") != std::string::npos);
    CHECK(output.find("keyedAfter401=0") != std::string::npos);
}

}  // namespace

// LANE MU1 (0.99.120): a plugin that holds the receiver's sound is not a mute. The page's badge says who has the sound, and the MUTE lamp follows the
// user's own mute (status.muted) and nothing else - a lit lamp the MUTE button cannot put out is what the owner reported (9 Dec 2026).
void testPageDoesNotCallAPluginsHoldAMute() {
    WebServer server;
    server.setStatusProvider([]() {
        RadioStatus s = sampleStatus();
        s.audioMutedBy = "Programme Audio Fixture";
        return s;
    });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);
    auto js = cli.Get("/app.js");
    CHECK(static_cast<bool>(js));
    if (js) {
        CHECK(js->body.find("has the sound") != std::string::npos);
        CHECK(js->body.find("'muted by '") == std::string::npos);
        // The lamp is lit by the user's mute alone: the old rule also lit it for audioMutedBy.
        CHECK(js->body.find("lamp('lampMute', !!s.muted, 'warn')") != std::string::npos);
        CHECK(js->body.find("!!s.muted || !!s.audioMutedBy") == std::string::npos);
    }
    auto st = cli.Get("/api/status");
    CHECK(static_cast<bool>(st));
    if (st) {
        const auto j = nlohmann::json::parse(st->body, nullptr, false);
        CHECK(j.is_object() && j.value("audioMutedBy", std::string()) == "Programme Audio Fixture");
        CHECK(j.is_object() && j.contains("muted") && !j["muted"].get<bool>());
    }
    server.stop();
}

// LANE MU2 (0.99.120): a data decoder (ADS-B, AIS) holds the receiver's sound off and has no sound to play. The status document names which of the holders have sound of
// their own and which are data decoders (audioMutedOwnSound, audioMutedDataOnly: additive, audioMutedBy still names them all), and the page's badge says "Sound is off
// while ... is decoding; it has no sound to play." for the data decoders, "has the sound" for the others. The badge's own lines are lifted out of the served page and RUN
// under node against each case.
void testPageSaysADataDecoderHasNoSound() {
    WebServer server;
    server.setStatusProvider([]() {
        RadioStatus s = sampleStatus();
        s.audioMutedBy = "ADS-B Aircraft Decoder and DAB Radio";
        s.audioMutedDataOnly = {"ADS-B Aircraft Decoder"};
        s.audioMutedOwnSound = {"DAB Radio"};
        return s;
    });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);
    auto st = cli.Get("/api/status");
    CHECK(static_cast<bool>(st));
    if (st) {
        const auto j = nlohmann::json::parse(st->body, nullptr, false);
        CHECK(j.is_object() && j.value("audioMutedBy", std::string()) == "ADS-B Aircraft Decoder and DAB Radio");   // unchanged: all of them
        CHECK(j.is_object() && j.contains("audioMutedDataOnly") && j["audioMutedDataOnly"] == nlohmann::json::array({"ADS-B Aircraft Decoder"}));
        CHECK(j.is_object() && j.contains("audioMutedOwnSound") && j["audioMutedOwnSound"] == nlohmann::json::array({"DAB Radio"}));
    }
    server.stop();

    const std::string js = fetchAppJs();
    CHECK(js.find("Sound is off while ") != std::string::npos);
    const fs::path dir = scratchDir();
    if (!haveNode(dir)) {
        std::printf("SKIP testPageSaysADataDecoderHasNoSound (page half): node is not on PATH\n");
        return;
    }
    const fs::path jsPath = dir / "app_badge.js";
    CHECK(writeFile(jsPath, js));
    static const char kDriver[] = R"NODE(
const fs = require('fs');
const src = fs.readFileSync(process.argv[2], 'utf8');
// the badge's lines, from "const mb = $('mutedBy');" to the one that sets its text
const a = src.indexOf("const mb = $('mutedBy');");
const endMark = 'mb.textContent = holdText;';
const b = src.indexOf(endMark, a);
if (a < 0 || b < 0) { throw new Error('the badge lines are not in the page'); }
const snippet = src.slice(a, b + endMark.length);
const badge = new Function('s', '$', snippet + '\nreturn mb.textContent;');
const el = () => ({ textContent: '', classList: { toggle() {} } });
const box = el();
const say = (s) => badge(s, () => box);
console.log(JSON.stringify([
  say({ audioMutedBy: '' }),
  say({ audioMutedBy: 'DAB Radio' }),
  say({ audioMutedBy: 'DAB Radio', audioMutedOwnSound: ['DAB Radio'], audioMutedDataOnly: [] }),
  say({ audioMutedBy: 'ADS-B Aircraft Decoder', audioMutedOwnSound: [], audioMutedDataOnly: ['ADS-B Aircraft Decoder'] }),
  say({ audioMutedBy: 'ADS-B Aircraft Decoder and AIS Ship Decoder', audioMutedOwnSound: [], audioMutedDataOnly: ['ADS-B Aircraft Decoder', 'AIS Ship Decoder'] }),
  say({ audioMutedBy: 'ADS-B Aircraft Decoder and DAB Radio', audioMutedOwnSound: ['DAB Radio'], audioMutedDataOnly: ['ADS-B Aircraft Decoder'] }),
]));
)NODE";
    const fs::path driver = dir / "badge_driver.js";
    CHECK(writeFile(driver, kDriver));
    std::string output;
    const int rc = runCaptured("node \"" + driver.string() + "\" \"" + jsPath.string() + "\"", dir / "badge.txt", output);
    if (rc != 0) { std::printf("badge driver failed:\n%s\n", output.c_str()); }
    CHECK(rc == 0);
    std::string lastLine;
    {
        std::istringstream in(output);
        std::string line;
        while (std::getline(in, line)) {
            if (line.find_first_not_of(" \t\r") != std::string::npos) { lastLine = line; }
        }
    }
    const nlohmann::json said = nlohmann::json::parse(lastLine, nullptr, false);
    CHECK(said.is_array() && said.size() == 6u);
    if (said.is_array() && said.size() == 6u) {
        const std::string off1 = "Sound is off while ADS-B Aircraft Decoder is decoding; it has no sound to play.";
        CHECK(said[0] == "");
        CHECK(said[1] == "DAB Radio has the sound");   // an older engine: no lists, every holder as before
        CHECK(said[2] == "DAB Radio has the sound");   // a plugin with sound of its own: lane MU1's wording
        CHECK(said[3] == off1);
        CHECK(said[4] == "Sound is off while ADS-B Aircraft Decoder and AIS Ship Decoder is decoding; it has no sound to play.");
        CHECK(said[5] == "DAB Radio has the sound. " + off1);   // one of each kind: a sentence each
    }
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// feat/web-bookmarks: the page's MUTE and START/STOP, and the live-update stream (GET /api/events)
// ---------------------------------------------------------------------------------------------------------------------------------------

// START/STOP and MUTE reach the engine's session as the ops the window's own buttons send; a mute that is not a JSON boolean is refused before
// it reaches anything; and the user's mute is in the status the page reads, so a mute set at the desk shows on the page.
void testStartStopAndMuteGoToTheSession() {
    std::atomic<bool> muted{false};
    WebServer server;
    server.setStatusProvider([&muted]() {
        RadioStatus s = sampleStatus();
        s.muted = muted.load();
        return s;
    });
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) {
        return;
    }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(5, 0);

    // Start/Stop (survey row 33's first half) already works: proved here, not assumed.
    auto stop = cli.Post("/api/control", "{\"running\":false}", "application/json");
    CHECK(static_cast<bool>(stop));
    if (stop) { CHECK(stop->status == 202); }
    auto start = cli.Post("/api/control", "{\"running\":true}", "application/json");
    CHECK(static_cast<bool>(start));
    CHECK(log->batchCount() == 2);
    if (log->batchCount() == 2) {
        CHECK(log->opsOf(0) == std::vector<std::uint32_t>{FOXAPI_OP_RUN});
        CHECK(log->batch(0)[0].c.ival[0] == 0);
        CHECK(log->opsOf(1) == std::vector<std::uint32_t>{FOXAPI_OP_RUN});
        CHECK(log->batch(1)[0].c.ival[0] == 1);
    }

    // Mute on, mute off: FOXAPI_OP_SET_MUTED with 1 and 0, the op the window's MUTE key sends.
    auto on = cli.Post("/api/control", "{\"muted\":true}", "application/json");
    CHECK(static_cast<bool>(on));
    if (on) { CHECK(on->status == 202); }
    auto off = cli.Post("/api/control", "{\"muted\":false}", "application/json");
    CHECK(static_cast<bool>(off));
    CHECK(log->batchCount() == 4);
    if (log->batchCount() == 4) {
        CHECK(log->opsOf(2) == std::vector<std::uint32_t>{FOXAPI_OP_SET_MUTED});
        CHECK(log->batch(2)[0].c.ival[0] == 1);
        CHECK(log->opsOf(3) == std::vector<std::uint32_t>{FOXAPI_OP_SET_MUTED});
        CHECK(log->batch(3)[0].c.ival[0] == 0);
    }

    // A mute that is not a boolean is a client bug: 400, and nothing reaches the session.
    for (const char* bad : {"{\"muted\":\"yes\"}", "{\"muted\":1}", "{\"muted\":null}"}) {
        auto r = cli.Post("/api/control", bad, "application/json");
        CHECK(static_cast<bool>(r));
        if (r) { CHECK(r->status == 400); }
    }
    CHECK(log->batchCount() == 4);

    // The status the page polls (and the stream pushes) carries the user's mute, and follows the desk.
    for (const bool want : {false, true, false}) {
        muted.store(want);
        auto st = cli.Get("/api/status");
        CHECK(static_cast<bool>(st));
        if (st) {
            const auto j = nlohmann::json::parse(st->body, nullptr, false);
            CHECK(j.is_object() && j.contains("muted") && j["muted"].is_boolean() && j["muted"].get<bool>() == want);
        }
    }

    // HAND-OFF PROBE (informational, not a check): the engine refuses an op that is not on the web session's profile
    // (src/engine/fox_engine_api.cpp, kWebProfile). Until FOXAPI_OP_SET_MUTED is on it the page's button is answered DENIED by the engine,
    // whatever this server does. docs/feature-records/web-bookmarks.md, HAND-OFF.
    {
        bool onProfile = false;
        for (const std::uint32_t op : cascade::engine::internalProfileOps(cascade::engine::InternalKind::Web)) {
            onProfile = onProfile || op == FOXAPI_OP_SET_MUTED;
        }
        std::printf("HAND-OFF: the engine's web profile %s FOXAPI_OP_SET_MUTED\n", onProfile ? "HOLDS" : "does NOT hold");
    }

    // The page has the button and wires it to the control route with the opposite of what it shows.
    auto page = cli.Get("/");
    CHECK(static_cast<bool>(page));
    if (page) { CHECK(page->body.find("id=\"mute\"") != std::string::npos); }
    auto js = cli.Get("/app.js");
    CHECK(static_cast<bool>(js));
    if (js) {
        CHECK(js->body.find("control({ muted: $('mute').getAttribute('aria-pressed') !== 'true' })") != std::string::npos);
        CHECK(js->body.find("s.muted ? 'Unmute' : 'Mute'") != std::string::npos);
    }
    server.stop();
}

// One browser's live-update stream, read on its own thread. close() ends the read from outside (httplib's Client::stop shuts the socket).
struct EventClient {
    std::unique_ptr<httplib::Client> cli;
    std::thread th;
    std::mutex m;
    std::string body;           // under m
    std::string contentType;    // under m
    std::atomic<int> status{0};
    std::atomic<bool> finished{false};
    std::atomic<std::int64_t> endedAtMs{0};

    static std::int64_t nowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void open(int port, httplib::Headers headers = {}) {
        cli = std::make_unique<httplib::Client>("127.0.0.1", port);
        cli->set_connection_timeout(5, 0);
        cli->set_read_timeout(60, 0);
        th = std::thread([this, headers]() {
            cli->Get(
                "/api/events", headers,
                [this](const httplib::Response& r) {
                    std::lock_guard<std::mutex> lk(m);
                    contentType = r.get_header_value("Content-Type");
                    status.store(r.status);
                    return true;
                },
                [this](const char* d, std::size_t n) {
                    std::lock_guard<std::mutex> lk(m);
                    body.append(d, n);
                    return true;
                });
            endedAtMs.store(nowMs());
            finished.store(true);
        });
    }
    std::string text() {
        std::lock_guard<std::mutex> lk(m);
        return body;
    }
    std::string type() {
        std::lock_guard<std::mutex> lk(m);
        return contentType;
    }
    static std::size_t count(const std::string& hay, const std::string& needle) {
        std::size_t n = 0;
        for (std::size_t at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + needle.size())) { ++n; }
        return n;
    }
    std::size_t events() { return count(text(), "event: status\n"); }
    // The JSON of every status event received, in order.
    std::vector<nlohmann::json> statuses() {
        std::vector<nlohmann::json> out;
        const std::string t = text();
        const std::string key = "event: status\ndata: ";
        for (std::size_t at = t.find(key); at != std::string::npos; at = t.find(key, at + key.size())) {
            const std::size_t from = at + key.size();
            const std::size_t end = t.find("\n\n", from);
            if (end == std::string::npos) { break; }  // a partial chunk: not an event yet
            out.push_back(nlohmann::json::parse(t.substr(from, end - from), nullptr, false));
        }
        return out;
    }
    void close() {
        if (cli) { cli->stop(); }
        if (th.joinable()) { th.join(); }
    }
    ~EventClient() { close(); }
};

template <typename Pred>
bool waitFor(Pred pred, int ms) {
    for (int waited = 0; waited < ms; waited += 10) {
        if (pred()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

// A client with no session, or a wrong one, gets no stream: the same gate every other route has. The listener count never moves.
void testEventsRequireAuth() {
    WebServerConfig cfg = loopbackConfig();
    cfg.passwordRecord = realRecord();
    WebServer server;
    server.setStatusProvider([]() { return sampleStatus(); });
    std::string error;
    const int port = startOnFreePort(server, cfg, error);
    CHECK(port > 0);
    if (port <= 0) { return; }

    EventClient none;
    none.open(port);
    CHECK(waitFor([&] { return none.finished.load(); }, 3000));
    CHECK(none.status.load() == 401);
    CHECK(none.type().find("text/event-stream") == std::string::npos);
    CHECK(none.events() == 0);

    EventClient forged;
    forged.open(port, {{"Cookie", "foxsdr_session=not-a-real-token"}});
    CHECK(waitFor([&] { return forged.finished.load(); }, 3000));
    CHECK(forged.status.load() == 401);
    CHECK(forged.events() == 0);
    CHECK(server.eventListeners() == 0);

    // A real login opens one.
    httplib::Client cli("127.0.0.1", port);
    auto login = cli.Post("/api/login", loginBody("admin", kPassword), "application/json");
    CHECK(static_cast<bool>(login));
    std::string token;
    if (login) { token = tokenFromSetCookie(login->get_header_value("Set-Cookie")); }
    EventClient ok;
    ok.open(port, {{"Cookie", "foxsdr_session=" + token}});
    CHECK(waitFor([&] { return ok.events() >= 1; }, 3000));
    CHECK(ok.status.load() == 200);
    CHECK(ok.type().find("text/event-stream") == 0);
    CHECK(server.eventListeners() == 1);

    // Signing out ends the stream within a look or two, and the count goes back to 0.
    httplib::Headers authed = {{"Cookie", "foxsdr_session=" + token}};
    auto out = cli.Post("/api/logout", authed, "", "application/json");
    CHECK(static_cast<bool>(out));
    CHECK(waitFor([&] { return ok.finished.load(); }, 3000));
    CHECK(waitFor([&] { return server.eventListeners() == 0; }, 3000));
    server.stop();
}

// The stream carries the status the page polls, pushes it when it changes and not otherwise, and reads like server-sent events.
void testEventsPushTheStatusOnChange() {
    std::atomic<double> centre{100.0e6};
    std::atomic<int> reads{0};
    WebServer server;
    server.setStatusProvider([&]() {
        reads.fetch_add(1);
        RadioStatus s = sampleStatus();
        s.centerHz = centre.load();
        return s;
    });
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }

    EventClient c;
    c.open(port);
    // The first event is the status as it stands, at once; the stream announces its reconnect delay first.
    CHECK(waitFor([&] { return c.events() >= 1; }, 3000));
    CHECK(c.status.load() == 200);
    CHECK(c.type().find("text/event-stream") == 0);
    CHECK(c.text().rfind("retry: 3000\n\n", 0) == 0);
    auto first = c.statuses();
    CHECK(first.size() >= 1);
    if (!first.empty()) {
        CHECK(first[0].is_object() && first[0]["centerHz"].get<double>() == 100.0e6);
        CHECK(first[0]["running"].get<bool>() == true);
    }

    // Nothing changed: nothing pushed (over 4+ looks), although the provider is read on every look.
    const int readsBefore = reads.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    CHECK(c.events() == 1);
    CHECK(reads.load() >= readsBefore + 3);

    // A change is pushed, once, within a look or two.
    centre.store(145.5e6);
    CHECK(waitFor([&] { return c.events() >= 2; }, 3000));
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(c.events() == 2);
    auto all = c.statuses();
    CHECK(all.size() == 2);
    if (all.size() == 2) { CHECK(all[1]["centerHz"].get<double>() == 145.5e6); }

    // THE STREAM IS NOT A HEARTBEAT (the session's keep-alive is the status poll alone), and it collects no session results.
    CHECK(log->heartbeats.load() == 0);
    c.close();
    CHECK(waitFor([&] { return server.eventListeners() == 0; }, 3000));
    server.stop();
}

// At most kMaxEventListeners at once, each holding an HTTP worker; the next is answered 503 (the page then polls), and a slot comes back when a
// listener leaves. Several listeners at once all see every change (the concurrency case).
void testEventListenerCapAndFanOut() {
    std::atomic<double> centre{100.0e6};
    WebServer server;
    server.setStatusProvider([&]() {
        RadioStatus s = sampleStatus();
        s.centerHz = centre.load();
        return s;
    });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }

    std::vector<std::unique_ptr<EventClient>> listeners;
    for (std::size_t i = 0; i < WebServer::kMaxEventListeners; ++i) {
        listeners.push_back(std::make_unique<EventClient>());
        listeners.back()->open(port);
    }
    for (auto& l : listeners) { CHECK(waitFor([&] { return l->events() >= 1; }, 3000)); }
    CHECK(server.eventListeners() == WebServer::kMaxEventListeners);

    EventClient extra;
    extra.open(port);
    CHECK(waitFor([&] { return extra.finished.load(); }, 3000));
    CHECK(extra.status.load() == 503);
    CHECK(extra.events() == 0);
    CHECK(server.eventListeners() == WebServer::kMaxEventListeners);

    // The other routes still answer with every stream parked.
    httplib::Client cli("127.0.0.1", port);
    cli.set_read_timeout(5, 0);
    auto st = cli.Get("/api/status");
    CHECK(static_cast<bool>(st));
    if (st) { CHECK(st->status == 200); }

    // Every listener sees the change.
    centre.store(433.92e6);
    for (auto& l : listeners) {
        CHECK(waitFor([&] { return l->events() >= 2; }, 3000));
        auto all = l->statuses();
        CHECK(!all.empty() && all.back()["centerHz"].get<double>() == 433.92e6);
    }

    // A listener leaves, its slot is free again.
    listeners.back()->close();
    CHECK(waitFor([&] { return server.eventListeners() == WebServer::kMaxEventListeners - 1; }, 3000));
    EventClient again;
    again.open(port);
    CHECK(waitFor([&] { return again.events() >= 1; }, 3000));
    CHECK(again.status.load() == 200);

    again.close();
    for (auto& l : listeners) { l->close(); }
    CHECK(waitFor([&] { return server.eventListeners() == 0; }, 3000));
    server.stop();
}

// stop() with every listener attached returns inside the existing shutdown budget (kClientIoTimeout, the longest stop() may wait - see
// test_shutdown_budget): a stream sleeps on a condition variable stop() signals, so in fact it is a fraction of a look. The streams end.
void testStopWithListenersAttachedIsPrompt() {
    WebServer server;
    server.setStatusProvider([]() { return sampleStatus(); });
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    std::vector<std::unique_ptr<EventClient>> listeners;
    for (std::size_t i = 0; i < WebServer::kMaxEventListeners; ++i) {
        listeners.push_back(std::make_unique<EventClient>());
        listeners.back()->open(port);
    }
    for (auto& l : listeners) { CHECK(waitFor([&] { return l->events() >= 1; }, 3000)); }
    CHECK(server.eventListeners() == WebServer::kMaxEventListeners);

    const auto t0 = std::chrono::steady_clock::now();
    server.stop();
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("  stop() with %zu live-update listeners attached took %lld ms\n", WebServer::kMaxEventListeners,
                static_cast<long long>(took));
    CHECK(took < 200);  // under one look (kEventTick, 250 ms): stop() WAKES the streams, it does not wait a tick out; far inside kClientIoTimeout (10 s)
    CHECK(std::chrono::seconds(took / 1000) < kClientIoTimeout);
    CHECK(!server.running());
    CHECK(server.eventListeners() == 0);
    for (auto& l : listeners) { CHECK(waitFor([&] { return l->finished.load(); }, 3000)); }
}

// Silence is not a dead stream: after kEventHeartbeat with no change a comment line goes out (it keeps a proxy from closing the stream and
// makes a vanished peer fail a write). Takes a little over kEventHeartbeat to prove.
void testEventsHeartbeatWhenQuiet() {
    WebServer server;
    server.setStatusProvider([]() { return sampleStatus(); });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    EventClient c;
    c.open(port);
    CHECK(waitFor([&] { return c.events() >= 1; }, 3000));
    CHECK(EventClient::count(c.text(), ": keep-alive\n\n") == 0);
    CHECK(waitFor([&] { return EventClient::count(c.text(), ": keep-alive\n\n") >= 1; },
                  static_cast<int>(std::chrono::milliseconds(WebServer::kEventHeartbeat).count()) + 3000));
    CHECK(c.events() == 1);  // still the one status: a comment is not a change
    c.close();
    server.stop();
}

// The page: it opens the stream, slows its status poll to a keep-alive while the stream is up, and goes back to the fast poll (and retries
// the stream later) when it drops. Structural, like the other page tests: the behaviour needs a browser.
void testPageFallsBackToPollingWhenTheStreamDrops() {
    const std::string js = fetchAppJs();
    CHECK(js.find("new EventSource('/api/events')") != std::string::npos);
    CHECK(js.find("src.onerror") != std::string::npos);
    // Fallback: on error the fast poll comes back and a retry is scheduled.
    const std::size_t err = js.find("src.onerror");
    const std::string tail = err == std::string::npos ? std::string() : js.substr(err, 400);
    CHECK(tail.find("setStatusRate(STATUS_POLL_MS)") != std::string::npos);
    CHECK(tail.find("setTimeout(startEvents, EVENTS_RETRY_MS)") != std::string::npos);
    // A browser with no EventSource never tries.
    CHECK(js.find("!window.EventSource") != std::string::npos);
    // A pushed status and a polled one go through the same function.
    CHECK(js.find("function showStatus(s)") != std::string::npos);
    CHECK(js.find("showStatus(s);") != std::string::npos);
    // The stream is let go of with the polling (a sign-out, a 401).
    const std::size_t stopAt = js.find("function stopPolling()");
    CHECK(stopAt != std::string::npos && js.substr(stopAt, 120).find("stopEvents();") != std::string::npos);
}

// The page's use of the stream, RUN in node against a fake EventSource: the stream is opened; while it is up the status poll slows to a
// keep-alive and a pushed status reaches showStatus; when it drops the fast poll is back at once and a retry is scheduled; the retry opens a
// new stream; a sign-out lets go of it; and a browser with no EventSource never tries (the poll stays fast).
void testPageUsesTheStreamAndFallsBackInNode() {
    const std::string js = fetchAppJs();
    const fs::path dir = scratchDir();
    if (!haveNode(dir)) {
        std::printf("SKIP testPageUsesTheStreamAndFallsBackInNode: node is not on PATH\n");
        return;
    }
    const fs::path jsPath = dir / "app_events.js";
    CHECK(writeFile(jsPath, js));
    const char* kDriver = R"NODE(
const fs = require('fs');
const src = fs.readFileSync(process.argv[2], 'utf8');
function block(name) {
  let i = src.indexOf('function ' + name + '(');
  if (i < 0) throw new Error('missing function ' + name);
  if (src.slice(i - 6, i) === 'async ') i -= 6;
  let depth = 0, opened = false;
  for (let j = i; j < src.length; j++) {
    if (src[j] === '{') { depth++; opened = true; }
    else if (src[j] === '}') { depth--; if (opened && depth === 0) return src.slice(i, j + 1); }
  }
  throw new Error('unterminated function ' + name);
}
function line(prefix) {
  const i = src.indexOf('\n' + prefix);
  if (i < 0) throw new Error('missing ' + prefix);
  return src.slice(i + 1, src.indexOf('\n', i + 1));
}
const stubs = `
const live = new Map(); let nextId = 1;
function setInterval(fn, ms) { const id = nextId++; live.set(id, { fn, ms }); return id; }
function clearInterval(id) { live.delete(id); }
const timeouts = new Map(); let nextT = 1;
function setTimeout(fn, ms) { const id = nextT++; timeouts.set(id, { fn, ms }); return id; }
function clearTimeout(id) { timeouts.delete(id); }
class EventSource {
  constructor(url) { this.url = url; this.handlers = {}; this.closed = false; EventSource.all.push(this); }
  addEventListener(n, f) { this.handlers[n] = f; }
  close() { this.closed = true; }
}
EventSource.all = [];
let window = { EventSource };
let polls = 0; const shown = [];
function pollStatus() { polls++; }
function pollSpectrum() {}
function pttRelease() {}
function showStatus(s) { shown.push(s); }
function setLinkUp(up) {}
let timer = null;
function statusMs() { return live.size === 0 ? -1 : Array.from(live.values()).filter((v) => v.ms !== 66)[0].ms; }
`;
const prelude = [stubs, line('const STATUS_POLL_MS'), line('let es = null'), line('let specTimer'),
                 block('setStatusRate'), block('stopEvents'), block('startEvents'), block('startPolling'),
                 block('stopPolling')].join('\n');
const run = new Function(prelude + `
return function () {
  const out = [];
  startPolling();
  out.push('opened=' + EventSource.all.length + ' url=' + EventSource.all[0].url + ' rateBefore=' + statusMs());
  const a = EventSource.all[0];
  a.handlers.status({ data: '{"muted":true}' });
  out.push('pushed=' + shown.length + ' first=' + shown[0].muted + ' rateUp=' + statusMs());
  a.handlers.status({ data: 'not json' });
  out.push('badEventIgnored=' + (shown.length === 1 ? 1 : 0));
  a.onerror();
  out.push('closedA=' + (a.closed ? 1 : 0) + ' rateDown=' + statusMs() + ' retryMs=' + Array.from(timeouts.values()).map((t) => t.ms).join(','));
  const fired = Array.from(timeouts.entries())[0]; timeouts.delete(fired[0]); fired[1].fn();  // a timeout that fires is consumed
  const b = EventSource.all[1];
  out.push('reopened=' + EventSource.all.length + ' retriesLeft=' + timeouts.size);
  b.handlers.status({ data: '{"muted":false}' });
  out.push('rateUpAgain=' + statusMs() + ' shown=' + shown.length);
  a.handlers.status({ data: '{"muted":true}' });
  out.push('staleStreamIgnored=' + (shown.length === 2 ? 1 : 0));
  stopPolling();
  out.push('closedB=' + (b.closed ? 1 : 0) + ' intervals=' + live.size + ' retries=' + timeouts.size);
  window = {};
  startPolling();
  out.push('noEventSourceOpened=' + (EventSource.all.length === 2 ? 1 : 0) + ' rateNoES=' + statusMs());
  return out.join('\\n');
};`)();
try { console.log(run()); } catch (e) { console.error(e); process.exit(2); }
)NODE";
    const fs::path driver = dir / "events_driver.js";
    CHECK(writeFile(driver, kDriver));
    std::string output;
    const int rc = runCaptured("node \"" + driver.string() + "\" \"" + jsPath.string() + "\"", dir / "events.txt", output);
    std::printf("page and stream in node:\n%s", output.c_str());
    CHECK(rc == 0);
    CHECK(output.find("opened=1 url=/api/events rateBefore=250") != std::string::npos);
    CHECK(output.find("pushed=1 first=true rateUp=500") != std::string::npos);
    CHECK(output.find("badEventIgnored=1") != std::string::npos);
    CHECK(output.find("closedA=1 rateDown=250 retryMs=10000") != std::string::npos);
    CHECK(output.find("reopened=2 retriesLeft=0") != std::string::npos);
    CHECK(output.find("rateUpAgain=500 shown=2") != std::string::npos);
    CHECK(output.find("staleStreamIgnored=1") != std::string::npos);
    CHECK(output.find("closedB=1 intervals=0 retries=0") != std::string::npos);
    CHECK(output.find("noEventSourceOpened=1 rateNoES=250") != std::string::npos);
}

// Opt-in measurement (FOXSDR_WEB_MEASURE=1): process CPU over 60 s with 0, 1 and the capped number of stream listeners, and with one page
// polling /api/status four times a second as it does without the stream. The status changes on every look (a live signal level), the worst
// case for the stream. Clients run in this process, so the figure is server plus clients' reads.
double processCpuSeconds() {
#ifdef _WIN32
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) { return 0.0; }
    const auto to = [](const FILETIME& f) {
        return static_cast<double>((static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 1e7;
    };
    return to(k) + to(u);
#else
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
#endif
}

void measureEventCpu() {
    if (std::getenv("FOXSDR_WEB_MEASURE") == nullptr) { return; }
    const int seconds = 60;
    std::atomic<std::uint64_t> n{0};
    WebServer server;
    server.setStatusProvider([&n]() {
        RadioStatus s = sampleStatus();
        s.signalDb = -90.0f + static_cast<float>(n.fetch_add(1) % 400) * 0.1f;  // changes on every read
        return s;
    });
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    const auto run = [&](const char* label, std::size_t listeners, bool poller) {
        std::vector<std::unique_ptr<EventClient>> ls;
        for (std::size_t i = 0; i < listeners; ++i) {
            ls.push_back(std::make_unique<EventClient>());
            ls.back()->open(port);
        }
        std::atomic<bool> polling{poller};
        std::atomic<std::uint64_t> polls{0};
        std::thread pt([&]() {
            httplib::Client cli("127.0.0.1", port);
            cli.set_read_timeout(5, 0);
            while (polling.load()) {
                if (cli.Get("/api/status")) { polls.fetch_add(1); }
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        });
        std::this_thread::sleep_for(std::chrono::seconds(1));  // settle
        const double c0 = processCpuSeconds();
        const auto t0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        const double cpu = processCpuSeconds() - c0;
        const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        polling.store(false);
        pt.join();
        std::size_t events = 0;
        for (auto& l : ls) { events += l->events(); }
        std::printf("MEASURE %-28s cpu %.3f s over %.1f s wall = %.2f %% of one core  (events received %zu, polls %llu)\n", label, cpu,
                    wall, 100.0 * cpu / wall, events, static_cast<unsigned long long>(polls.load()));
        for (auto& l : ls) { l->close(); }
        waitFor([&] { return server.eventListeners() == 0; }, 3000);
    };
    run("0 listeners, no poller", 0, false);
    run("1 listener", 1, false);
    run("cap listeners", WebServer::kMaxEventListeners, false);
    run("0 listeners, 1 page polling", 0, true);
    server.stop();
}

// ---------------------------------------------------------------------------------------------------------------------------------------------
// R1 (security review 2): the Host and Origin of every request are checked, and a server with no password is read-only.

// R5 (security review 2): text from the air (RDS), from a driver (gain stage names), from a decoder (track id and label) and from the catalogue is escaped before it is put
// into markup. Held three ways: the served script has no raw interpolation left at those sites, the escaper is run in node on hostile text, and the status cells go
// through it.
void testPageEscapesWhatCameFromTheAir() {
    const std::string js = fetchAppJs();
    CHECK(js.find("function esc(") != std::string::npos);
    for (const char* site : {"esc(s.rdsRadioText)", "esc(s.rdsPsValid ? s.rdsPs : '-')", "esc(g.name)", "esc(t.id)", "esc(t.label || '')", "esc(e.name)", "esc(e.version)",
                             "esc(e.licence || '')"}) {
        if (js.find(site) == std::string::npos) { std::printf("missing escape at: %s\n", site); }
        CHECK(js.find(site) != std::string::npos);
    }
    // and the raw forms are gone
    for (const char* raw : {"' + s.rdsRadioText + '", "' + (s.rdsPsValid ? s.rdsPs : '-') + '", "g.name + ' <span", "'<span class=\"id\">' + t.id +", "'<span class=\"nm\">' + e.name +"}) {
        if (js.find(raw) != std::string::npos) { std::printf("raw interpolation still there: %s\n", raw); }
        CHECK(js.find(raw) == std::string::npos);
    }
    const fs::path dir = scratchDir();
    if (!haveNode(dir)) {
        std::printf("SKIP the node half of testPageEscapesWhatCameFromTheAir: node is not on PATH\n");
        return;
    }
    const fs::path jsPath = dir / "app_escape.js";
    CHECK(writeFile(jsPath, js));
    const char* kDriver = R"NODE(
const fs = require('fs');
const src = fs.readFileSync(process.argv[2], 'utf8');
function block(name) {
  const i = src.indexOf('function ' + name + '(');
  if (i < 0) throw new Error('missing function ' + name);
  let depth = 0, opened = false;
  for (let j = i; j < src.length; j++) {
    if (src[j] === '{') { depth++; opened = true; }
    else if (src[j] === '}') { depth--; if (opened && depth === 0) return src.slice(i, j + 1); }
  }
  throw new Error('unterminated function ' + name);
}
const run = new Function(block('esc') + '\n' + block('cell') + `
const hostile = '<img src=x onerror=alert(1)>"\\'&<a href="http://evil.example">click</a>';
const e = esc(hostile);
const c = cell('<b>k</b>', hostile);
return [
  'escLt=' + (e.indexOf('<') < 0 ? 1 : 0),
  'escGt=' + (e.indexOf('>') < 0 ? 1 : 0),
  'escQuote=' + (e.indexOf('"') < 0 ? 1 : 0),
  'escRound=' + (e === '&lt;img src=x onerror=alert(1)&gt;&quot;\\&#39;&amp;&lt;a href=&quot;http://evil.example&quot;&gt;click&lt;/a&gt;' ? 1 : 0),
  'cellTags=' + ((c.match(/</g) || []).length),
  'nullOk=' + (esc(null) === '' && esc(undefined) === '' && esc(5) === '5' ? 1 : 0),
  'dollar=' + (cell('k', '$& $1 $$').indexOf('$&amp; $1 $$') >= 0 ? 1 : 0),
].join('\\n');
`);
try { console.log(run()); } catch (e) { console.error(e); process.exit(2); }
)NODE";
    const fs::path driver = dir / "escape_driver.js";
    CHECK(writeFile(driver, kDriver));
    std::string output;
    const int rc = runCaptured("node \"" + driver.string() + "\" \"" + jsPath.string() + "\"", dir / "escape.txt", output);
    std::printf("escape in node:\n%s", output.c_str());
    CHECK(rc == 0);
    CHECK(output.find("escLt=1") != std::string::npos && output.find("escGt=1") != std::string::npos && output.find("escQuote=1") != std::string::npos);
    CHECK(output.find("escRound=1") != std::string::npos);
    CHECK(output.find("cellTags=6") != std::string::npos);   // the cell's own six tag brackets, none from the text
    CHECK(output.find("nullOk=1") != std::string::npos);
    CHECK(output.find("dollar=1") != std::string::npos);
}

// The sentence a refused change carries (the page shows the same one).
bool saysReadOnly(const std::string& body) { return body.find("read-only") != std::string::npos && body.find("web password") != std::string::npos; }

void testR1ForeignHostIsRefusedOnEveryRoute() {
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error, false);
    CHECK(port > 0);
    if (port <= 0) { return; }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    const httplib::Headers rebound = {{"Host", "rebind.evil.example:" + std::to_string(port)}};
    // the honest address works
    auto page = cli.Get("/");
    CHECK(static_cast<bool>(page) && page->status == 200);
    auto honestLocalhost = cli.Get("/api/session", httplib::Headers{{"Host", "localhost:" + std::to_string(port)}});
    CHECK(static_cast<bool>(honestLocalhost) && honestLocalhost->status == 200);
    // a DNS-rebound name is turned away on the page, the data and the audio alike, and on a POST
    for (const char* path : {"/", "/app.js", "/app.css", "/api/session", "/api/status", "/api/events", "/api/audio", "/api/room", "/status.json", "/api/mybookmarks"}) {
        auto r = cli.Get(path, rebound);
        CHECK(static_cast<bool>(r));
        if (r) { CHECK(r->status == 421); }
    }
    auto post = cli.Post("/api/control", rebound, "{\"centerHz\":144800000}", "application/json");
    CHECK(static_cast<bool>(post) && post->status == 421);
    CHECK(log->batchCount() == 0);
    // the body of a refusal is the one JSON shape and carries no page content
    auto one = cli.Get("/api/status", rebound);
    CHECK(static_cast<bool>(one) && one->body.find("\"error\"") != std::string::npos && one->body.find("centerHz") == std::string::npos);
}

void testR1ForeignOriginIsRefusedAndNoOriginStillWorks() {
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    WebServerConfig cfg = loopbackConfig();
    cfg.passwordRecord = realRecord();
    std::string error;
    const int port = startOnFreePort(server, cfg, error, false);
    CHECK(port > 0);
    if (port <= 0) { return; }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    const std::string own = "http://127.0.0.1:" + std::to_string(port);
    // a sign-in made by the server's own page (same origin) works
    auto login = cli.Post("/api/login", httplib::Headers{{"Origin", own}}, loginBody("admin", kPassword), "application/json");
    CHECK(static_cast<bool>(login) && login->status == 200);
    std::string token;
    if (login) { token = tokenFromSetCookie(login->get_header_value("Set-Cookie")); }
    CHECK(!token.empty());
    // a sign-in from another site is refused, even with the right password
    auto foreign = cli.Post("/api/login", httplib::Headers{{"Origin", "https://evil.example"}}, loginBody("admin", kPassword), "application/json");
    CHECK(static_cast<bool>(foreign) && foreign->status == 403);
    auto nullOrigin = cli.Post("/api/login", httplib::Headers{{"Origin", "null"}}, loginBody("admin", kPassword), "application/json");
    CHECK(static_cast<bool>(nullOrigin) && nullOrigin->status == 403);
    // a signed-in browser whose cookie rides a request from another site (the cookie is SameSite=Strict, but the server does not rely on it)
    auto driven = cli.Post("/api/control", httplib::Headers{{"Cookie", "foxsdr_session=" + token}, {"Origin", "https://evil.example"}}, "{\"centerHz\":144800000}", "application/json");
    CHECK(static_cast<bool>(driven) && driven->status == 403);
    CHECK(log->batchCount() == 0);
    // a read from another site is refused too (it is not on the owner's list)
    auto read = cli.Get("/api/status", httplib::Headers{{"Cookie", "foxsdr_session=" + token}, {"Origin", "https://evil.example"}});
    CHECK(static_cast<bool>(read) && read->status == 403);
    // a tool with NO Origin header (curl, a script) is unchanged: signed in it controls, as before
    auto tool = cli.Post("/api/control", httplib::Headers{{"Cookie", "foxsdr_session=" + token}}, "{\"centerHz\":144800000}", "application/json");
    CHECK(static_cast<bool>(tool) && tool->status == 202);
    CHECK(log->batchCount() == 1);
    // the owner's own origin on a signed-in POST works (the page itself)
    auto page = cli.Post("/api/control", httplib::Headers{{"Cookie", "foxsdr_session=" + token}, {"Origin", own}}, "{\"volume\":0.5}", "application/json");
    CHECK(static_cast<bool>(page) && page->status == 202);
}

void testR1ListedOriginMayReadButNeverChange() {
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error, false);
    CHECK(port > 0);
    if (port <= 0) { return; }
    CHECK(server.setCors({"https://dash.example"}, error));
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    auto read = cli.Get("/api/session", httplib::Headers{{"Origin", "https://dash.example"}});
    CHECK(static_cast<bool>(read) && read->status == 200);
    if (read) { CHECK(read->get_header_value("Access-Control-Allow-Origin") == "https://dash.example"); }
    auto other = cli.Get("/api/session", httplib::Headers{{"Origin", "https://other.example"}});
    CHECK(static_cast<bool>(other) && other->status == 403);
    auto change = cli.Post("/api/control", httplib::Headers{{"Origin", "https://dash.example"}}, "{\"centerHz\":144800000}", "application/json");
    CHECK(static_cast<bool>(change) && change->status == 403);
    // the listed name is also a name the page may be reached by
    auto byName = cli.Get("/api/session", httplib::Headers{{"Host", "dash.example:" + std::to_string(port)}});
    CHECK(static_cast<bool>(byName) && byName->status == 200);
    CHECK(log->batchCount() == 0);
}

void testR1NoPasswordMeansReadOnly() {
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    std::string error;
    const int port = startOnFreePort(server, loopbackConfig(), error, false);   // no password, loopback: allowed to run, read-only
    CHECK(port > 0);
    if (port <= 0) { return; }
    CHECK(!server.decision().authRequired);
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    // it may show the page, the status and the session
    auto page = cli.Get("/");
    CHECK(static_cast<bool>(page) && page->status == 200);
    auto status = cli.Get("/api/status");
    CHECK(static_cast<bool>(status) && status->status == 200);
    auto session = cli.Get("/api/session");
    CHECK(static_cast<bool>(session) && session->status == 200);
    if (session) { CHECK(session->body.find("\"readOnly\":true") != std::string::npos); }
    // and the page carries the sentence that says why
    if (page) { CHECK(page->body.find("id=\"readonly\"") != std::string::npos); }
    auto js = cli.Get("/app.js");
    CHECK(static_cast<bool>(js) && js->body.find("read-only because no web password is set") != std::string::npos);
    // every route that changes anything is refused with the sentence, with and without an Origin of its own
    const std::string own = "http://127.0.0.1:" + std::to_string(port);
    for (const char* body : {"{\"centerHz\":144800000}", "{\"running\":false}", "{\"running\":true}", "{\"recordIq\":true}", "{\"recordAudio\":true}",
                             "{\"transmitPtt\":true}", "{\"pluginInstall\":\"x\"}", "{\"scannerActive\":true}", "{\"muted\":true}"}) {
        auto r = cli.Post("/api/control", body, "application/json");
        CHECK(static_cast<bool>(r));
        if (r) { CHECK(r->status == 403); CHECK(saysReadOnly(r->body)); }
        auto r2 = cli.Post("/api/control", httplib::Headers{{"Origin", own}}, body, "application/json");
        CHECK(static_cast<bool>(r2) && r2->status == 403);
    }
    CHECK(log->batchCount() == 0);
    auto add = cli.Post("/api/mybookmarks", "{\"name\":\"x\",\"freqHz\":7100000}", "application/json");
    CHECK(static_cast<bool>(add) && add->status == 403);
    if (add) { CHECK(saysReadOnly(add->body)); }
    auto edit = cli.Put("/api/mybookmarks/1", "{\"name\":\"x\",\"freqHz\":7100000}", "application/json");
    CHECK(static_cast<bool>(edit) && edit->status == 403);
    auto del = cli.Delete("/api/mybookmarks/1");
    CHECK(static_cast<bool>(del) && del->status == 403);
    auto imp = cli.Post("/api/mybookmarks/import?replace=1", "{\"bookmarks\":[]}", "application/json");
    CHECK(static_cast<bool>(imp) && imp->status == 403);
    // the cross-site form post that used to wipe the bookmark set is turned away before the route (no Origin of ours)
    auto cross = cli.Post("/api/mybookmarks/import?replace=1", httplib::Headers{{"Origin", "https://evil.example"}}, "{\"bookmarks\":[]}", "text/plain");
    CHECK(static_cast<bool>(cross) && cross->status == 403);
    // reading the set still works
    auto list = cli.Get("/api/mybookmarks");
    CHECK(static_cast<bool>(list) && list->status == 200);
}

void testR1AWebServerWithAPasswordIsNotReadOnly() {
    WebServer server;
    auto log = std::make_shared<SessionLog>();
    CHECK(server.setSessionOpener(stubOpener(log)));
    WebServerConfig cfg = loopbackConfig();
    cfg.passwordRecord = realRecord();
    std::string error;
    const int port = startOnFreePort(server, cfg, error, false);
    CHECK(port > 0);
    if (port <= 0) { return; }
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    auto session = cli.Get("/api/session");
    CHECK(static_cast<bool>(session));
    if (session) { CHECK(session->body.find("\"readOnly\":false") != std::string::npos); }
    auto login = cli.Post("/api/login", loginBody("admin", kPassword), "application/json");
    std::string token;
    if (login) { token = tokenFromSetCookie(login->get_header_value("Set-Cookie")); }
    auto add = cli.Post("/api/mybookmarks", httplib::Headers{{"Cookie", "foxsdr_session=" + token}}, "{\"name\":\"x\",\"freqHz\":7100000}", "application/json");
    CHECK(static_cast<bool>(add));
    if (add) { CHECK(add->status != 403); CHECK(add->status < 300); }
}

int main() {
    testLoopbackWithoutPasswordServesOpenly();
    testPasswordGateOnLoopback();
    testLoginThrottleOverHttp();
    testSessionExpiresOnTheInjectedClock();
    testOffMachineBindWithoutPasswordNeverListens();
    testSpectrumEndpoint();
    testAServedSpectrumFrameIsAStageOfTheSession();
    testAHandlerThatThrowsIsCountedOnceASession();
    testInvalidUtf8FromAPluginDoesNotKillTheApi();
    testStaleCursorFromAPreviousRunRecovers();
    testRestartRevokesSessions();
    testControlGoesToTheSession();
    testControlRequiresAuth();
    testControlWithNoSessionIsRefused();
    testEverySubmitIsOneBatchAndNothingIsDropped();
    testTheRowsAndTheRangeAreResolvedAtThePost();
    testOnlyTheStatusPollIsTheHeartbeat();
    testTheSessionLivesAndDiesWithTheServer();
    testTileEndpoint();
    testTileRequiresAuth();
    testAudioStreamsRealSamples();
    testAudioRequiresAuth();
    testAudioListenerCap();
    testAudioJoinsLiveThroughTheSession();
    testAudioEndsWhenTheSessionWillNotServeIt();
    testStreamsWithNoSession();
    testSpectrumIsReadWithTheBrowsersCursor();
    testServedScriptParses();
    testMapPanIsBoundToPointerEvents();
    testEveryNativeKindCountsAsARadioOnThePage();
    testGainUnitsReachTheBrowser();
    testTrackFadeMatchesTheDesktopRule();
    testEmptyImageSlotIsNotDrawnAsAPicture();
    testServedWaterfallRampIsMonotone();
    testPluginAudioSourceReachesTheBrowser();
    testRemoteKeyRefusedWithNoTransmitter();
    testRemoteKeyReachesTheSessionWhenATransmitterIsOpen();
    testStoppingTheServerClosesTheSessionThatHoldsTheKey();
    testTransmitStatusFieldsReachTheBrowser();
    testThePageKeyIsHeldAndReleases();
    testLosingTheSessionMidHoldLetsGoOfTheKey();
    testStartStopAndMuteGoToTheSession();
    testPageDoesNotCallAPluginsHoldAMute();
    testPageSaysADataDecoderHasNoSound();
    testEventsRequireAuth();
    testEventsPushTheStatusOnChange();
    testEventListenerCapAndFanOut();
    testStopWithListenersAttachedIsPrompt();
    testEventsHeartbeatWhenQuiet();
    testPageFallsBackToPollingWhenTheStreamDrops();
    testPageUsesTheStreamAndFallsBackInNode();
    measureEventCpu();
    testR1ForeignHostIsRefusedOnEveryRoute();
    testR1ForeignOriginIsRefusedAndNoOriginStillWorks();
    testR1ListedOriginMayReadButNeverChange();
    testR1NoPasswordMeansReadOnly();
    testR1AWebServerWithAPasswordIsNotReadOnly();
    testPageEscapesWhatCameFromTheAir();
    return testSummary("test_web_server");
}
