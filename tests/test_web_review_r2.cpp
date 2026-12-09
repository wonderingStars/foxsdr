// The leftovers of security review R2 (24 November 2026: web remote, sign-in, HTTPS, program interface), one case per finding fixed.
// Every case drives the real WebServer (or the real TlsTerminator) over real loopback sockets.
//
//   test_web_review_r2 [name-part]      only the cases whose name holds the argument
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <stdexcept>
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
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif
#endif
#include <httplib.h>
#include <nlohmann/json.hpp>

#include "net/web_auth.hpp"
#include "net/web_conn_guard.hpp"
#include "net/web_server.hpp"
#include "net/web_session.hpp"
#include "test_check.hpp"
#ifdef _WIN32
#include "net/web_tls.hpp"
#include "web_tls_client.hpp"
#endif

using namespace cascade::net;
using Clock = std::chrono::steady_clock;
using json = nlohmann::json;

namespace {

constexpr char kOwnerPassword[] = "owner-long-password";
constexpr char kListenerPassword[] = "listener-long-password";

std::string recordOf(const std::string& pw) {
    PasswordRecord rec;
    std::string error;
    return hashPassword(pw, rec, error) ? rec.serialize() : std::string();
}
const std::string& ownerRecord() { static const std::string r = recordOf(kOwnerPassword); return r; }
const std::string& listenerRecord() { static const std::string r = recordOf(kListenerPassword); return r; }

// A page with no password: served on this computer only, and read-only.
WebServerConfig openConfig() {
    WebServerConfig c;
    c.enabled = true;
    c.bindAddress = "127.0.0.1";
    return c;
}
WebServerConfig ownerConfig() {
    WebServerConfig c = openConfig();
    c.username = "admin";
    c.passwordRecord = ownerRecord();
    return c;
}
WebServerConfig roomConfig(std::size_t cap) {
    WebServerConfig c = ownerConfig();
    c.listenersEnabled = true;
    c.listenerPasswordRecord = listenerRecord();
    c.maxListeners = static_cast<int>(cap);
    return c;
}

int startOnFreePort(WebServer& server, WebServerConfig cfg, std::string& error) {
    for (int port = 18460; port < 18560; ++port) {
        cfg.port = port;
        if (server.start(cfg, error)) { return port; }
        if (!server.decision().allowed()) { return -1; }
    }
    return -1;
}

class StubSession final : public WebSession {
public:
    void heartbeat() override {}
    bool context(bool, bool, WebControlContext&) override { return true; }
    int submit(const std::vector<cascade::core::cmd::QueuedCommand>& c) override { return static_cast<int>(c.size()); }
    const char* changeRefusal(bool) override { return ""; }
    int submitListener(const std::vector<cascade::core::cmd::QueuedCommand>& c) override { return submit(c); }
    int pollResults(std::vector<FoxCommandResult>*) override { return 0; }
    bool readSpectrum(SpectrumSnapshot&) override { return false; }
    int readAudio(std::uint64_t* cursor, float* out, std::size_t cap, std::uint64_t*) override {
        const auto now = Clock::now();
        if (*cursor == 0) { *cursor = 1; last_ = now; return 0; }
        if (now - last_ < std::chrono::milliseconds(50)) { return 0; }
        last_ = now;
        const std::size_t n = std::min<std::size_t>(cap, 480);
        for (std::size_t i = 0; i < n; ++i) { out[i] = 0.0f; }
        return static_cast<int>(n);
    }

private:
    Clock::time_point last_{};
};

struct Reply {
    int status = 0;
    std::string body;
    std::string setCookie;
    std::string allowOrigin;
};

Reply fromResult(const httplib::Result& r) {
    Reply o;
    if (!r) { return o; }
    o.status = r->status;
    o.body = r->body;
    o.setCookie = r->get_header_value("Set-Cookie");
    o.allowOrigin = r->get_header_value("Access-Control-Allow-Origin");
    return o;
}

struct Browser {
    explicit Browser(int port) : cli("127.0.0.1", port) {
        cli.set_connection_timeout(5, 0);
        cli.set_read_timeout(30, 0);
    }
    httplib::Client cli;
    std::string cookie;   // "foxsdr_session=..."
    httplib::Headers headers(const httplib::Headers& extra) const {
        httplib::Headers h = extra;
        if (!cookie.empty()) { h.emplace("Cookie", cookie); }
        return h;
    }
    Reply login(const std::string& user, const std::string& pw) {
        json body;
        body["username"] = user;
        body["password"] = pw;
        const Reply r = fromResult(cli.Post("/api/login", body.dump(), "application/json"));
        if (r.status == 200) { cookie = r.setCookie.substr(0, r.setCookie.find(';')); }
        return r;
    }
    Reply get(const std::string& path, const httplib::Headers& extra = {}) { return fromResult(cli.Get(path, headers(extra))); }
    Reply post(const std::string& path, const std::string& body, const httplib::Headers& extra = {}) {
        return fromResult(cli.Post(path, headers(extra), body, "application/json"));
    }
};

// A bare TCP connection to this computer: it says only what the test says.
class RawConn {
public:
    RawConn() = default;
    RawConn(const RawConn&) = delete;
    RawConn& operator=(const RawConn&) = delete;
    ~RawConn() { close(); }
    bool connect(int port) {
#ifdef _WIN32
        static const bool wsa = [] { WSADATA d; return WSAStartup(MAKEWORD(2, 2), &d) == 0; }();
        if (!wsa) { return false; }
#endif
        s_ = static_cast<std::intptr_t>(::socket(AF_INET, SOCK_STREAM, 0));
        if (s_ < 0) { return false; }
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<std::uint16_t>(port));
        a.sin_addr.s_addr = htonl(0x7F000001u);
        return ::connect(sock(), reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0;
    }
    bool send(const std::string& t) { return ::send(sock(), t.data(), static_cast<int>(t.size()), 0) == static_cast<int>(t.size()); }
    // The first bytes of the answer (the status line is enough).
    std::string readSome(int timeoutMs) {
        fd_set r;
        FD_ZERO(&r);
        FD_SET(sock(), &r);
        timeval tv{};
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        if (::select(static_cast<int>(sock()) + 1, &r, nullptr, nullptr, &tv) <= 0) { return {}; }
        char buf[512];
        const int n = static_cast<int>(::recv(sock(), buf, sizeof(buf), 0));
        return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string();
    }
    void close() {
        if (s_ < 0) { return; }
#ifdef _WIN32
        ::closesocket(sock());
#else
        ::close(sock());
#endif
        s_ = -1;
    }

private:
#ifdef _WIN32
    SOCKET sock() const { return static_cast<SOCKET>(s_); }
#else
    int sock() const { return static_cast<int>(s_); }
#endif
    std::intptr_t s_ = -1;
};

// ---------------------------------------------------------------------------------------------------------------------------------------
// R2-02: every audio and live-update stream parks a worker, and so does every connection that says nothing (for the library's 5 s wait).
// With both stream caps full and one address's 16 silent connections, a small computer's page must still answer at once.
void testR202SilentConnectionsAndStreamsLeaveAWorker() {
    WebServer server;
    server.setStatusProvider([] { return RadioStatus{}; });
    CHECK(server.setSessionOpener([](const std::string&) -> std::unique_ptr<WebSession> { return std::make_unique<StubSession>(); }));
    server.setWorkerBaseForTests(8);   // an 8-thread computer, whatever this one is
    std::string error;
    const int port = startOnFreePort(server, roomConfig(1), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    Browser owner(port);
    CHECK(owner.login("admin", kOwnerPassword).status == 200);

    std::vector<std::unique_ptr<RawConn>> streams;
    for (int i = 0; i < 8; ++i) {
        auto c = std::make_unique<RawConn>();
        const std::string path = i < 4 ? "/api/audio" : "/api/events";
        CHECK(c->connect(port));
        CHECK(c->send("GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nCookie: " + owner.cookie + "\r\n\r\n"));
        CHECK(c->readSome(5000).find(" 200 ") != std::string::npos);
        streams.push_back(std::move(c));
    }
    std::vector<std::unique_ptr<RawConn>> silent;
    for (std::size_t i = 0; i < ConnLimits{}.maxPendingPerAddress; ++i) {
        auto c = std::make_unique<RawConn>();
        CHECK(c->connect(port));
        silent.push_back(std::move(c));
    }

    const auto t0 = Clock::now();
    Browser visitor(port);
    const Reply r = visitor.get("/api/session");
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
    std::printf("R2-02: the page answered %d after %lld ms\n", r.status, static_cast<long long>(ms));
    CHECK(r.status == 200);
    CHECK(ms < 2500);   // the silent connections hold their workers for 5 s: an answer that waited for one of them is late
    for (auto& c : silent) { c->close(); }
    for (auto& c : streams) { c->close(); }
    server.stop();
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// R2-03: the limit of five wrong passwords holds when they all arrive at once.
void testR203ParallelGuessesStopAtTheLimit() {
    WebServer server;
    server.setStatusProvider([] { return RadioStatus{}; });
    std::string error;
    const int port = startOnFreePort(server, ownerConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    std::atomic<int> guessed{0}, refused{0}, other{0};
    std::vector<std::thread> ts;
    for (int i = 0; i < 24; ++i) {
        ts.emplace_back([&] {
            Browser b(port);
            const int s = b.login("admin", "wrong-wrong-wrong").status;
            if (s == 401) { ++guessed; } else if (s == 429) { ++refused; } else { ++other; }
        });
    }
    for (std::thread& t : ts) { t.join(); }
    std::printf("R2-03: %d passwords were tried, %d refused unread, %d other\n", guessed.load(), refused.load(), other.load());
    CHECK(guessed == static_cast<int>(kMaxLoginAttempts));
    CHECK(refused == 24 - static_cast<int>(kMaxLoginAttempts));
    CHECK(other == 0);
    server.stop();
}

// ...and honest sign-ins that arrive together are made to wait their turn, not refused.
void testR203ParallelRightPasswordsAllSignIn() {
    WebServer server;
    server.setStatusProvider([] { return RadioStatus{}; });
    std::string error;
    const int port = startOnFreePort(server, ownerConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    Browser typo(port);
    for (int i = 0; i < 4; ++i) { CHECK(typo.login("admin", "wrong-wrong-wrong").status == 401); }   // one guess left
    std::atomic<int> ok{0};
    std::vector<std::thread> ts;
    for (int i = 0; i < 8; ++i) {
        ts.emplace_back([&] {
            Browser b(port);
            if (b.login("admin", kOwnerPassword).status == 200) { ++ok; }
        });
    }
    for (std::thread& t : ts) { t.join(); }
    CHECK(ok == 8);
    server.stop();
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// R2-04: "*" in the allowed web origins is not honoured while the page has no password.
void testR204AnyOriginNeedsAPassword() {
    const httplib::Headers foreign{{"Origin", "https://elsewhere.example"}};
    {
        WebServer server;
        server.setStatusProvider([] { return RadioStatus{}; });
        std::string error;
        CHECK(server.setCors({"*"}, error));
        const int port = startOnFreePort(server, openConfig(), error);
        CHECK(port > 0);
        if (port <= 0) { return; }
        Browser b(port);
        const Reply r = b.get("/api/status", foreign);
        CHECK(r.status == 403);
        CHECK(r.body.find("centerHz") == std::string::npos);
        CHECK(b.get("/api/status").status == 200);   // the page itself is unchanged
        server.stop();
    }
    {
        WebServer server;   // with a password "*" is the owner's choice, as before: the sign-in still stands behind it
        server.setStatusProvider([] { return RadioStatus{}; });
        std::string error;
        CHECK(server.setCors({"*"}, error));
        const int port = startOnFreePort(server, ownerConfig(), error);
        CHECK(port > 0);
        if (port <= 0) { return; }
        Browser b(port);
        const Reply r = b.get("/api/session", foreign);
        CHECK(r.status == 200 && r.allowOrigin == "*");
        server.stop();
    }
    {
        WebServer server;   // a LISTED origin still reads a page with no password
        server.setStatusProvider([] { return RadioStatus{}; });
        std::string error;
        CHECK(server.setCors({"https://elsewhere.example"}, error));
        const int port = startOnFreePort(server, openConfig(), error);
        CHECK(port > 0);
        if (port <= 0) { return; }
        Browser b(port);
        CHECK(b.get("/api/status", {{"Origin", "https://elsewhere.example"}, {"Sec-Fetch-Site", "cross-site"}}).status == 200);
        server.stop();
    }
}

// R2-05: on a page with no password another web site's picture or player tag (no Origin, "Sec-Fetch-Site: cross-site") gets nothing.
void testR205CrossSiteTagsAreRefusedWithoutAPassword() {
    {
        WebServer server;
        server.setStatusProvider([] { return RadioStatus{}; });
        CHECK(server.setSessionOpener([](const std::string&) -> std::unique_ptr<WebSession> { return std::make_unique<StubSession>(); }));
        std::string error;
        const int port = startOnFreePort(server, openConfig(), error);
        CHECK(port > 0);
        if (port <= 0) { return; }
        Browser b(port);
        const httplib::Headers cross{{"Sec-Fetch-Site", "cross-site"}};
        CHECK(b.get("/api/status", cross).status == 403);
        // The two streams never end when they are accepted, so only the status line is read.
        for (const char* path : {"/api/events", "/api/audio"}) {
            RawConn c;
            CHECK(c.connect(port));
            CHECK(c.send(std::string("GET ") + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nSec-Fetch-Site: cross-site\r\n\r\n"));
            CHECK(c.readSome(5000).find(" 403 ") != std::string::npos);
        }
        CHECK(b.get("/api/tile/1/0/0", cross).status == 403);
        CHECK(b.get("/", cross).status == 200);   // following a link to the page is not what is refused
        CHECK(b.get("/api/status", {{"Sec-Fetch-Site", "same-origin"}}).status == 200);
        CHECK(b.get("/api/status", {{"Sec-Fetch-Site", "same-site"}}).status == 200);
        CHECK(b.get("/api/status", {{"Sec-Fetch-Site", "none"}}).status == 200);
        CHECK(b.get("/api/status").status == 200);   // a script on this computer sends no such header
        server.stop();
    }
    {
        WebServer server;   // with a password nothing changes: the cookie is what stands in the way
        server.setStatusProvider([] { return RadioStatus{}; });
        std::string error;
        const int port = startOnFreePort(server, ownerConfig(), error);
        CHECK(port > 0);
        if (port <= 0) { return; }
        Browser b(port);
        CHECK(b.get("/api/session", {{"Sec-Fetch-Site", "cross-site"}}).status == 200);
        server.stop();
    }
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// R2-08: the right listener password with a refused name cost a password check and counted nothing, so it could be repeated for ever.
void testR208RefusedNamesAreCounted() {
    WebServer server;
    server.setStatusProvider([] { return RadioStatus{}; });
    std::string error;
    const int port = startOnFreePort(server, roomConfig(2), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    Browser x(port);
    int refusedByName = 0, locked = 0;
    for (int i = 0; i < 20; ++i) {
        const int s = x.login("a<b>", kListenerPassword).status;
        if (s == 400) { ++refusedByName; } else if (s == 429) { ++locked; }
    }
    std::printf("R2-08: %d refused names were checked, then %d refused unread\n", refusedByName, locked);
    CHECK(refusedByName == static_cast<int>(kMaxNameRefusals));
    CHECK(locked == 20 - static_cast<int>(kMaxNameRefusals));
    CHECK(x.login("Bob", kListenerPassword).status == 429);   // this address, this door, until the window ends
    CHECK(x.login("admin", kOwnerPassword).status == 200);    // the owner's door is not touched
    server.stop();

    // A few tries at a taken name, then a free one: that is a person, and gets in. A full room is not a name refusal at all.
    WebServer server2;
    server2.setStatusProvider([] { return RadioStatus{}; });
    const int port2 = startOnFreePort(server2, roomConfig(2), error);
    CHECK(port2 > 0);
    if (port2 <= 0) { return; }
    Browser a(port2), y(port2);
    CHECK(a.login("Alice", kListenerPassword).status == 200);
    for (int i = 0; i < 5; ++i) { CHECK(y.login("alice", kListenerPassword).status == 409); }
    CHECK(y.login("Bob", kListenerPassword).status == 200);
    Browser z(port2);
    for (int i = 0; i < 15; ++i) { CHECK(z.login("Carol", kListenerPassword).status == 503); }
    server2.stop();
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// R2-11: a handler that throws answers with a fixed sentence, not with the exception's text (which can name a path).
void testR211AThrownErrorStaysOnThisComputer() {
    WebServer server;
    server.setStatusProvider([]() -> RadioStatus { throw std::runtime_error("boom: C:\\Users\\someone\\secret.txt"); });
    std::string error;
    const int port = startOnFreePort(server, openConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    Browser b(port);
    const Reply r = b.get("/api/status");
    CHECK(r.status == 500);
    CHECK(r.body.find("secret") == std::string::npos);
    CHECK(r.body.find("boom") == std::string::npos);
    CHECK(r.body.find("/api/status") != std::string::npos);   // which request it was is still said
    server.stop();
}

// R2-12: the read-only rule of a page with no password covers the chat and the room's controls too.
void testR212NoPasswordMeansNoChangeAnywhere() {
    WebServer server;
    server.setStatusProvider([] { return RadioStatus{}; });
    std::string error;
    const int port = startOnFreePort(server, openConfig(), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    Browser b(port);
    const Reply admin = b.post("/api/admin", "{\"op\":\"note\",\"text\":\"x\"}");
    CHECK(admin.status == 403 && admin.body.find("read-only") != std::string::npos);
    const Reply chat = b.post("/api/chat", "{\"text\":\"hi\"}");
    CHECK(chat.status == 403 && chat.body.find("read-only") != std::string::npos);
    server.stop();
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// R2-10: the session store keeps only digests of tokens; the bookmark sets must not keep the tokens themselves.
void testR210NoTokenIsKeptAsABookmarkName() {
    WebServer server;
    server.setStatusProvider([] { return RadioStatus{}; });
    std::string error;
    const int port = startOnFreePort(server, roomConfig(2), error);
    CHECK(port > 0);
    if (port <= 0) { return; }
    Browser owner(port), guest(port);
    CHECK(owner.login("admin", kOwnerPassword).status == 200);
    CHECK(guest.login("Alice", kListenerPassword).status == 200);
    const std::string token = owner.cookie.substr(owner.cookie.find('=') + 1);
    const std::string bm = "{\"name\":\"mine\",\"freqHz\":100000000,\"mode\":\"WFM\",\"bandwidthHz\":200000}";
    const int added = owner.post("/api/mybookmarks", bm).status;
    CHECK(added == 200 || added == 201);
    const std::vector<std::string> keys = server.bookmarkViewersForTests();
    CHECK(keys.size() == 1);
    CHECK(!token.empty() && std::find(keys.begin(), keys.end(), token) == keys.end());
    CHECK(owner.get("/api/mybookmarks").body.find("mine") != std::string::npos);   // still found by the sign-in that made it
    CHECK(guest.get("/api/mybookmarks").body.find("mine") == std::string::npos);   // and by no other
    CHECK(owner.post("/api/logout", "{}").status == 200);
    CHECK(server.bookmarkViewersForTests().empty());                              // signing out still takes the set with it
    server.stop();

    // The sweep of a full book asks whether a key's sign-in is still there: owner and listener alike.
    WebRoom room;
    RoomConfig rc;
    rc.listenersEnabled = true;
    rc.maxListeners = 2;
    room.configure(rc);
    std::string ownerToken, listenerToken;
    CHECK(room.issueOwner(1000, ownerToken, error));
    CHECK(room.joinListener(1000, "Alice", "192.0.2.1", "admin", listenerToken, error) == JoinResult::Ok);
    CHECK(room.holdsKey(sessionKeyOf(ownerToken), 1001));
    CHECK(room.holdsKey(sessionKeyOf(listenerToken), 1001));
    CHECK(!room.holdsKey(ownerToken, 1001));
    room.revoke(ownerToken, 1002);
    room.revoke(listenerToken, 1002);
    CHECK(!room.holdsKey(sessionKeyOf(ownerToken), 1003));
    CHECK(!room.holdsKey(sessionKeyOf(listenerToken), 1003));
}

#ifdef _WIN32
// ---------------------------------------------------------------------------------------------------------------------------------------
// The HTTPS terminator, in front of a small plain server of the test's own.
struct TlsRig {
    httplib::Server backend;
    std::thread th;
    TlsTerminator tls;
    std::atomic<int> backendSourcePort{0};
    int port = -1;
    bool start() {
        backend.Get("/port", [this](const httplib::Request& req, httplib::Response& res) {
            backendSourcePort = req.remote_port;
            res.set_content("ok", "text/plain");
        });
        const int bp = backend.bind_to_any_port("127.0.0.1");
        if (bp < 0) { return false; }
        th = std::thread([this] { backend.listen_after_bind(); });
        backend.wait_until_ready();
        std::string err;
        if (!tls.prepare(TlsOptions{}, err) || !tls.start("127.0.0.1", 0, bp, err)) {
            std::printf("TLS rig: %s\n", err.c_str());
            return false;
        }
        port = tls.boundPort();
        return port > 0;
    }
    ~TlsRig() {
        tls.stop();
        backend.stop();
        if (th.joinable()) { th.join(); }
    }
};

// R2-06: a client that sends its request and leaves must still be known by its own address when the plain server gets round to asking;
// without it the server called it 127.0.0.1, and its failures counted against this computer's own sign-in.
void testR206TheAddressOutlivesTheConnection() {
    TlsRig f;
    CHECK(f.start());
    if (f.port <= 0) { return; }
    {
        web_test::SchannelClient c;
        std::string err;
        CHECK(c.connectTcp("127.0.0.1", f.port) && c.handshake("localhost", 0, err));
        CHECK(c.request("GET", "/port", "Connection: close\r\n").status == 200);
    }
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    while (f.tls.connections() != 0 && Clock::now() < deadline) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    CHECK(f.tls.connections() == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(f.backendSourcePort.load() > 0);
    CHECK(f.tls.peerOf(f.backendSourcePort.load()) == "127.0.0.1");
}

// R2-09: if Windows will not say how large a record may be, the connection is closed (it used to be sent in pieces of nothing, for ever).
void testR209NoStreamSizesClosesTheConnection() {
    TlsRig f;
    CHECK(f.start());
    if (f.port <= 0) { return; }
    f.tls.failStreamSizesForTests(true);
    web_test::SchannelClient c;
    std::string err;
    CHECK(c.connectTcp("127.0.0.1", f.port) && c.handshake("localhost", 0, err));
    c.send("GET /port HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    std::string got;
    int last = 0;
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (Clock::now() < deadline && last >= 0) { last = c.receive(got, 200); }
    CHECK(last < 0);      // closed by the server
    CHECK(got.empty());   // and nothing was sent
}
#endif

}  // namespace

int main(int argc, char** argv) {
    const std::string only = argc > 1 ? argv[1] : "";
#define RUN(t) \
    if (only.empty() || std::string(#t).find(only) != std::string::npos) { std::printf("== %s\n", #t); std::fflush(stdout); t(); }
    RUN(testR202SilentConnectionsAndStreamsLeaveAWorker);
    RUN(testR203ParallelGuessesStopAtTheLimit);
    RUN(testR203ParallelRightPasswordsAllSignIn);
    RUN(testR204AnyOriginNeedsAPassword);
    RUN(testR205CrossSiteTagsAreRefusedWithoutAPassword);
    RUN(testR208RefusedNamesAreCounted);
    RUN(testR210NoTokenIsKeptAsABookmarkName);
    RUN(testR211AThrownErrorStaysOnThisComputer);
    RUN(testR212NoPasswordMeansNoChangeAnywhere);
#ifdef _WIN32
    RUN(testR206TheAddressOutlivesTheConnection);
    RUN(testR209NoStreamSizesClosesTheConnection);
#else
    SKIP_LINUX("HTTPS for the web page uses Windows' Schannel; UNPROVEN on Linux");
#endif
    return testSummary("test_web_review_r2");
}
