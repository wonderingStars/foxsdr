// server_host.cpp - see server_host.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/server_host.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>

#include <nlohmann/json.hpp>

#include "core/cat_scope.hpp"
#include "core/config.hpp"
#include "core/diag_log.hpp"
#include "core/secret_vault.hpp"
#include "core/thread_beats.hpp"
#include "engine/fox_engine_api.hpp"
#include "foxsdr_api.h"
#include "net/status_compose.hpp"
#include "net/web_auth.hpp"

namespace cascade::engine {

namespace {

using nlohmann::json;

constexpr std::size_t kMaxFieldChars = 256;  // an address, an account name: nothing here is longer
constexpr std::size_t kMaxRecordChars = 512;
constexpr std::size_t kMaxPasswordChars = 256;

bool readRange(const json& j, const char* key, int lo, int hi, std::optional<int>& dst, std::string& error) {
    const auto it = j.find(key);
    if (it == j.end()) { return true; }
    if (!it->is_number_integer()) {
        error = std::string(key) + " must be a whole number";
        return false;
    }
    const long long v = it->get<long long>();
    if (v < lo || v > hi) {
        error = std::string(key) + " must be between " + std::to_string(lo) + " and " + std::to_string(hi);
        return false;
    }
    dst = static_cast<int>(v);
    return true;
}

// 40 hexadecimal digits, or empty.
bool thumbprintOk(const std::string& t) {
    if (t.empty()) { return true; }
    if (t.size() != 40) { return false; }
    for (const char c : t) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) { return false; }
    }
    return true;
}

// Every key of `j` must be in `known`.
bool onlyKnown(const json& j, const std::set<std::string>& known, const char* where, std::string& error) {
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (known.count(it.key()) == 0) {
            error = std::string("unknown key \"") + it.key() + "\" in " + where;
            return false;
        }
    }
    return true;
}

bool readBool(const json& j, const char* key, std::optional<bool>& dst, std::string& error) {
    const auto it = j.find(key);
    if (it == j.end()) { return true; }
    if (!it->is_boolean()) {
        error = std::string(key) + " must be true or false";
        return false;
    }
    dst = it->get<bool>();
    return true;
}

bool readPort(const json& j, const char* key, std::optional<int>& dst, std::string& error) {
    const auto it = j.find(key);
    if (it == j.end()) { return true; }
    if (!it->is_number_integer()) {
        error = std::string(key) + " must be a whole number";
        return false;
    }
    const long long v = it->get<long long>();
    if (v < cascade::net::kMinPort || v > cascade::net::kMaxPort) {
        error = std::string(key) + " must be between " + std::to_string(cascade::net::kMinPort) + " and " +
                std::to_string(cascade::net::kMaxPort);
        return false;
    }
    dst = static_cast<int>(v);
    return true;
}

bool readText(const json& j, const char* key, std::size_t maxChars, std::optional<std::string>& dst, std::string& error) {
    const auto it = j.find(key);
    if (it == j.end()) { return true; }
    if (!it->is_string()) {
        error = std::string(key) + " must be a string";
        return false;
    }
    std::string v = it->get<std::string>();
    if (v.size() > maxChars) {
        error = std::string(key) + " is too long";
        return false;
    }
    dst = std::move(v);
    return true;
}

}  // namespace

bool parseServerConfigRequest(const std::string& text, ServerConfigRequest& out, std::string& error) {
    out = ServerConfigRequest{};
    json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
        error = "the configuration must be a JSON object";
        return false;
    }
    if (!onlyKnown(j, {"web", "cat", "tci", "udp"}, "the configuration", error)) { return false; }
    bool said = false;
    if (const auto w = j.find("web"); w != j.end()) {
        if (!w->is_object()) {
            error = "web must be an object";
            return false;
        }
        if (!onlyKnown(*w, {"enabled", "bindAddress", "port", "username", "password", "passwordRecord", "clearPassword", "tls", "tlsThumbprint", "listeners",
                            "listenerPassword", "listenerPasswordRecord", "clearListenerPassword", "maxListeners", "listenerIdleSeconds", "listenerSessionSeconds",
                            "listenersMayTune", "chat"},
                       "web", error)) {
            return false;
        }
        if (!readBool(*w, "tls", out.webTls, error) || !readText(*w, "tlsThumbprint", kMaxFieldChars, out.webTlsThumbprint, error) ||
            !readBool(*w, "listeners", out.webListeners, error) || !readText(*w, "listenerPassword", kMaxPasswordChars, out.webListenerPassword, error) ||
            !readText(*w, "listenerPasswordRecord", kMaxRecordChars, out.webListenerPasswordRecord, error) ||
            !readRange(*w, "maxListeners", 1, 32, out.webMaxListeners, error) || !readRange(*w, "listenerIdleSeconds", 0, 86400, out.webListenerIdleSeconds, error) ||
            !readRange(*w, "listenerSessionSeconds", 0, 43200, out.webListenerSessionSeconds, error) ||
            !readBool(*w, "listenersMayTune", out.webListenersMayTune, error) || !readBool(*w, "chat", out.webChat, error)) {
            return false;
        }
        {
            std::optional<bool> clearL;
            if (!readBool(*w, "clearListenerPassword", clearL, error)) { return false; }
            if (clearL.has_value() && !*clearL) {
                error = "clearListenerPassword can only be true";
                return false;
            }
            out.webListenerClearPassword = clearL.value_or(false);
        }
        if (out.webTlsThumbprint.has_value() && !thumbprintOk(*out.webTlsThumbprint)) {
            error = "tlsThumbprint must be the 40 hexadecimal digits of a certificate's thumbprint, or empty for the program's own certificate";
            return false;
        }
        {
            const int lforms = (out.webListenerPassword.has_value() ? 1 : 0) + (out.webListenerPasswordRecord.has_value() ? 1 : 0) + (out.webListenerClearPassword ? 1 : 0);
            if (lforms > 1) {
                error = "give one of listenerPassword, listenerPasswordRecord and clearListenerPassword";
                return false;
            }
            if (out.webListenerPassword.has_value() && out.webListenerPassword->size() < cascade::net::kMinPasswordLength) {
                error = "the listener password must be at least " + std::to_string(cascade::net::kMinPasswordLength) + " characters";
                return false;
            }
            if (out.webListenerPasswordRecord.has_value()) {
                cascade::net::PasswordRecord rec;
                std::string why;
                if (!cascade::net::PasswordRecord::parse(*out.webListenerPasswordRecord, rec, why)) {
                    error = "listenerPasswordRecord is not a password record (" + why + ")";
                    return false;
                }
            }
        }
        if (!readBool(*w, "enabled", out.webEnabled, error) || !readPort(*w, "port", out.webPort, error) ||
            !readText(*w, "bindAddress", kMaxFieldChars, out.webBindAddress, error) ||
            !readText(*w, "username", kMaxFieldChars, out.webUsername, error) ||
            !readText(*w, "password", kMaxPasswordChars, out.webPassword, error) ||
            !readText(*w, "passwordRecord", kMaxRecordChars, out.webPasswordRecord, error)) {
            return false;
        }
        std::optional<bool> clear;
        if (!readBool(*w, "clearPassword", clear, error)) { return false; }
        if (clear.has_value() && !*clear) {
            error = "clearPassword can only be true";
            return false;
        }
        out.webClearPassword = clear.value_or(false);
        // An EMPTY address or account name resets to the default (core/config.hpp's rule); a literal the policy would never bind is
        // refused here rather than stored, so the file can never hold one this op wrote.
        if (out.webBindAddress.has_value()) {
            if (out.webBindAddress->empty()) {
                out.webBindAddress = cascade::net::WebServerConfig{}.bindAddress;
            } else if (!cascade::net::isAcceptableBindAddress(*out.webBindAddress)) {
                error = "bindAddress is not an address the server accepts (127.0.0.1, 0.0.0.0, or the literal address of one interface)";
                return false;
            }
        }
        if (out.webUsername.has_value() && out.webUsername->empty()) {
            out.webUsername = cascade::net::WebServerConfig{}.username;
        }
        const int forms = (out.webPassword.has_value() ? 1 : 0) + (out.webPasswordRecord.has_value() ? 1 : 0) +
                          (out.webClearPassword ? 1 : 0);
        if (forms > 1) {
            error = "give one of password, passwordRecord and clearPassword";
            return false;
        }
        if (out.webPassword.has_value() && out.webPassword->size() < cascade::net::kMinPasswordLength) {
            error = "the password must be at least " + std::to_string(cascade::net::kMinPasswordLength) + " characters";
            return false;
        }
        if (out.webPasswordRecord.has_value()) {
            cascade::net::PasswordRecord rec;
            std::string why;
            if (!cascade::net::PasswordRecord::parse(*out.webPasswordRecord, rec, why)) {
                error = "passwordRecord is not a password record (" + why + ")";
                return false;
            }
        }
        said = said || !w->empty();
    }
    if (const auto c = j.find("cat"); c != j.end()) {
        if (!c->is_object()) {
            error = "cat must be an object";
            return false;
        }
        if (!onlyKnown(*c, {"enabled", "bindAll", "port", "allow"}, "cat", error)) { return false; }
        if (!readBool(*c, "enabled", out.catEnabled, error) || !readBool(*c, "bindAll", out.catBindAll, error) ||
            !readPort(*c, "port", out.catPort, error) || !readText(*c, "allow", cascade::net::kPeerAllowMaxChars, out.catAllow, error)) {
            return false;
        }
        if (out.catAllow.has_value() && !out.catAllow->empty()) {
            cascade::net::PeerAllow probe;
            std::string why;
            if (!cascade::net::PeerAllow::parse(*out.catAllow, probe, why)) { error = "allow: " + why; return false; }
        }
        said = said || !c->empty();
    }
    if (const auto t = j.find("tci"); t != j.end()) {
        if (!t->is_object()) {
            error = "tci must be an object";
            return false;
        }
        if (!onlyKnown(*t, {"enabled", "bindAll", "port", "allow"}, "tci", error)) { return false; }
        if (!readBool(*t, "enabled", out.tciEnabled, error) || !readBool(*t, "bindAll", out.tciBindAll, error) ||
            !readPort(*t, "port", out.tciPort, error) || !readText(*t, "allow", cascade::net::kPeerAllowMaxChars, out.tciAllow, error)) {
            return false;
        }
        if (out.tciAllow.has_value() && !out.tciAllow->empty()) {
            // The list is judged when it is typed (the same sentences as the other servers'); an empty one is how the person clears it.
            cascade::net::PeerAllow probe;
            std::string why;
            if (!cascade::net::PeerAllow::parse(*out.tciAllow, probe, why)) { error = "allow: " + why; return false; }
        }
        said = said || !t->empty();
    }
    if (const auto u = j.find("udp"); u != j.end()) {
        if (!u->is_object()) {
            error = "udp must be an object";
            return false;
        }
        if (!onlyKnown(*u, {"enabled", "host", "port", "radio", "packetFrames"}, "udp", error)) { return false; }
        if (!readBool(*u, "enabled", out.udpEnabled, error) || !readText(*u, "host", 253, out.udpHost, error)) { return false; }
        // The destination port belongs to the receiver, not to a listener of ours: any port from 1 to 65535.
        for (const char* key : {"port", "radio", "packetFrames"}) {
            const auto it = u->find(key);
            if (it == u->end()) { continue; }
            if (!it->is_number_integer()) {
                error = std::string(key) + " must be a whole number";
                return false;
            }
            const long long v = it->get<long long>();
            const std::string k = key;
            if (k == "port") {
                if (v < 1 || v > 65535) { error = "port must be between 1 and 65535"; return false; }
                out.udpPort = static_cast<int>(v);
            } else if (k == "radio") {
                if (v < 1 || v > 8) { error = "radio must be a number from 1 to 8"; return false; }
                out.udpRadio = static_cast<int>(v);
            } else {
                if (v != 480 && v != 960) { error = "packetFrames must be 480 or 960"; return false; }
                out.udpPacketFrames = static_cast<int>(v);
            }
        }
        if (out.udpHost.has_value()) {
            if (out.udpHost->empty()) {
                out.udpHost = ServerConfig::Udp{}.host;   // an emptied host resets to the loopback default, never to a wider one
            } else {
                for (const char c : *out.udpHost) {
                    if (static_cast<unsigned char>(c) <= 0x20 || static_cast<unsigned char>(c) >= 0x7F) {
                        error = "host must be an address or a name without spaces or control characters";
                        return false;
                    }
                }
            }
        }
        said = said || !u->empty();
    }
    if (!said) {
        error = "the configuration says nothing";  // "{}" is a client that meant to say something and did not
        return false;
    }
    return true;
}

ServerHost::ServerHost() {
    // The figures a panel reads, refreshed from the server at every read while it runs (Counters). Set here, before any thread exists.
    webCounters_.sampler = [this](const Counters& c) {
        if (!webServer_.running()) { return; }
        c.clients.store(static_cast<int>(webServer_.sessionCount()), std::memory_order_relaxed);
        c.audioListeners.store(static_cast<int>(webServer_.audioListeners()), std::memory_order_relaxed);
    };
    catCounters_.sampler = [this](const Counters& c) {
        if (!catServer_.running()) { return; }
        c.clients.store(catServer_.clientCount(), std::memory_order_relaxed);
        c.commands.store(catServer_.commandCount(), std::memory_order_relaxed);
    };
    // THE LISTENERS' USE, counted (shell retirement R3). The servers call this from their own threads - a request answered with anything but 404 or
    // 401, a client accepted - and what it does is one relaxed increment: nothing here names a recorder or anything that could send, and the window
    // that wants to note "browser" / "CAT" reads the two counters through the table (fact.web.served, fact.cat.accepted). The servers take the
    // callback only while stopped, and these are stopped here; they stay installed across the listeners' restarts.
    (void)webServer_.setUsageCallback([this] { webCounters_.served.fetch_add(1, std::memory_order_relaxed); });
    catServer_.setUsageCallback([this] { catCounters_.accepted.fetch_add(1, std::memory_order_relaxed); });
    // THE PICTURES (stage 5e): the feed polls the decoders through the provider attach() is given, encodes on its worker while the web server
    // listens, and hands the served set to the server.
    ImageFeed::Hooks h;
    h.serving = [this] { return webListening(); };
    h.publish = [this](std::vector<cascade::net::WebImage> set) { webServer_.setImages(std::move(set)); };
    tciCounters_.sampler = [this](const Counters& c) {
        if (tciServer_.running()) {
            c.clients.store(tciServer_.clientCount(), std::memory_order_relaxed);
            c.commands.store(tciServer_.commandCount(), std::memory_order_relaxed);
        }
        // (for the UDP stream `served` is the datagrams sent: the sender's own counter, read at the call)
        c.served.store(udpSender_.packetsSent(), std::memory_order_relaxed);
    };
    tciServer_.setUsageCallback([this] { tciCounters_.accepted.fetch_add(1, std::memory_order_relaxed); });
    images_.attach(std::move(h));
}

ServerHost::~ServerHost() {
    shutdown();
    if (hashing_.valid()) { hashing_.wait(); }
}

void ServerHost::attach(Providers p) {
    if (p.webStatus) { (void)webServer_.setStatusProvider(std::move(p.webStatus)); }
    if (p.webSession) { (void)webServer_.setSessionOpener(std::move(p.webSession)); }
    if (p.catSession) { catServer_.setSessionOpener(std::move(p.catSession)); }
    if (p.tciBackend) { tciServer_.setBackendOpener(std::move(p.tciBackend)); }
    if (p.udpReader) { udpReader_ = std::move(p.udpReader); }
    if (p.pollImages) { images_.setPoll(std::move(p.pollImages)); }
    if (p.isPrivatePlugin) { images_.setPrivate(std::move(p.isPrivatePlugin)); }
}

// ---- the worker ---------------------------------------------------------------------------------------------------------------------

bool ServerHost::stopping() const {
    std::lock_guard<std::mutex> lk(wm_);
    return wStop_;
}

void ServerHost::kick(bool retry) {
    if (!hosting_.load(std::memory_order_relaxed)) { return; }
    {
        std::lock_guard<std::mutex> lk(wm_);
        if (wStop_) { return; }
        wKick_ = true;
        wRetry_ = wRetry_ || retry;
        if (!worker_.joinable()) { worker_ = std::thread([this] { workerLoop(); }); }
    }
    wcv_.notify_one();
}

void ServerHost::workerLoop() {
    // THE HEARTBEAT (core/thread_beats.hpp, 6.27). Parked until a kick is a declared wait ("job"); a reconcile that wedges
    // in a server's start or stop is named by phase ("reconcile-web", "reconcile-cat").
    cascade::core::beats::Registration beat(cascade::core::beats::kThreadServerHost);
    std::unique_lock<std::mutex> lk(wm_);
    for (;;) {
        beat.wait(cascade::core::beats::kWaitJob);
        wcv_.wait(lk, [this] { return wStop_ || wKick_; });
        beat.beat("woke");
        if (wStop_) { return; }
        const bool retry = wRetry_;
        wKick_ = false;
        wRetry_ = false;
        wBusy_ = true;
        lk.unlock();
        beat.beat("reconcile-web");
        reconcileWeb(retry);
        beat.beat("reconcile-cat");
        if (!stopping()) { reconcileCat(retry); }
        beat.beat("reconcile-tci");
        if (!stopping()) { reconcileTci(retry); }
        beat.beat("reconcile-udp");
        if (!stopping()) { reconcileUdp(retry); }
        lk.lock();
        wBusy_ = false;
        widleCv_.notify_all();
    }
}

bool ServerHost::waitIdle(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(wm_);
    return widleCv_.wait_for(lk, timeout, [this] { return !wKick_ && !wBusy_; });
}

namespace {
bool sameWeb(const cascade::net::WebServerConfig& a, const cascade::net::WebServerConfig& b) {
    return a.enabled == b.enabled && a.bindAddress == b.bindAddress && a.port == b.port && a.username == b.username &&
           a.passwordRecord == b.passwordRecord && a.tlsEnabled == b.tlsEnabled && a.tlsCertThumbprint == b.tlsCertThumbprint && a.tlsCertFile == b.tlsCertFile &&
           a.listenersEnabled == b.listenersEnabled && a.listenerPasswordRecord == b.listenerPasswordRecord && a.maxListeners == b.maxListeners &&
           a.listenerIdleSeconds == b.listenerIdleSeconds && a.listenerSessionSeconds == b.listenerSessionSeconds && a.listenersMayTune == b.listenersMayTune &&
           a.chatEnabled == b.chatEnabled && a.passwordUnreadable == b.passwordUnreadable;
}
}  // namespace

// Makes the web server match the configuration as it is now. Start-or-restart is WebServer::start itself (it stops a running server first,
// and drops every session: the binding, and possibly the password, may have just changed). A configuration that was already tried and refused
// is not tried again unless asked (retry): a port something else holds is the operator's to fix, and a loop that hammered it would help no one.
void ServerHost::reconcileWeb(bool retry) {
    cascade::net::WebServerConfig want = config().web;
    // M3: a password that was saved but could not be opened reads as empty; the server must not come up open because of that.
    want.passwordUnreadable = want.passwordRecord.empty() && cascade::core::vault::wasUnreadable("webPasswordRecord");
    if (want.tlsEnabled) {
        // The program's own certificate is kept beside the settings (its key in the user's key store, not exportable), so the fingerprint a browser was told to trust
        // is the same at the next start; with no folder known it is made for this run only.
        std::string folder;
        {
            std::lock_guard<std::mutex> lk(m_);
            folder = certFolder_;
        }
        if (!folder.empty() && want.tlsCertFile.empty()) { want.tlsCertFile = (std::filesystem::path(folder) / "web-tls.cer").string(); }
    }
    if (!want.enabled) {
        if (webServer_.running()) { webServer_.stop(); }  // (may block: the worker's business, not the pass's)
        webRunCfg_.reset();
        webAttempt_.reset();
        webCounters_.clients.store(0, std::memory_order_relaxed);
        webCounters_.audioListeners.store(0, std::memory_order_relaxed);
        webListening_.store(false, std::memory_order_relaxed);
        setWeb(Listener{});
        return;
    }
    // A PASSWORD IS BEING HASHED (SERVER_CONFIG's "password", on its own worker): the restart waits for its record, so the server comes up with
    // the password the operator just set, once - not first without it (an off-machine bind would be refused for the want of one, and a
    // loopback one served openly for the length of a hash). poll() wakes this when the hash is done. Switching OFF is never held back.
    if (passwordPending_.load(std::memory_order_relaxed) || listenerPending_.load(std::memory_order_relaxed)) { return; }
    if (webServer_.running() && webRunCfg_.has_value() && sameWeb(*webRunCfg_, want)) { return; }
    if (!webServer_.running() && webAttempt_.has_value() && sameWeb(*webAttempt_, want) && !retry) { return; }

    std::string error;
    const bool ok = webServer_.start(want, error);
    webAttempt_ = want;
    Listener l;
    if (ok) {
        webRunCfg_ = want;
        l.running = true;
        l.boundPort = webServer_.boundPort();
        // The addresses a phone would type, for the panel's "reachable at" line: only when the binding can be reached from elsewhere (the
        // adapter walk is a syscall nobody needs for a loopback server).
        if (webServer_.decision().reachableOffMachine) { l.addresses = cascade::net::localInterfaceAddresses(); }
        {
            const cascade::net::WebServer::TlsInfo ti = webServer_.tlsInfo();
            l.tls = ti.active;
            l.tlsSelfSigned = ti.active && ti.selfSigned;
            l.tlsFingerprint = ti.active ? ti.fingerprintSha256 : std::string();
            l.tlsNotAfter = ti.active ? static_cast<long long>(ti.notAfter) : 0;
        }
        // The PORT and the SCOPE, never the password record and never the bind address's provenance: this line goes in a file the user may send us.
        cascade::core::diagLogf("web: serving on port %d", l.boundPort);
    } else {
        webRunCfg_.reset();
        l.refusal = error;  // the policy's refusal text is written to be shown verbatim; a bind failure's is too
        cascade::core::diagWarnf("web: server refused to start (%s)", error.c_str());
        webCounters_.clients.store(0, std::memory_order_relaxed);
        webCounters_.audioListeners.store(0, std::memory_order_relaxed);
    }
    webListening_.store(ok, std::memory_order_relaxed);
    setWeb(std::move(l));
    // A server that is listening is served its pictures: the feed's worker polls and encodes from now (it sleeps while nobody listens).
    if (ok) { images_.wake(); }
}

void ServerHost::reconcileCat(bool retry) {
    const ServerConfig::Cat want = config().cat;
    // a saved "reachable" with no typed list is this computer only while no window offers the tick (core/cat_scope.hpp)
    const bool wide = cascade::core::catReachesOtherComputers(want.bindAll, want.allow);
    if (!want.enabled) {
        if (catServer_.running()) { catServer_.stop(); }
        catRunCfg_.reset();
        catAttempt_.reset();
        catCounters_.clients.store(0, std::memory_order_relaxed);
        catCounters_.commands.store(0, std::memory_order_relaxed);
        setCat(Listener{});
        return;
    }
    if (catServer_.running() && catRunCfg_.has_value() && *catRunCfg_ == want) { return; }
    if (!catServer_.running() && catAttempt_.has_value() && *catAttempt_ == want && !retry) { return; }
    if (catServer_.running()) { catServer_.stop(); }  // a port or scope change needs a fresh listener
    std::string error;
    // BEYOND THIS COMPUTER ONLY TO LISTED COMPUTERS (the CAT protocol has no password): the list is read first; a missing or unusable one is the refusal, and no socket is made.
    cascade::net::PeerAllow peers;
    bool ok = false;
    if (wide && !cascade::net::PeerAllow::parse(want.allow, peers, error)) {
        error = "to let other computers connect to the CAT interface, list the computers that may: " + error;
    } else {
        ok = catServer_.start(static_cast<std::uint16_t>(want.port), wide, error, peers);
    }
    catAttempt_ = want;
    Listener l;
    if (ok) {
        catRunCfg_ = want;
        l.running = true;
        l.boundPort = static_cast<int>(catServer_.boundPort());
        // The 120 s freeze that started this whole feature was a CAT client being shut down. Whether one was connected at all is the first
        // question a hang report from that path has to answer.
        cascade::core::diagLogf("cat: listening on port %d (%s)", want.port, wide ? "the listed computers" : "loopback");
    } else {
        // Left enabled in the config on purpose: the usual cause is a port held by something else (a real rigctld), which the user fixes
        // and retries. Silently turning the setting off would hide that.
        catRunCfg_.reset();
        l.refusal = error;
        cascade::core::diagWarnf("cat: listener refused on port %d (%s)", want.port, error.c_str());
        catCounters_.clients.store(0, std::memory_order_relaxed);
        catCounters_.commands.store(0, std::memory_order_relaxed);
    }
    setCat(std::move(l));
}

// TCI: the same shape as CAT. Left enabled in the config when the start is refused (the usual cause is a port something else holds), with the sentence
// in fact.tci.refusal; the next SERVER_CONFIG (even one that says nothing new) tries again.
void ServerHost::reconcileTci(bool retry) {
    const ServerConfig::Tci want = config().tci;
    if (!want.enabled) {
        if (tciServer_.running()) { tciServer_.stop(); }
        tciRunCfg_.reset();
        tciAttempt_.reset();
        tciCounters_.clients.store(0, std::memory_order_relaxed);
        tciCounters_.commands.store(0, std::memory_order_relaxed);
        setTci(Listener{});
        return;
    }
    if (tciServer_.running() && tciRunCfg_.has_value() && *tciRunCfg_ == want) { return; }
    if (!tciServer_.running() && tciAttempt_.has_value() && *tciAttempt_ == want && !retry) { return; }
    if (tciServer_.running()) { tciServer_.stop(); }
    std::string error;
    // BEYOND THIS COMPUTER ONLY TO LISTED COMPUTERS (the TCI protocol has no password): the list is read first; a missing or unusable one is the refusal, and
    // no socket is made. The server checks the same itself.
    cascade::net::PeerAllow peers;
    bool ok = false;
    if (want.bindAll && !cascade::net::PeerAllow::parse(want.allow, peers, error)) {
        error = "to let other computers connect to the TCI interface, list the computers that may: " + error;
    } else {
        ok = tciServer_.start(static_cast<std::uint16_t>(want.port), want.bindAll, error, peers);
    }
    tciAttempt_ = want;
    Listener l;
    if (ok) {
        tciRunCfg_ = want;
        l.running = true;
        l.boundPort = static_cast<int>(tciServer_.boundPort());
        cascade::core::diagLogf("tci: listening on port %d (%s)", want.port, want.bindAll ? "the listed computers" : "loopback");
    } else {
        tciRunCfg_.reset();
        l.refusal = error;
        cascade::core::diagWarnf("tci: listener refused on port %d (%s)", want.port, error.c_str());
        tciCounters_.clients.store(0, std::memory_order_relaxed);
        tciCounters_.commands.store(0, std::memory_order_relaxed);
    }
    setTci(std::move(l));
}

void ServerHost::reconcileUdp(bool retry) {
    const ServerConfig::Udp want = config().udp;
    if (!want.enabled) {
        if (udpSender_.running()) { udpSender_.stop(); }
        udpRunCfg_.reset();
        udpAttempt_.reset();
        setUdp(Listener{});
        return;
    }
    if (udpSender_.running() && udpRunCfg_.has_value() && *udpRunCfg_ == want) { return; }
    if (!udpSender_.running() && udpAttempt_.has_value() && *udpAttempt_ == want && !retry) { return; }
    if (udpSender_.running()) { udpSender_.stop(); }
    std::string error;
    bool ok = false;
    if (!udpReader_) {
        error = "audio over the network has no engine session to read from";
    } else {
        ok = udpSender_.start(want.host, want.port, want.packetFrames, udpReader_(want.radio), error);
    }
    udpAttempt_ = want;
    Listener l;
    if (ok) {
        udpRunCfg_ = want;
        l.running = true;
        l.boundPort = want.port;
        cascade::core::diagLogf("udp audio: sending radio %d to port %d", want.radio, want.port);
    } else {
        udpRunCfg_.reset();
        l.refusal = error;
        cascade::core::diagWarnf("udp audio: refused (%s)", error.c_str());
    }
    setUdp(std::move(l));
}

void ServerHost::shutdown() {
    std::thread w;
    {
        std::lock_guard<std::mutex> lk(wm_);
        wStop_ = true;
        w = std::move(worker_);
    }
    wcv_.notify_all();
    if (w.joinable() && w.get_id() != std::this_thread::get_id()) { w.join(); }
    // The pictures' worker publishes into the web server: it ends first.
    images_.shutdown();
    // A hard stop each: when it returns no thread of the server runs and every client is closed (what makes destroying them safe).
    webServer_.stop();
    catServer_.stop();
    tciServer_.stop();
    udpSender_.stop();
    webRunCfg_.reset();
    catRunCfg_.reset();
    tciRunCfg_.reset();
    udpRunCfg_.reset();
    webListening_.store(false, std::memory_order_relaxed);
    setWeb(Listener{});
    setCat(Listener{});
    setTci(Listener{});
    setUdp(Listener{});
    widleCv_.notify_all();
}

ServerHost::Outcome ServerHost::apply(const ServerConfigRequest& r) {
    Outcome out;
    out.status = FOXAPI_OK;
    bool changed = false;
    bool passwordAsked = false;
    bool listenerPasswordAsked = false;
    {
        std::lock_guard<std::mutex> lk(m_);
        const auto set = [&](auto& dst, const auto& v) {
            if (!(dst == v)) {
                dst = v;
                changed = true;
            }
        };
        if (r.webEnabled) { set(cfg_.web.enabled, *r.webEnabled); }
        if (r.webBindAddress) { set(cfg_.web.bindAddress, *r.webBindAddress); }
        if (r.webPort) { set(cfg_.web.port, *r.webPort); }
        if (r.webUsername) { set(cfg_.web.username, *r.webUsername); }
        if (r.webTls) { set(cfg_.web.tlsEnabled, *r.webTls); }
        if (r.webTlsThumbprint) { set(cfg_.web.tlsCertThumbprint, *r.webTlsThumbprint); }
        if (r.webListeners) { set(cfg_.web.listenersEnabled, *r.webListeners); }
        if (r.webMaxListeners) { set(cfg_.web.maxListeners, *r.webMaxListeners); }
        if (r.webListenerIdleSeconds) { set(cfg_.web.listenerIdleSeconds, *r.webListenerIdleSeconds); }
        if (r.webListenerSessionSeconds) { set(cfg_.web.listenerSessionSeconds, *r.webListenerSessionSeconds); }
        if (r.webListenersMayTune) { set(cfg_.web.listenersMayTune, *r.webListenersMayTune); }
        if (r.webChat) { set(cfg_.web.chatEnabled, *r.webChat); }
        if (r.webListenerPasswordRecord) {
            ++listenerGeneration_;
            waitingListenerPlain_.reset();
            set(cfg_.web.listenerPasswordRecord, *r.webListenerPasswordRecord);
        }
        if (r.webListenerClearPassword) {
            ++listenerGeneration_;
            waitingListenerPlain_.reset();
            set(cfg_.web.listenerPasswordRecord, std::string());
        }
        if (r.webListenerPassword) {
            ++listenerGeneration_;
            listenerPasswordAsked = true;
            listenerPending_.store(true, std::memory_order_relaxed);   // raised inside the same critical section as the configuration it guards (see the owner's password below)
            if (listenerHashing_.valid()) { waitingListenerPlain_ = *r.webListenerPassword; }
        }
        if (r.catEnabled) { set(cfg_.cat.enabled, *r.catEnabled); }
        if (r.catBindAll) { set(cfg_.cat.bindAll, *r.catBindAll); }
        if (r.catPort) { set(cfg_.cat.port, *r.catPort); }
        if (r.catAllow) { set(cfg_.cat.allow, *r.catAllow); }
        if (r.tciEnabled) { set(cfg_.tci.enabled, *r.tciEnabled); }
        if (r.tciBindAll) { set(cfg_.tci.bindAll, *r.tciBindAll); }
        if (r.tciPort) { set(cfg_.tci.port, *r.tciPort); }
        if (r.tciAllow) { set(cfg_.tci.allow, *r.tciAllow); }
        if (r.udpEnabled) { set(cfg_.udp.enabled, *r.udpEnabled); }
        if (r.udpHost) { set(cfg_.udp.host, *r.udpHost); }
        if (r.udpPort) { set(cfg_.udp.port, *r.udpPort); }
        if (r.udpRadio) { set(cfg_.udp.radio, *r.udpRadio); }
        if (r.udpPacketFrames) { set(cfg_.udp.packetFrames, *r.udpPacketFrames); }
        if (r.webPasswordRecord) {
            ++passwordGeneration_;  // whatever was being hashed is no longer the answer
            waitingPlain_.reset();
            set(cfg_.web.passwordRecord, *r.webPasswordRecord);
        }
        if (r.webClearPassword) {
            ++passwordGeneration_;
            waitingPlain_.reset();
            set(cfg_.web.passwordRecord, std::string());
        }
        if (r.webPassword) {
            ++passwordGeneration_;
            passwordAsked = true;
            // PENDING BEFORE THE CONFIGURATION THAT SWITCHES THE SERVER ON CAN BE READ (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31). The worker
            // (reconcileWeb) reads the configuration under this lock and the flag after it; the flag used to be raised below, after the lock was gone, so a worker that
            // was already inside reconcileWeb could read the new configuration in the gap with the flag still down - and start the server with the old (or no)
            // password record, open on a loopback bind for the length of a hash, which is exactly what the flag exists to prevent. Raised here, inside the same
            // critical section as the configuration it guards, no reader can see one without the other.
            passwordPending_.store(true, std::memory_order_relaxed);
            if (hashing_.valid()) {
                waitingPlain_ = *r.webPassword;  // one hash at a time; the newest wish is the one that runs next
            } else {
                // (started outside the lock below)
            }
        }
    }
    if (afterConfigForTest_) { afterConfigForTest_(); }   // (tests only: where a worker already inside reconcileWeb may read the new configuration)
    if (passwordAsked) {
        if (!hashing_.valid()) { startHash(*r.webPassword, passwordGeneration_); }
        changed = true;
        out.message = "accepted; the password is being hashed and its record will follow";
    }
    if (listenerPasswordAsked) {
        if (!listenerHashing_.valid()) {
            const std::uint64_t gen = listenerGeneration_;
            listenerHashing_ = std::async(std::launch::async, [plain = *r.webListenerPassword, gen]() mutable {
                cascade::core::beats::Registration beat(cascade::core::beats::kThreadPasswordHash);
                beat.beat("hash");
                Hashed h;
                h.generation = gen;
                cascade::net::PasswordRecord rec;
                h.ok = cascade::net::hashPassword(plain, rec, h.error);
                if (h.ok) { h.record = rec.serialize(); }
                std::fill(plain.begin(), plain.end(), '\0');   // the plaintext does not outlive its hash
                return h;
            });
        }
        changed = true;
        if (out.message.empty()) { out.message = "accepted; the listener password is being hashed and its record will follow"; }
    }
    if (changed) {
        bump();
    } else {
        out.status = FOXAPI_NO_CHANGE;
        out.message = "the configuration already says that";
    }
    // The listeners are made to match - and a refused one tried again - whatever the answer: "apply" is the operator asking, and the same
    // configuration said again is how a port that was held and has been freed is retried. A password in flight restarts the web server
    // when its record lands (poll).
    kick(true);
    return out;
}

void ServerHost::startHash(std::string plain, std::uint64_t generation) {
    hashing_ = std::async(std::launch::async, [plain = std::move(plain), generation]() mutable {
        // THE HEARTBEAT (core/thread_beats.hpp, 6.27): the hash is the thread's life; it is the long job of the Feed kind.
        cascade::core::beats::Registration beat(cascade::core::beats::kThreadPasswordHash);
        beat.beat("hash");
        Hashed h;
        h.generation = generation;
        cascade::net::PasswordRecord rec;
        h.ok = cascade::net::hashPassword(plain, rec, h.error);
        if (h.ok) { h.record = rec.serialize(); }
        std::fill(plain.begin(), plain.end(), '\0');  // the plaintext does not outlive its hash
        return h;
    });
}

void ServerHost::pollListener() {
    if (!listenerHashing_.valid()) { return; }
    if (listenerHashing_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { return; }
    Hashed h = listenerHashing_.get();
    std::optional<std::string> next;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (h.ok && h.generation == listenerGeneration_ && cfg_.web.listenerPasswordRecord != h.record) { cfg_.web.listenerPasswordRecord = h.record; }
        next = std::move(waitingListenerPlain_);
        waitingListenerPlain_.reset();
    }
    if (next.has_value()) {
        const std::uint64_t gen = listenerGeneration_;
        listenerHashing_ = std::async(std::launch::async, [plain = std::move(*next), gen]() mutable {
            cascade::core::beats::Registration beat(cascade::core::beats::kThreadPasswordHash);
            beat.beat("hash");
            Hashed r;
            r.generation = gen;
            cascade::net::PasswordRecord rec;
            r.ok = cascade::net::hashPassword(plain, rec, r.error);
            if (r.ok) { r.record = rec.serialize(); }
            std::fill(plain.begin(), plain.end(), '\0');
            return r;
        });
        return;
    }
    listenerPending_.store(false, std::memory_order_relaxed);
    bump();
    kick(false);   // the web server restarts with the new listener password (a failed hash leaves the configuration as it stood)
}

void ServerHost::poll() {
    pollListener();
    if (!hashing_.valid()) { return; }
    if (hashing_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { return; }
    Hashed h = hashing_.get();
    bool moved = false;
    std::optional<std::string> next;
    {
        std::lock_guard<std::mutex> lk(m_);
        // An older answer than the newest request about the password is dropped: the request that replaced it decided otherwise.
        if (h.ok && h.generation == passwordGeneration_ && cfg_.web.passwordRecord != h.record) {
            cfg_.web.passwordRecord = h.record;
            moved = true;
        }
        next = std::move(waitingPlain_);
        waitingPlain_.reset();
    }
    if (next.has_value()) {
        startHash(std::move(*next), passwordGeneration_);
    } else {
        passwordPending_.store(false, std::memory_order_relaxed);
    }
    (void)moved;
    bump();  // the pending flag moved (and the record, when it did)
    // A NEW PASSWORD: the web server restarts with it, which also ends every session that was signed in under the old one (WebServer::start
    // revokes them all). Off the pass: the worker does it. The worker held the web server's restart back while the hash ran (reconcileWeb), so
    // this is the wake it was waiting for - whether the hash produced a record or failed (the configuration is then acted on as it stands).
    if (!next.has_value()) { kick(false); }
}

void ServerHost::load(const cascade::core::AppConfig& c) {
    {
        std::lock_guard<std::mutex> lk(m_);
        cfg_.web.enabled = c.webEnabled;
        cfg_.web.bindAddress = c.webBindAddress;
        cfg_.web.port = c.webPort;
        cfg_.web.username = c.webUsername;
        cfg_.web.passwordRecord = c.webPasswordRecord;
        cfg_.web.tlsEnabled = c.webTlsEnabled;
        cfg_.web.tlsCertThumbprint = c.webTlsCertThumbprint;
        cfg_.web.listenersEnabled = c.webListenersEnabled;
        cfg_.web.listenerPasswordRecord = c.webListenerPasswordRecord;
        cfg_.web.maxListeners = c.webMaxListeners;
        cfg_.web.listenerIdleSeconds = c.webListenerIdleSeconds;
        cfg_.web.listenerSessionSeconds = c.webListenerSessionSeconds;
        cfg_.web.listenersMayTune = c.webListenersMayTune;
        cfg_.web.chatEnabled = c.webChatEnabled;
        cfg_.cat.enabled = c.catEnabled;
        cfg_.cat.bindAll = c.catBindAll;
        cfg_.cat.port = c.catPort;
        cfg_.cat.allow = c.catAllow;
        cfg_.tci.enabled = c.tciEnabled;
        cfg_.tci.bindAll = c.tciBindAll;
        cfg_.tci.port = c.tciPort;
        cfg_.tci.allow = c.tciAllow;
        cfg_.udp.enabled = c.udpAudioEnabled;
        cfg_.udp.host = c.udpAudioHost;
        cfg_.udp.port = c.udpAudioPort;
        cfg_.udp.radio = c.udpAudioRadio;
        cfg_.udp.packetFrames = c.udpAudioPacketFrames;
    }
    bump();
    // The restore starts what the file switched on (a refusal - a port held, an off-machine bind with no password - is reported, not
    // fatal), and stops a listener the file does not. Nothing to wake a worker for when both are off and nothing runs.
    if (c.webEnabled || c.catEnabled || c.tciEnabled || c.udpAudioEnabled || webServer_.running() || catServer_.running() || tciServer_.running() ||
        udpSender_.running()) {
        kick(false);
    }
}

void ServerHost::store(cascade::core::AppConfig& c) const {
    std::lock_guard<std::mutex> lk(m_);
    c.webEnabled = cfg_.web.enabled;
    c.webBindAddress = cfg_.web.bindAddress;
    c.webPort = cfg_.web.port;
    c.webUsername = cfg_.web.username;
    c.webPasswordRecord = cfg_.web.passwordRecord;
    c.webTlsEnabled = cfg_.web.tlsEnabled;
    c.webTlsCertThumbprint = cfg_.web.tlsCertThumbprint;
    c.webListenersEnabled = cfg_.web.listenersEnabled;
    c.webListenerPasswordRecord = cfg_.web.listenerPasswordRecord;
    c.webMaxListeners = cfg_.web.maxListeners;
    c.webListenerIdleSeconds = cfg_.web.listenerIdleSeconds;
    c.webListenerSessionSeconds = cfg_.web.listenerSessionSeconds;
    c.webListenersMayTune = cfg_.web.listenersMayTune;
    c.webChatEnabled = cfg_.web.chatEnabled;
    c.catEnabled = cfg_.cat.enabled;
    c.catBindAll = cfg_.cat.bindAll;
    c.catPort = cfg_.cat.port;
    c.catAllow = cfg_.cat.allow;
    c.tciEnabled = cfg_.tci.enabled;
    c.tciBindAll = cfg_.tci.bindAll;
    c.tciPort = cfg_.tci.port;
    c.tciAllow = cfg_.tci.allow;
    c.udpAudioEnabled = cfg_.udp.enabled;
    c.udpAudioHost = cfg_.udp.host;
    c.udpAudioPort = cfg_.udp.port;
    c.udpAudioRadio = cfg_.udp.radio;
    c.udpAudioPacketFrames = cfg_.udp.packetFrames;
}

ServerConfig ServerHost::config() const {
    std::lock_guard<std::mutex> lk(m_);
    return cfg_;
}

ServerHost::Listener ServerHost::web() const {
    std::lock_guard<std::mutex> lk(m_);
    return web_;
}

ServerHost::Listener ServerHost::cat() const {
    std::lock_guard<std::mutex> lk(m_);
    return cat_;
}

ServerHost::Listener ServerHost::tci() const {
    std::lock_guard<std::mutex> lk(m_);
    return tci_;
}

ServerHost::Listener ServerHost::udp() const {
    std::lock_guard<std::mutex> lk(m_);
    return udp_;
}

void ServerHost::setTci(Listener l) {
    {
        std::lock_guard<std::mutex> lk(m_);
        if (tci_ == l) { return; }
        tci_ = std::move(l);
    }
    bump();
}

void ServerHost::setUdp(Listener l) {
    {
        std::lock_guard<std::mutex> lk(m_);
        if (udp_ == l) { return; }
        udp_ = std::move(l);
    }
    bump();
}

void ServerHost::setWeb(Listener l) {
    {
        std::lock_guard<std::mutex> lk(m_);
        if (web_ == l) { return; }
        web_ = std::move(l);
    }
    bump();
}

void ServerHost::setCat(Listener l) {
    {
        std::lock_guard<std::mutex> lk(m_);
        if (cat_ == l) { return; }
        cat_ = std::move(l);
    }
    bump();
}

// ---- the web server's session (stage 5d) ---------------------------------------------------------------------------------------------

namespace {

// net::WebSession over the C table: every call is the table's own, on the session openInternalSession returned. Shared by the web server's
// worker threads (one session for every browser), which is what the table's any-thread calls are for; the wrapper keeps no state and takes
// no lock.
class TableWebSession final : public cascade::net::WebSession {
public:
    TableWebSession(ApiHost& api, const FoxEngineApi* table, FoxSession* session, std::function<std::vector<std::uint64_t>()> bookmarkIds, std::string label)
        : api_(api), t_(table), s_(session), bookmarkIds_(std::move(bookmarkIds)), label_(std::move(label)) {}
    ~TableWebSession() override {
        if (FoxSession* l = listener_.load(std::memory_order_acquire); l != nullptr) { t_->close_session(l); }
        t_->close_session(s_);
    }

    void heartbeat() override { (void)t_->heartbeat(s_); }

    bool context(bool bookmarkIds, bool scanRange, cascade::net::WebControlContext& out) override {
        if (bookmarkIds && bookmarkIds_) { out.bookmarkIdByRow = bookmarkIds_(); }
        if (scanRange) {
            // The stored range of the newest publish. BUSY is the table saying the seqlock read kept overlapping a publish: asked again, a
            // few times, and then the request is not handed over (a 503 the page retries) rather than started on a range of zeros.
            FoxReceiverState st{};
            st.structSize = sizeof(st);
            bool have = false;
            for (int attempt = 0; attempt < 4 && !have; ++attempt) { have = t_->read_state(s_, &st) == FOXAPI_OK; }
            if (!have) { return false; }
            out.scanStartHz = st.scanStartHz;
            out.scanStopHz = st.scanStopHz;
            out.scanStepHz = st.scanStepHz;
        }
        return true;
    }

    int submit(const std::vector<cascade::core::cmd::QueuedCommand>& commands) override { return submitOn(s_, commands); }

    const char* changeRefusal(bool listener) override {
        // A listener is never the transmit operator: the answer for it is the one for an outside program with no consent at all.
        return api_.outsideRefusal(listener ? nullptr : s_);
    }

    // The listeners' own session (lane E20B), opened at the first listener's change: its profile is the tuning a listener may do, and the engine never takes
    // it for the transmit operator's. Any thread (one lock, taken only to open it).
    int submitListener(const std::vector<cascade::core::cmd::QueuedCommand>& commands) override {
        FoxSession* l = listener_.load(std::memory_order_acquire);
        if (l == nullptr) {
            std::lock_guard<std::mutex> lk(listenerOpen_);
            l = listener_.load(std::memory_order_acquire);
            if (l == nullptr) {
                std::int32_t status = FOXAPI_OK;
                l = api_.openInternalSession(InternalKind::WebListener, label_ + ":listeners", &status);
                if (l == nullptr) { return 0; }   // (the session limits are reached: nothing is handed over)
                listener_.store(l, std::memory_order_release);
            }
        }
        return submitOn(l, commands);
    }

    int submitOn(FoxSession* on, const std::vector<cascade::core::cmd::QueuedCommand>& commands) {
        if (commands.empty()) { return 0; }
        bool anyLong = false;
        for (const cascade::core::cmd::QueuedCommand& q : commands) { anyLong = anyLong || !q.longText.empty(); }
        std::int32_t taken = 0;
        if (!anyLong) {
            // ONE table submit: atomic, so another browser's batch can never come between this request's commands.
            std::vector<FoxCommand> batch;
            batch.reserve(commands.size());
            for (const cascade::core::cmd::QueuedCommand& q : commands) {
                batch.push_back(q.c);
                batch.back().structSize = sizeof(FoxCommand);
            }
            std::vector<FoxSubmitResult> answers(batch.size());
            for (FoxSubmitResult& a : answers) { a.structSize = sizeof(FoxSubmitResult); }
            taken = t_->submit(on, batch.data(), static_cast<std::uint32_t>(batch.size()), answers.data());
        } else {
            // A command whose text is longer than the slot (a 256-character name) goes by submit_text, one command a call, in order. The
            // batch loses its atomicity against another thread's - which only matters for a request that is not meant to be split, and a
            // 256-character field is not that.
            for (const cascade::core::cmd::QueuedCommand& q : commands) {
                FoxCommand c = q.c;
                c.structSize = sizeof(FoxCommand);
                FoxSubmitResult a{};
                a.structSize = sizeof(FoxSubmitResult);
                const std::int32_t n = q.longText.empty() ? t_->submit(on, &c, 1, &a)
                                                          : t_->submit_text(on, &c, q.longText.data(), static_cast<std::uint32_t>(q.longText.size()), &a);
                if (n > 0) { taken += n; }
            }
        }
        return taken > 0 ? static_cast<int>(taken) : 0;  // (negative: the whole call was refused; no ticket was given)
    }

    int pollResults(std::vector<FoxCommandResult>* into) override {
        int total = 0;
        FoxSession* const sessions[] = {s_, listener_.load(std::memory_order_acquire)};
        for (FoxSession* const from : sessions) {
            if (from == nullptr) { continue; }
            for (;;) {
                FoxCommandResult r[16];
                for (FoxCommandResult& x : r) { x.structSize = sizeof(x); }
                const std::int32_t n = t_->poll_results(from, r, 16);
                if (n <= 0) { break; }
                total += static_cast<int>(n);
                if (into != nullptr) { into->insert(into->end(), r, r + n); }
                if (n < 16) { break; }
            }
        }
        return total;
    }

    // THE WATERFALL'S FRAME (stage 5e): the table's read_spectrum, `io.seq` the cursor, the bins copied straight into the caller's vector
    // (which keeps its room from one long-poll to the next). A frame the buffer cannot hold whole reports its size and is read again at that
    // size; the table's ring is lock-free, so the second read can only find the same frame or a newer one.
    bool readSpectrum(cascade::net::SpectrumSnapshot& io) override {
        std::vector<float>& bins = io.dbBins;
        if (bins.size() < binHint_.load(std::memory_order_relaxed)) { bins.resize(binHint_.load(std::memory_order_relaxed)); }
        for (int attempt = 0; attempt < 4; ++attempt) {
            FoxSpectrumInfo info{};
            info.structSize = sizeof(info);
            const std::int32_t r = t_->read_spectrum(s_, io.seq, &info, bins.data(), static_cast<std::uint32_t>(bins.size()));
            if (r != FOXAPI_OK) { return false; }  // NO_CHANGE: nothing newer than the cursor; BUSY: overtaken for 64 tries, the next poll asks again
            if (info.binCount > bins.size()) {
                bins.resize(info.binCount);
                binHint_.store(info.binCount, std::memory_order_relaxed);
                continue;
            }
            bins.resize(info.copied);
            io.seq = info.seq;
            io.centerHz = info.centreHz;
            io.spanHz = info.spanHz;
            return true;
        }
        return false;
    }

    // THE PAGE'S AUDIO (stage 5e): the table's read_audio. 0 joins live (nothing copied, the cursor set); the frames copied otherwise.
    int readAudio(std::uint64_t* cursor, float* out, std::size_t capFrames, std::uint64_t* dropped) override {
        FoxStreamInfo info{};
        info.structSize = sizeof(info);
        const std::int32_t n = t_->read_audio(s_, cursor, out, static_cast<std::uint32_t>(capFrames), &info);
        if (n >= 0 && dropped != nullptr) { *dropped = info.dropped; }
        return static_cast<int>(n);
    }

private:
    ApiHost& api_;
    const FoxEngineApi* t_;
    FoxSession* s_;
    std::function<std::vector<std::uint64_t>()> bookmarkIds_;
    std::string label_;
    std::mutex listenerOpen_;
    std::atomic<FoxSession*> listener_{nullptr};
    std::atomic<std::uint32_t> binHint_{2048};  // the bins the engine's last frame had: the first read of a poll is the right size
};

}  // namespace

std::unique_ptr<cascade::net::WebSession> openWebSession(ApiHost& api, std::function<std::vector<std::uint64_t>()> bookmarkIds,
                                                         const std::string& label) {
    const FoxEngineApi* table = engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
    if (table == nullptr) { return nullptr; }
    std::int32_t status = FOXAPI_OK;
    FoxSession* s = api.openInternalSession(InternalKind::Web, label, &status);
    if (s == nullptr) { return nullptr; }
    return std::make_unique<TableWebSession>(api, table, s, std::move(bookmarkIds), label);
}

// ---- a CAT connection's session (stage 5c) --------------------------------------------------------------------------------------------

namespace {

// net::CatSession over the C table: every call is the table's own, on the session openInternalSession returned. Used by one connection's
// thread only (the server's contract), so it keeps no state and takes no lock.
class TableCatSession final : public cascade::net::CatSession {
public:
    TableCatSession(ApiHost& api, const FoxEngineApi* table, FoxSession* session) : api_(api), t_(table), s_(session) {}
    ~TableCatSession() override { t_->close_session(s_); }

    const char* changeRefusal() override { return api_.outsideRefusal(s_); }

    bool readState(cascade::net::CatRadio& out) override {
        FoxReceiverState st{};
        st.structSize = sizeof(st);
        // BUSY is the table saying the seqlock read kept overlapping a publish; the caller asks once more (CatServer::serveClient).
        if (t_->read_state(s_, &st) != FOXAPI_OK) { return false; }
        out = cascade::net::catRadioFromRx(st);
        return true;
    }

    int submit(const std::vector<FoxCommand>& commands) override {
        if (commands.empty()) { return 0; }
        std::vector<FoxCommand> batch(commands);
        std::vector<FoxSubmitResult> answers(batch.size());
        for (FoxCommand& c : batch) { c.structSize = sizeof(FoxCommand); }
        for (FoxSubmitResult& a : answers) { a.structSize = sizeof(FoxSubmitResult); }
        const std::int32_t taken = t_->submit(s_, batch.data(), static_cast<std::uint32_t>(batch.size()), answers.data());
        return taken > 0 ? static_cast<int>(taken) : 0;  // (negative: the whole call was refused; no ticket was given)
    }

    int pollResults() override {
        int total = 0;
        for (;;) {
            FoxCommandResult r[16];
            for (FoxCommandResult& x : r) { x.structSize = sizeof(x); }
            const std::int32_t n = t_->poll_results(s_, r, 16);
            if (n <= 0) { break; }
            total += static_cast<int>(n);
            if (n < 16) { break; }
        }
        return total;
    }

private:
    ApiHost& api_;
    const FoxEngineApi* t_;
    FoxSession* s_;
};

}  // namespace

std::unique_ptr<cascade::net::CatSession> openCatSession(ApiHost& api, const std::string& label) {
    const FoxEngineApi* table = engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
    if (table == nullptr) { return nullptr; }
    std::int32_t status = FOXAPI_OK;
    FoxSession* s = api.openInternalSession(InternalKind::Cat, label, &status);
    if (s == nullptr) { return nullptr; }
    return std::make_unique<TableCatSession>(api, table, s);
}

// ---- a TCI connection's session ---------------------------------------------------------------------------------------------------------

namespace {

// net::TciBackend over the C table. Used by one connection's thread only (the server's contract). The radios' ranges (fact.radio.<n>.range) are
// read when a radio is first seen and again every ten seconds - they change only when a radio opens - not on every tick.
class TableTciBackend final : public cascade::net::TciBackend {
public:
    TableTciBackend(ApiHost& api, const FoxEngineApi* table, FoxSession* session) : api_(api), t_(table), s_(session) {}
    ~TableTciBackend() override { t_->close_session(s_); }

    std::vector<int> radios() override {
        std::vector<int> out;
        FoxReceiverState st{};
        for (std::uint32_t n = 1; n <= 8; ++n) {
            st.structSize = sizeof(st);
            const std::int32_t r = t_->read_radio_state(s_, n, &st);
            if (r == FOXAPI_OK || r == FOXAPI_BUSY) { out.push_back(static_cast<int>(n)); }
        }
        return out;
    }

    bool readRadio(int radio, cascade::net::TciRadioView& out) override {
        FoxReceiverState st{};
        st.structSize = sizeof(st);
        std::int32_t r = t_->read_radio_state(s_, static_cast<std::uint32_t>(radio), &st);
        if (r == FOXAPI_BUSY) { r = t_->read_radio_state(s_, static_cast<std::uint32_t>(radio), &st); }   // the seqlock overlapped a publish: once more
        if (r != FOXAPI_OK) { return false; }
        out.running = (st.flags & FOXAPI_RX_RUNNING) != 0u;
        out.centreHz = st.centreHz;
        out.vfoOffsetHz = st.vfoOffsetHz;
        out.tunedHz = st.tunedHz;
        out.sampleRateHz = st.sampleRateHz;
        out.bandwidthHz = st.bandwidthHz;
        out.squelchDb = st.squelchDb;
        out.demod = st.demodMode;
        range(radio, out);
        return true;
    }

    int submit(const std::vector<FoxCommand>& commands) override {
        if (commands.empty()) { return 0; }
        std::vector<FoxCommand> batch(commands);
        std::vector<FoxSubmitResult> answers(batch.size());
        for (FoxCommand& c : batch) { c.structSize = sizeof(FoxCommand); }
        for (FoxSubmitResult& a : answers) { a.structSize = sizeof(FoxSubmitResult); }
        const std::int32_t taken = t_->submit(s_, batch.data(), static_cast<std::uint32_t>(batch.size()), answers.data());
        return taken > 0 ? static_cast<int>(taken) : 0;
    }

    int pollResults() override {
        int total = 0;
        for (;;) {
            FoxCommandResult r[16];
            for (FoxCommandResult& x : r) { x.structSize = sizeof(x); }
            const std::int32_t n = t_->poll_results(s_, r, 16);
            if (n <= 0) { break; }
            total += static_cast<int>(n);
            if (n < 16) { break; }
        }
        return total;
    }

    int readAudio(int radio, std::uint64_t& cursor, float* out, std::size_t capFrames) override {
        return static_cast<int>(api_.readAudioOfRadio(s_, static_cast<std::uint32_t>(radio), &cursor, out, static_cast<std::uint32_t>(capFrames)));
    }

private:
    struct Range {
        std::int64_t readMs = 0;
        double lo = 0.0, hi = 0.0;
    };
    void range(int radio, cascade::net::TciRadioView& out) {
        const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        Range& r = ranges_[radio];
        if (r.readMs == 0 || now - r.readMs > 10000) {
            r.readMs = now;
            r.lo = r.hi = 0.0;
            char buf[96];
            const std::string key = "fact.radio." + std::to_string(radio) + ".range";
            if (t_->get_setting(s_, key.c_str(), buf, sizeof(buf)) > 0) {
                double lo = 0.0, hi = 0.0;
                if (std::sscanf(buf, "%lf,%lf", &lo, &hi) == 2 && hi > lo) {
                    r.lo = lo;
                    r.hi = hi;
                }
            }
        }
        out.limitLoHz = r.lo;
        out.limitHiHz = r.hi;
    }
    ApiHost& api_;
    const FoxEngineApi* t_;
    FoxSession* s_;
    std::map<int, Range> ranges_;
};

// The UDP audio's session: held by the reader the sender holds (one owner, the sender's worker), closed when the reader goes.
struct UdpSession {
    UdpSession(ApiHost& a, const FoxEngineApi* t, FoxSession* s) : api(a), table(t), session(s) {}
    ~UdpSession() { table->close_session(session); }
    ApiHost& api;
    const FoxEngineApi* table;
    FoxSession* session;
};

}  // namespace

std::unique_ptr<cascade::net::TciBackend> openTciBackend(ApiHost& api, const std::string& label) {
    const FoxEngineApi* table = engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
    if (table == nullptr) { return nullptr; }
    std::int32_t status = FOXAPI_OK;
    FoxSession* s = api.openInternalSession(InternalKind::Tci, label, &status);
    if (s == nullptr) { return nullptr; }
    return std::make_unique<TableTciBackend>(api, table, s);
}

cascade::net::UdpAudioSender::Reader openUdpAudioReader(ApiHost& api, int radio, const std::string& label) {
    const FoxEngineApi* table = engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
    if (table == nullptr) { return {}; }
    std::int32_t status = FOXAPI_OK;
    FoxSession* s = api.openInternalSession(InternalKind::Udp, label, &status);
    if (s == nullptr) { return {}; }
    auto session = std::make_shared<UdpSession>(api, table, s);
    return [session, radio](std::uint64_t& cursor, float* out, std::size_t cap) -> int {
        return static_cast<int>(session->api.readAudioOfRadio(session->session, static_cast<std::uint32_t>(radio), &cursor, out,
                                                               static_cast<std::uint32_t>(cap)));
    };
}

}  // namespace cascade::engine
