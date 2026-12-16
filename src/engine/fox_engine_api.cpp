// fox_engine_api.cpp - see fox_engine_api.hpp. The session machinery - sessions,
// grants, logins and tokens, tickets, BUSY, the merge of the safer commands,
// results in ticket order, events - follows the reference engine (third_party/
// foxsdr_api/reference/mock_engine/mock_engine.cpp) rule for rule, and the
// review round each rule answers is named where the reference names it. What
// differs is what is behind it: the real receiver, applied through the one
// control path every client shares (Engine::applyCommand).
//
// NO ALLOCATION PER PASS ON THE STEADY PATH: each session's results and
// events live in fixed rings sized at open (FOXAPI_MAX_PENDING +
// kSaferKinds results - FOXAPI_SAFETY_RESERVE and the application's two, below - 256 events), the queue is two vectors that
// swap, and the pass's scratch (outbox, live sessions) is reserved once.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/fox_engine_api.hpp"
#include "engine/wire_b_sources.hpp"   // wire-b

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "core/app_commands.hpp"
#include "core/tx_key_rules.hpp"
#include "core/diag_log.hpp"
#include "core/receiver_snapshot.hpp"
#include "core/seqlock_box.hpp"
#include "core/utf8_text.hpp"
#include "core/decoder_wrap.hpp"
#include "core/list_text.hpp"
#include "engine/engine.hpp"
#include "engine/wire_a.hpp"   // wire-a
#include "engine/plugin_ui_port.hpp"
#include "dsp/tone_squelch.hpp"
#include "engine/radio_scope.hpp"
#include "core/receiver_tables.hpp"
#include "net/status_compose.hpp"
#include "net/web_audio.hpp"
#include "net/web_auth.hpp"
#include "source/tx_sink.hpp"
#include "core/tune_control.hpp"

// The C handles are opaque to callers; inside the engine they are these.
struct FoxEngine {};
struct FoxSession {};

namespace cascade::engine {

namespace {

using SteadyClock = std::chrono::steady_clock;

std::int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now().time_since_epoch()).count();
}

std::int64_t unixMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

template <std::size_t N>
void copyText(char (&dst)[N], const char* src) {
    cascade::core::formatUtf8(dst, N, "%s", src != nullptr ? src : "");
}

// Rule 4: the other side's structSize is read or written, never compared
// with our own sizeof; `minSize` has been checked by the caller.
template <class T>
int32_t copyOut(const T& src, T* dst, std::size_t minSize) {
    const std::size_t want = dst->structSize;
    const std::size_t n = std::min(want, sizeof(T));
    (void)minSize;
    std::memcpy(dst, &src, n);
    dst->structSize = static_cast<uint32_t>(n);
    return FOXAPI_OK;
}

template <class T>
T copyInAt(const T* base, std::size_t stride, std::size_t i) {
    T v{};
    const auto* p = reinterpret_cast<const unsigned char*>(base) + stride * i;
    std::memcpy(&v, p, std::min(stride, sizeof(T)));
    v.structSize = sizeof(T);
    return v;
}

template <class T>
void copyOutAt(const T& src, T* base, std::size_t stride, std::size_t i) {
    auto* p = reinterpret_cast<unsigned char*>(base) + stride * i;
    const std::size_t n = std::min(stride, sizeof(T));
    std::memcpy(p, &src, n);
    const uint32_t filled = static_cast<uint32_t>(n);
    std::memcpy(p, &filled, sizeof(filled));  // structSize: the bytes filled
}

// ---------------------------------------------------------------------------
// Options
// ---------------------------------------------------------------------------

struct Options {
    int pttHoldMs = FOXAPI_PTT_HOLD_MS;
    int latchTimeoutMs = FOXAPI_LATCH_TIMEOUT_MS;
    int keepaliveMs = FOXAPI_KEEPALIVE_MS;
    int remoteKeepaliveMs = FOXAPI_REMOTE_KEEPALIVE_MS;
    std::string token;  // a configured token; empty = only login() tokens
    std::string user;   // login() credential; both empty = login refused
    std::string password;
    int maxSessions = 64;
    int maxRemoteSessions = 16;
    int loginLockoutMs = 60000;
    std::int64_t tokenTtlMs = std::int64_t{12} * 3600 * 1000;
    bool testHooks = false;
    // The web server and the CAT listener (stage 5b): an engine created with testHooks=1 hosts NO listener - it binds no socket, so a
    // test of the table that configures them (SERVER_CONFIG, a restored config) sees the configuration and the published status and
    // opens nothing on the machine - unless it asks (servers=1).
    bool servers = false;
    bool running = true;  // create(): start the receiver (the reference engine's default)
    // read_audio: how long the pass keeps feeding the audio ring after a reader last asked (stage 5a). Nothing reads the audio of an
    // engine nobody listens to, so the pass copies none of it. A test may SHORTEN it.
    int audioDemandMs = 5000;
};

Options parseOptions(const std::string& all) {
    Options o;
    std::size_t pos = 0;
    while (pos <= all.size()) {
        std::size_t end = all.find(';', pos);
        if (end == std::string::npos) { end = all.size(); }
        const std::string kv = all.substr(pos, end - pos);
        const std::size_t eq = kv.find('=');
        if (eq != std::string::npos) {
            const std::string k = kv.substr(0, eq);
            const std::string v = kv.substr(eq + 1);
            const double d = std::atof(v.c_str());
            // A test may SHORTEN a safety timer. Nothing may lengthen one.
            if (k == "pttHoldMs") {
                o.pttHoldMs = std::clamp(static_cast<int>(d), 10, FOXAPI_PTT_HOLD_MS);
            } else if (k == "latchTimeoutMs") {
                o.latchTimeoutMs = std::clamp(static_cast<int>(d), 10, FOXAPI_LATCH_TIMEOUT_MS);
            } else if (k == "keepaliveMs") {
                o.keepaliveMs = std::clamp(static_cast<int>(d), 10, FOXAPI_KEEPALIVE_MS);
            } else if (k == "remoteKeepaliveMs") {
                o.remoteKeepaliveMs = std::clamp(static_cast<int>(d), 10, FOXAPI_REMOTE_KEEPALIVE_MS);
            } else if (k == "token") {
                o.token = v;
            } else if (k == "user") {
                o.user = v;
            } else if (k == "password") {
                o.password = v;
            } else if (k == "maxSessions") {
                o.maxSessions = std::clamp(static_cast<int>(d), 1, 1024);
            } else if (k == "maxRemoteSessions") {
                o.maxRemoteSessions = std::clamp(static_cast<int>(d), 1, 1024);
            } else if (k == "loginLockoutMs") {
                o.loginLockoutMs = std::clamp(static_cast<int>(d), 10, 60000);
            } else if (k == "tokenTtlMs") {
                o.tokenTtlMs = std::clamp(static_cast<std::int64_t>(d), std::int64_t{10},
                                          std::int64_t{12} * 3600 * 1000);
            } else if (k == "testHooks") {
                o.testHooks = d != 0.0;
            } else if (k == "servers") {
                o.servers = d != 0.0;
            } else if (k == "running") {
                o.running = d != 0.0;
            } else if (k == "audioDemandMs") {
                o.audioDemandMs = std::clamp(static_cast<int>(d), 10, 5000);
            }
        }
        pos = end + 1;
    }
    return o;
}

constexpr std::size_t kMaxPendingPerSession = FOXAPI_MAX_PENDING;
// The never-BUSY class: the API's five kinds (FOXAPI_SAFETY_RESERVE: TX_PTT 0, TX_LATCH 0, RUN 0, TX_CLOSE, TX_REMOTE_ARM 0) and the application's two (stub campaign B13, the
// review's concern 3): TX_PLUGIN_ARM 0 (OFF - a flooded session must never lose the key-up of a plugin's window) and TX_PLUGIN_ARM -1 (the page is live - it must never be starved
// of the refresh that is its lease). ARM 1 (5 / 15 / 60: opening the window) stays an ordinary command. The results ring is sized by the whole count, so a session that is
// at the 256-pending cap still has a place for one unread result of each kind.
constexpr int kApiSaferKinds = static_cast<int>(FOXAPI_SAFETY_RESERVE);
constexpr int kAppSaferKinds = 2;
constexpr int kSaferKinds = kApiSaferKinds + kAppSaferKinds;
constexpr int kSaferArmOff = kApiSaferKinds;        // TX_PLUGIN_ARM 0
constexpr int kSaferArmLive = kApiSaferKinds + 1;   // TX_PLUGIN_ARM -1
static_assert(kSaferKinds == 7, "one outstanding safer command per kind is the whole reserve (the API's five and the application's two)");
constexpr int kLocalReservedPlaces = 4;
constexpr std::size_t kMaxEventsPerSession = 256;
constexpr int kLoginFailuresBeforeLockout = 5;
constexpr std::uint32_t kMaxSpectrumBins = 16384;

// A FIXED RING: a bounded FIFO allocated once, so a pass never allocates for
// a result or an event (the reference engine's std::deque did, per push).
template <class T>
class FixedRing {
public:
    explicit FixedRing(std::size_t cap) : buf_(cap) {}
    bool full() const { return count_ == buf_.size(); }
    bool empty() const { return count_ == 0; }
    std::size_t size() const { return count_; }
    void push_back(const T& v) {
        buf_[(head_ + count_) % buf_.size()] = v;
        ++count_;
    }
    T& front() { return buf_[head_]; }
    void pop_front() {
        head_ = (head_ + 1) % buf_.size();
        --count_;
    }
    T& at(std::size_t i) { return buf_[(head_ + i) % buf_.size()]; }
    void release() {
        std::vector<T>().swap(buf_);
        head_ = count_ = 0;
    }

private:
    std::vector<T> buf_;
    std::size_t head_ = 0;
    std::size_t count_ = 0;
};

// ---------------------------------------------------------------------------
// The spectrum stream: a ring of slots written by the pumping thread (never
// the DSP thread: it copies the pipeline's newest frame once a pass), read
// lock-free by any interface - a reader overtaken mid-copy notices and
// retries, and the writer never waits for anyone. (The reference engine's
// SpectrumRing.)
// ---------------------------------------------------------------------------

class SpectrumRing {
public:
    static constexpr int kSlots = 4;

    SpectrumRing() {
        for (auto& s : slots_) {
            s.data = std::make_unique<std::atomic<float>[]>(kMaxSpectrumBins);
        }
    }

    // The ring shows nothing until the next publish (a radio's slot was emptied): the sequence is NOT reset - it only ever grows - but a read answers NO_CHANGE
    // until a frame newer than the retirement is published.
    void retire() { retiredAt_.store(latest_.load(std::memory_order_acquire), std::memory_order_release); }

    void publish(const float* bins, std::size_t count, double centreHz, double spanHz, std::int64_t ums) {
        const uint64_t seq = ++lastSeq_;
        Slot& s = slots_[seq % kSlots];
        s.seq.store(0, std::memory_order_relaxed);  // "being written"
        std::atomic_thread_fence(std::memory_order_release);
        // More bins than a slot holds (never, at the engine's FFT size): the
        // MAXIMUM of each group, as a reduced read gives.
        const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(count, kMaxSpectrumBins));
        if (count <= kMaxSpectrumBins) {
            for (std::uint32_t i = 0; i < n; ++i) { s.data[i].store(bins[i], std::memory_order_relaxed); }
        } else {
            for (std::uint32_t i = 0; i < n; ++i) {
                const std::size_t a = static_cast<std::size_t>(std::uint64_t(i) * count / n);
                std::size_t b = static_cast<std::size_t>(std::uint64_t(i + 1) * count / n);
                b = std::max(b, a + 1);
                float m = -1e30f;
                for (std::size_t k = a; k < b; ++k) { m = std::max(m, bins[k]); }
                s.data[i].store(m, std::memory_order_relaxed);
            }
        }
        s.bins.store(n, std::memory_order_relaxed);
        s.centreHz.store(centreHz, std::memory_order_relaxed);
        s.spanHz.store(spanHz, std::memory_order_relaxed);
        s.unixMs.store(ums, std::memory_order_relaxed);
        s.seq.store(seq, std::memory_order_release);
        latest_.store(seq, std::memory_order_release);
    }

    int32_t read(uint64_t since, FoxSpectrumInfo& info, float* out, uint32_t cap) const {
        for (int attempt = 0; attempt < 64; ++attempt) {
            const uint64_t seq = latest_.load(std::memory_order_acquire);
            if (seq == 0 || seq <= since || seq <= retiredAt_.load(std::memory_order_acquire)) { return FOXAPI_NO_CHANGE; }
            const Slot& s = slots_[seq % kSlots];
            if (s.seq.load(std::memory_order_acquire) != seq) { continue; }
            const uint32_t n = s.bins.load(std::memory_order_relaxed);
            info.binCount = n;
            info.seq = seq;
            info.centreHz = s.centreHz.load(std::memory_order_relaxed);
            info.spanHz = s.spanHz.load(std::memory_order_relaxed);
            info.unixMs = s.unixMs.load(std::memory_order_relaxed);
            info.flags = 0;
            const uint32_t outN = (out == nullptr) ? 0u : std::min(cap, n);
            if (outN == n) {
                for (uint32_t i = 0; i < n; ++i) { out[i] = s.data[i].load(std::memory_order_relaxed); }
            } else if (outN > 0) {
                // Fewer bins than the engine has: the MAXIMUM of each group,
                // so a narrow carrier survives the reduction.
                for (uint32_t i = 0; i < outN; ++i) {
                    const uint32_t a = static_cast<uint32_t>(uint64_t(i) * n / outN);
                    uint32_t b = static_cast<uint32_t>(uint64_t(i + 1) * n / outN);
                    b = std::max(b, a + 1);
                    float m = -1e30f;
                    for (uint32_t k = a; k < b; ++k) { m = std::max(m, s.data[k].load(std::memory_order_relaxed)); }
                    out[i] = m;
                }
            }
            info.copied = outN;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (s.seq.load(std::memory_order_relaxed) == seq) { return FOXAPI_OK; }
        }
        return FOXAPI_BUSY;
    }

private:
    struct Slot {
        std::atomic<uint64_t> seq{0};
        std::atomic<uint32_t> bins{0};
        std::atomic<double> centreHz{0.0};
        std::atomic<double> spanHz{0.0};
        std::atomic<std::int64_t> unixMs{0};
        std::unique_ptr<std::atomic<float>[]> data;
    };
    std::array<Slot, kSlots> slots_;
    std::atomic<uint64_t> retiredAt_{0};
    std::atomic<uint64_t> latest_{0};
    uint64_t lastSeq_ = 0;  // writer only
};

// THE TEST TRANSMITTER ("test:tx:dummy", an engine created with testHooks=1
// only): a dummy load that takes every block and radiates nothing - the
// reference engine's "mock:tx:dummy", so the key rules can be held to their
// tests with the real core::Transmitter and its TX thread in the loop.
class DummyLoad final : public cascade::source::IqSink {
public:
    bool start() override {
        running_ = true;
        return true;
    }
    void stop() override { running_ = false; }
    bool running() const override { return running_.load(); }
    double sampleRateHz() const override { return 2.5e6; }
    bool setSampleRateHz(double) override { return true; }
    double centerFrequencyHz() const override { return hz_.load(); }
    bool setCenterFrequencyHz(double hz) override {
        hz_.store(hz);
        return true;
    }
    bool frequencyRangeHz(double& lo, double& hi) const override {
        lo = 70.0e6;
        hi = 6.0e9;
        return true;
    }
    bool sampleRateRangeHz(double& lo, double& hi) const override {
        lo = 2.083e6;
        hi = 61.44e6;
        return true;
    }
    bool gainRangeDb(double& lo, double& hi) const override {
        lo = -89.75;
        hi = 0.0;
        return true;
    }
    double gainDb() const override { return gain_.load(); }
    bool setGainDb(double db) override {
        gain_.store(std::clamp(db, -89.75, 0.0));
        return true;
    }
    std::size_t write(const std::complex<float>*, std::size_t n) override { return running_.load() ? n : 0; }
    bool faulted() const override { return false; }
    const char* name() const override { return "Test transmitter (dummy load, no RF)"; }
    const char* lastError() const override { return ""; }

private:
    std::atomic<bool> running_{false};
    std::atomic<double> hz_{145.5e6};
    std::atomic<double> gain_{-89.75};
};

std::unique_ptr<cascade::source::IqSink> makeDummyLoad() { return std::make_unique<DummyLoad>(); }

// The group bits of FOXAPI_EVENT_STATE's value[0] (the reference engine's).
enum Group : uint32_t {
    kTune = 1u << 0,
    kMode = 1u << 1,
    kDevice = 1u << 2,
    kAudio = 1u << 3,
    kDisplay = 1u << 4,
    kTx = 1u << 5,
    kList = 1u << 6,
};

// ---------------------------------------------------------------------------
// The closed op profiles of the engine-internal sessions (stage 5a)
// ---------------------------------------------------------------------------

// WEB: EXACTLY the closure of net::controlRequestToCommands (net/control_ops.cpp) - every op a ControlRequest can turn into, and no
// other. That is the browser page's whole power today: the receiver, the display, the audio DSP, the source, the recorder, the
// bookmarks, the scanner, the plugin grants and presets, the PTT, the plugin store (three ADMIN ops: the page has buttons for them) and
// six of the application's own ops (the display's ends, the noise-reduction strength, the notch's frequency and Q, the scanner's
// range). tests/test_engine_api_05a.cpp derives the closure from controlRequestToCommands and compares it with this list both ways.
constexpr std::uint32_t kWebProfile[] = {
    FOXAPI_OP_RUN,           FOXAPI_OP_SET_CENTRE,      FOXAPI_OP_SET_MODE,       FOXAPI_OP_SET_BANDWIDTH,
    FOXAPI_OP_SET_VFO_OFFSET, FOXAPI_OP_SET_SQUELCH,    FOXAPI_OP_SET_VOLUME,     FOXAPI_OP_SET_DISPLAY_RANGE,
    FOXAPI_OP_SET_DEEMPHASIS, FOXAPI_OP_SET_STEREO,     FOXAPI_OP_SET_NR,         FOXAPI_OP_SET_NOTCH,
    FOXAPI_OP_SET_AUTO_NOTCH, FOXAPI_OP_SCAN_DEVICES,   FOXAPI_OP_SELECT_SOURCE,  FOXAPI_OP_SET_ANTENNA,
    FOXAPI_OP_SET_SAMPLE_RATE, FOXAPI_OP_SET_GAIN,      FOXAPI_OP_SET_DEVICE_AGC, FOXAPI_OP_RECORD_IQ,
    FOXAPI_OP_RECORD_AUDIO,  FOXAPI_OP_BOOKMARK_ADD,    FOXAPI_OP_BOOKMARK_TUNE,  FOXAPI_OP_BOOKMARK_REMOVE,
    FOXAPI_OP_PLUGIN_GRANT,  FOXAPI_OP_PLUGIN_PRESET,   FOXAPI_OP_SCANNER_RUN,    FOXAPI_OP_SCANNER_SKIP,
    FOXAPI_OP_TX_PTT,        FOXAPI_OP_SET_MUTED,
    // the plugin store: ADMIN ops the page's "Get plugins", Install and Remove buttons send (the profile, not a grant, allows them)
    FOXAPI_OP_STORE_FETCH,   FOXAPI_OP_STORE_INSTALL,   FOXAPI_OP_STORE_REMOVE,
    // the application's own ops the page's sliders send (every other REMOTE session is refused all of them)
    FOXAPP_OP_SET_DISPLAY_MIN, FOXAPP_OP_SET_DISPLAY_MAX, FOXAPP_OP_SET_NR_STRENGTH, FOXAPP_OP_SET_NOTCH_FREQUENCY,
    FOXAPP_OP_SET_NOTCH_Q,   FOXAPP_OP_SCANNER_RANGE,
};

// CAT: what rigctld's F and M can send - the centre, the offset inside the band, the mode and its passband. NEVER the transmitter
// (the app's CAT answers "T 1" with RPRT -11, and keeps doing so), never the store, never a setting.
constexpr std::uint32_t kCatProfile[] = {
    FOXAPI_OP_SET_CENTRE,
    FOXAPI_OP_SET_VFO_OFFSET,
    FOXAPI_OP_SET_MODE,
    FOXAPI_OP_SET_BANDWIDTH,
};

// TCI: what the specification's bidirectional commands that FoxSDR speaks turn into - start and stop, the centre, the offset, the mode, the
// passband and the squelch of a radio - and NEVER the transmitter, the store, a setting or a path. The audio is read through the grant, not an op.
constexpr std::uint32_t kTciProfile[] = {
    FOXAPI_OP_RUN,           FOXAPI_OP_SET_CENTRE, FOXAPI_OP_SET_VFO_OFFSET, FOXAPI_OP_SET_MODE,
    FOXAPI_OP_SET_BANDWIDTH, FOXAPI_OP_SET_SQUELCH,
};

// THE WEB PAGE'S LISTENERS (lane E20B): the five ops a listener's tuning fields turn into (net::listenerMayTune), on a session of their own so that the engine
// can tell a listener from the owner when transmit is open.
constexpr std::uint32_t kWebListenerProfile[] = {
    FOXAPI_OP_SET_CENTRE, FOXAPI_OP_SET_VFO_OFFSET, FOXAPI_OP_SET_MODE, FOXAPI_OP_SET_BANDWIDTH, FOXAPI_OP_BOOKMARK_TUNE,
};

constexpr std::uint64_t kWebListenerProfileGrants = FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS;
constexpr std::uint64_t kWebProfileGrants = FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS | FOXAPI_GRANT_TRANSMIT | FOXAPI_GRANT_AUDIO;
constexpr std::uint64_t kCatProfileGrants = FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS;
constexpr std::uint64_t kTciProfileGrants = FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS | FOXAPI_GRANT_AUDIO;
constexpr std::uint64_t kUdpProfileGrants = FOXAPI_GRANT_AUDIO;

}  // namespace

std::span<const std::uint32_t> internalProfileOps(InternalKind kind) {
    switch (kind) {
        case InternalKind::Web: return std::span<const std::uint32_t>(kWebProfile);
        case InternalKind::Cat: return std::span<const std::uint32_t>(kCatProfile);
        case InternalKind::Tci: return std::span<const std::uint32_t>(kTciProfile);
        case InternalKind::WebListener: return std::span<const std::uint32_t>(kWebListenerProfile);
        case InternalKind::Udp: break;   // no op at all
        case InternalKind::None: break;
    }
    return {};
}

std::uint64_t internalProfileGrants(InternalKind kind) {
    switch (kind) {
        case InternalKind::Web: return kWebProfileGrants;
        case InternalKind::Cat: return kCatProfileGrants;
        case InternalKind::Tci: return kTciProfileGrants;
        case InternalKind::Udp: return kUdpProfileGrants;
        case InternalKind::WebListener: return kWebListenerProfileGrants;
        case InternalKind::None: break;
    }
    return 0;
}

const char* internalKindName(InternalKind kind) {
    switch (kind) {
        case InternalKind::Web: return "web";
        case InternalKind::Cat: return "cat";
        case InternalKind::Tci: return "tci";
        case InternalKind::Udp: return "udp";
        case InternalKind::WebListener: return "weblistener";
        case InternalKind::None: break;
    }
    return "";
}

namespace {

bool profileHas(InternalKind kind, std::uint32_t op) {
    for (const std::uint32_t o : internalProfileOps(kind)) {
        if (o == op) { return true; }
    }
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// Sessions
// ---------------------------------------------------------------------------

struct ApiSession : FoxSession {
    ApiSession() : results(kMaxPendingPerSession + kSaferKinds), events(kMaxEventsPerSession) {}

    uint64_t id = 0;
    uint32_t flags = 0;
    uint64_t grants = 0;
    std::string clientName;
    ApiHostImpl* host = nullptr;
    std::atomic<std::int64_t> lastBeatMs{0};
    std::string token;
    // WHO this session acts for: "local" for every LOCAL session, and
    // "token:<token>" for a remote one. Latch marks belong to the principal.
    std::string principal;
    std::atomic<bool> detached{false};
    // Stage 5a: an engine-internal session (ApiHost::openInternalSession) is bound to a closed op profile and submits to the
    // internal tier (ApiHostImpl::applyTail). None for every session a client opened through the table.
    InternalKind internal = InternalKind::None;

    std::mutex m;  // guards everything below, down to `safer`
    FixedRing<FoxCommandResult> results;
    FixedRing<FoxEvent> events;
    uint64_t eventMask = 0;
    uint64_t eventSeq = 0;
    uint64_t eventsDropped = 0;
    std::size_t pending = 0;
    uint64_t lastTicket = 0;
    struct SaferSlot {
        uint64_t ticket = 0;
        int copies = 0;
        bool inResults = false;
        bool read = false;
    };
    std::array<SaferSlot, kSaferKinds> safer{};

    std::atomic<bool> releaseFirst{false};

    // THIS SESSION'S FOCUSED RADIO (multi-radio stage 3; FOXAPI_OP_RADIO_FOCUS): the radio, from 1, that its commands naming no radio, its read_state, its
    // read_spectrum and its single-radio lists mean. R1 until it says otherwise. Per SESSION, never the engine's: the web remote or CAT cannot be redirected
    // by a click in the window, and a web user cannot retune the radio the desktop user just selected. focusBump counts the changes: every seq group of the
    // session's read_state carries it, so a change moves them all (engine/radio_scope.hpp, bumpSeqs).
    std::atomic<std::uint32_t> focus{1u};
    std::atomic<std::uint64_t> focusBump{0};
};

struct Pending {
    FoxCommand cmd;
    uint64_t ticket;
    uint64_t sessionId;
    uint32_t sessionFlags;
    int32_t refused;
    int saferKind = -1;
    bool merged = false;
    std::uint64_t sourceGen = 0;  // Engine::sourceGen_ when submitted (device-scoped ops)
    std::string principal;        // ApiSession::principal of the sender ("local" needs no allocation)
    std::string longText;         // submit_text's text (API 0.3); empty for every other command
    InternalKind internal = InternalKind::None;  // the sender's internal kind (stage 5a): which tier, and whose profile a refusal names
    std::uint32_t radio = 1u;  // the radio the command is for (a radio-scoped op that passed validate): from 1, or FOXAPI_TARGET_ALL_RADIOS for RUN
    std::uint64_t grants = 0;  // the sender's grants at the submit: whether a REMOTE sender may be the transmit operator (lane E20B)
};

// ---------------------------------------------------------------------------
// The host
// ---------------------------------------------------------------------------

class ApiHostImpl : public FoxEngine {
public:
    ApiHostImpl(Engine& engine, const std::string& options)
        : engine_(engine), opt_(parseOptions(options)), rules_(timersFrom(opt_)), sessionsView_(*this) {
        outbox_.reserve(1024);
        live_.reserve(64);
        queue_.reserve(256);
        work_.reserve(256);
        tailQueue_.reserve(256);
        tailWork_.reserve(256);
        audioScratch_.resize(kAudioTapFrames);
        if (opt_.testHooks) { engine_.txSinkForTest_ = &makeDummyLoad; }
    }

    ~ApiHostImpl() = default;

    Engine& engine() { return engine_; }
    const Options& options() const { return opt_; }
    Engine* owned = nullptr;  // create(): the Engine this handle owns (destroy deletes it)

    // ---- sessions ----------------------------------------------------------

    int32_t openSession(const FoxSessionParams* p, FoxSession** out) {
        if (p == nullptr || out == nullptr || p->structSize < FOXAPI_MIN_SESSION_PARAMS) {
            return FOXAPI_BAD_ARGUMENT;
        }
        const bool remote = (p->flags & FOXAPI_SESSION_REMOTE) != 0u;
        const bool local = (p->flags & FOXAPI_SESSION_LOCAL) != 0u;
        if (remote == local) { return FOXAPI_BAD_ARGUMENT; }
        // THE FRAME FLAG IS A LOCAL INTERFACE'S (API 0.3 9.14): its heartbeat is also the kick of the free-running pass. A transport has no
        // frames, and a client that could wake the pass at will is a flood the gap and the floor would have to bound.
        if (remote && (p->flags & FOXAPI_SESSION_FRAME) != 0u) { return FOXAPI_BAD_ARGUMENT; }
        uint64_t grants = p->grants | FOXAPI_GRANT_VIEW;
        std::string token;
        if (remote) {
            if (p->token == nullptr || !tokenValid(p->token)) { return FOXAPI_UNAUTHENTICATED; }
            token = p->token;
            grants &= ~FOXAPI_GRANT_ADMIN;  // administration is a local act
        }
        if (const int delay = openDelayMs_.load(std::memory_order_relaxed); delay > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        }
        auto s = std::make_shared<ApiSession>();
        s->flags = p->flags;
        s->grants = grants;
        s->clientName = p->clientName ? p->clientName : "";
        s->host = this;
        s->token = token;
        s->principal = remote ? "token:" + token : std::string("local");
        if (!remote) { s->releaseFirst.store(localMarked_.load(std::memory_order_relaxed)); }
        s->lastBeatMs.store(steadyMs());
        {
            std::lock_guard<std::mutex> lk(sessionsMutex_);
            if (const int32_t st = admitLocked(s, remote); st != FOXAPI_OK) { return st; }
        }
        if (remote && !tokenValid(token.c_str())) {
            std::lock_guard<std::mutex> lk(sessionsMutex_);
            sessions_.erase(s->id);
            return FOXAPI_UNAUTHENTICATED;
        }
        *out = s.get();
        return FOXAPI_OK;
    }

    // The session limits (under sessionsMutex_): 64 in all, 16 REMOTE, four places kept for LOCAL ones. An engine-internal session is
    // REMOTE and counts like any other (TRANSPORTS 2.6). Gives the session its id and files it.
    int32_t admitLocked(const std::shared_ptr<ApiSession>& s, bool remote) {
        const int open = static_cast<int>(sessions_.size());
        if (open >= opt_.maxSessions) { return FOXAPI_LIMIT; }
        if (remote) {
            if (open >= opt_.maxSessions - kLocalReservedPlaces) { return FOXAPI_LIMIT; }
            int remotes = 0;
            for (const auto& kv : sessions_) {
                remotes += ((kv.second->flags & FOXAPI_SESSION_REMOTE) != 0u && !kv.second->detached.load()) ? 1 : 0;
            }
            if (remotes >= opt_.maxRemoteSessions) { return FOXAPI_LIMIT; }
        }
        s->id = ++nextSessionId_;
        sessions_[s->id] = s;
        return FOXAPI_OK;
    }

    // STAGE 5a, ApiHost::openInternalSession: a session the engine's own server holds. No token (nothing outside opened it), the REMOTE
    // flag, the profile's grants, and the profile itself - an allow-list the session can never widen. Its principal is "web" for the
    // browser page and "cat:<id>" for one rigctld connection.
    FoxSession* openInternal(InternalKind kind, const std::string& label, int32_t* status) {
        const auto fail = [&](int32_t st) -> FoxSession* {
            if (status != nullptr) { *status = st; }
            return nullptr;
        };
        if (kind != InternalKind::Web && kind != InternalKind::Cat && kind != InternalKind::Tci && kind != InternalKind::Udp && kind != InternalKind::WebListener) {
            return fail(FOXAPI_BAD_ARGUMENT);
        }
        auto s = std::make_shared<ApiSession>();
        s->flags = FOXAPI_SESSION_REMOTE;
        s->grants = internalProfileGrants(kind) | FOXAPI_GRANT_VIEW;
        s->clientName = label;
        s->host = this;
        s->internal = kind;
        s->lastBeatMs.store(steadyMs());
        {
            std::lock_guard<std::mutex> lk(sessionsMutex_);
            if (const int32_t st = admitLocked(s, true); st != FOXAPI_OK) { return fail(st); }
            s->principal = kind == InternalKind::Web ? std::string("web") : std::string(internalKindName(kind)) + ":" + std::to_string(s->id);
        }
        if (status != nullptr) { *status = FOXAPI_OK; }
        return s.get();
    }

    // ---- local extensions (shell retirement R4, API 0.3 9.15) ----------------------------------------------------------------

    // get_local_extension. The session in `args` must be one this engine holds, opened LOCAL by a client through the table - not a REMOTE one
    // and not an engine-internal one (the web page's and CAT's sessions are REMOTE by construction, and carry closed op profiles: the
    // extension is on no profile). Found by POINTER among the engine's own sessions, never dereferenced before it is known to be one of them.
    int32_t localExtension(uint32_t extension, const FoxLocalExtensionArgs* args, void** out) {
        if (out == nullptr) { return FOXAPI_BAD_ARGUMENT; }
        *out = nullptr;
        if (args == nullptr || args->structSize < FOXAPI_MIN_LOCAL_EXT_ARGS || args->session == nullptr) { return FOXAPI_BAD_ARGUMENT; }
        std::shared_ptr<ApiSession> session;
        {
            std::lock_guard<std::mutex> lk(sessionsMutex_);
            for (const auto& kv : sessions_) {
                if (static_cast<FoxSession*>(kv.second.get()) == args->session) {
                    session = kv.second;
                    break;
                }
            }
        }
        if (session == nullptr) { return FOXAPI_BAD_ARGUMENT; }
        if ((session->flags & FOXAPI_SESSION_REMOTE) != 0u || (session->flags & FOXAPI_SESSION_LOCAL) == 0u ||
            session->internal != InternalKind::None) {
            return FOXAPI_DENIED;
        }
        switch (extension) {
            case FOXAPI_EXT_PLUGIN_UI: {
                if (args->structSize < sizeof(cascade::core::PluginUiAttach)) { return FOXAPI_BAD_ARGUMENT; }
                const auto* attach = static_cast<const cascade::core::PluginUiAttach*>(args);
                std::unique_ptr<cascade::core::PluginUiPort> port = attachPluginUiPort(engine_, attach->steps, attach->showsNotices);
                if (port == nullptr) { return FOXAPI_BUSY; }
                *out = port.release();
                return FOXAPI_OK;
            }
            default: break;
        }
        return FOXAPI_UNSUPPORTED;
    }

    void closeSession(ApiSession* s) {
        std::shared_ptr<ApiSession> keep;
        {
            std::lock_guard<std::mutex> lk(sessionsMutex_);
            auto it = sessions_.find(s->id);
            if (it == sessions_.end()) {
                reaped_.erase(s->id);
                return;
            }
            keep = it->second;
            sessions_.erase(it);
        }
        {
            std::lock_guard<std::mutex> lk(queueMutex_);
            closedSessions_.push_back(keep->id);
        }
        queueCv_.notify_all();
        engine_.wakeControl();
    }

    // ---- login ---------------------------------------------------------------

    int32_t login(const char* user, const char* password, char* out, std::size_t cap) {
        if (user == nullptr || password == nullptr || out == nullptr || cap < 65) { return FOXAPI_BAD_ARGUMENT; }
        const std::int64_t now = steadyMs();
        std::lock_guard<std::mutex> lk(tokensMutex_);
        if (lockedUntilMs_ > now) { return FOXAPI_LIMIT; }
        // THE CREDENTIAL IS COMPARED IN CONSTANT TIME, and both halves always are (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31): `!=` leaves
        // at the first differing byte, so the time a refusal took said how many leading characters were right - and a short-circuit between the user and the
        // password said whether the user was. net::constantTimeEqualsText reads every byte of the longer string; `&` and not `&&` keeps the second compare from
        // being skipped. (The web server's own login never did otherwise: net/web_auth.cpp.)
        const bool userOk = !opt_.user.empty() && cascade::net::constantTimeEqualsText(opt_.user, user);
        const bool passwordOk = !opt_.password.empty() && cascade::net::constantTimeEqualsText(opt_.password, password);
        if (!(userOk & passwordOk)) {
            if (++loginFailures_ >= kLoginFailuresBeforeLockout) {
                loginFailures_ = 0;
                lockedUntilMs_ = now + opt_.loginLockoutMs;
            }
            return FOXAPI_UNAUTHENTICATED;
        }
        loginFailures_ = 0;
        std::random_device rd;
        static const char* hex = "0123456789abcdef";
        std::string t;
        for (int i = 0; i < 8; ++i) {
            uint32_t w = rd();
            for (int k = 0; k < 8; ++k) {
                t += hex[w & 0xF];
                w >>= 4;
            }
        }
        tokens_[t] = now + opt_.tokenTtlMs;
        std::memcpy(out, t.c_str(), t.size() + 1);
        return static_cast<int32_t>(t.size());
    }

    int32_t logout(const char* token) {
        if (token == nullptr) { return FOXAPI_BAD_ARGUMENT; }
        if (!opt_.token.empty() && cascade::net::constantTimeEqualsText(opt_.token, token)) { return FOXAPI_DENIED; }   // (constant time: see login)
        bool live = false;
        {
            std::lock_guard<std::mutex> lk(tokensMutex_);
            auto it = tokens_.find(token);
            live = it != tokens_.end() && steadyMs() < it->second;
        }
        const bool erased = dropToken(token);
        return (live && erased) ? FOXAPI_OK : FOXAPI_NOT_FOUND;
    }

    void detachToken(const std::string& token) {
        std::vector<uint64_t> ids;
        {
            std::lock_guard<std::mutex> lk(sessionsMutex_);
            for (auto& kv : sessions_) {
                if (kv.second->token == token) {
                    kv.second->detached.store(true);
                    ids.push_back(kv.first);
                }
            }
        }
        if (ids.empty()) { return; }
        {
            std::lock_guard<std::mutex> lk(queueMutex_);
            closedSessions_.insert(closedSessions_.end(), ids.begin(), ids.end());
        }
        queueCv_.notify_all();
        engine_.wakeControl();
    }

    void expireTokens() {
        std::vector<std::string> gone;
        {
            std::lock_guard<std::mutex> lk(tokensMutex_);
            if (tokens_.empty()) { return; }
            const std::int64_t now = steadyMs();
            for (const auto& kv : tokens_) {
                if (now >= kv.second) { gone.push_back(kv.first); }
            }
        }
        for (const std::string& t : gone) { dropToken(t); }
    }

    bool tokenValid(const char* t) {
        if (!opt_.token.empty() && cascade::net::constantTimeEqualsText(opt_.token, t)) { return true; }   // (constant time: see login)
        bool expired = false;
        {
            std::lock_guard<std::mutex> lk(tokensMutex_);
            auto it = tokens_.find(t);
            if (it == tokens_.end()) { return false; }
            if (steadyMs() < it->second) { return true; }
            expired = true;
        }
        if (expired) { dropToken(t); }
        return false;
    }

    bool dropToken(const std::string& token) {
        bool erased = false;
        {
            std::lock_guard<std::mutex> lk(tokensMutex_);
            erased = tokens_.erase(token) != 0;
        }
        detachToken(token);
        return erased;
    }

    int32_t heartbeat(ApiSession* s) {
        s->lastBeatMs.store(steadyMs(), std::memory_order_relaxed);
        // THE TX THREAD'S OWN DEAD-MAN, pointed at the key holder: its
        // heartbeat, and nobody else's, is the front-end stamp the thread
        // watches (core/transmitter.hpp).
        if (s->id == keyOwner_.load(std::memory_order_relaxed)) { engine_.transmitter_.frontEndAlive(); }
        // THE FRAME'S KICK (docs/engine-stage4.md 6.9; API 0.3 9.14): a session that opened with FOXAPI_SESSION_FRAME beats once a frame, as
        // the first thing the frame does, and that beat wakes the free-running pass - the gap, the floor and the grace are the engine's
        // (Engine::frameKick), so what an interface may do with the flag is exactly what the window's loop did with the call it used to make.
        if ((s->flags & FOXAPI_SESSION_FRAME) != 0u) { engine_.frameKick(); }
        return FOXAPI_OK;
    }

    // ---- THE KEY (core/tx_key_rules.hpp) ---------------------------------------
    // Everything below runs on the pumping thread.

    // THE THREAD TRIPWIRE (pump move step P1, F3). The key rules are single-threaded by contract: only the thread that
    // pumps the engine may reach them. While the engine's own control thread runs, that is the control thread, so a call
    // from any other thread is a defect (the window's frame applying a browser PTT beside the pass was the one the review
    // found). Counted, never acted on: the tests read it (offPassKeyTouches) and a product build pays one atomic load. With
    // no control thread running the caller IS the pump (the window's frame, a test calling pump()), and nothing is judged.
    void noteKeyTouch() {
        if (engine_.controlThreadRunning() && !engine_.onControlThread()) {
            offPassKeyTouches_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    std::uint64_t offPassKeyTouches() const { return offPassKeyTouches_.load(std::memory_order_relaxed); }

    // An end the ENGINE makes (Engine::applyCommand's RUN 0, TX_OPEN,
    // TX_CLOSE - whichever client sent them - and a fault).
    void radioClosed(std::size_t slot) {
        if (slot == 0 || slot >= kMaxReceivers) { return; }
        radioFrames_[slot] = cascade::core::SpectrumFrame{};   // (the pass's: the next radio in the slot counts its frames from 1 again)
        // A SESSION FOCUSED ON THE RADIO THAT WENT is moved to radio 1 (always there), and every seq group of its reads moves, as after any change of focus.
        {
            std::lock_guard<std::mutex> lk(sessionsMutex_);
            for (const auto& kv : sessions_) {
                if (kv.second->focus.load(std::memory_order_acquire) == static_cast<std::uint32_t>(slot) + 1u) {
                    kv.second->focus.store(1u, std::memory_order_release);
                    kv.second->focusBump.fetch_add(1, std::memory_order_acq_rel);
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(radioRingsMutex_);
            if (radioRings_[slot]) { radioRings_[slot]->retire(); }
        }
        std::lock_guard<std::mutex> lk(audioFeedMutex_);
        radioFeeds_[slot] = RadioFeed{};
    }

    // The setting "tx.ptt_timeout_s", handed over by the pass when the settings change (core/tx_key_rules.hpp rule 9 holds it inside its range).
    void setPttTimeoutMs(std::int64_t ms) { rules_.setPttTimeoutMs(ms); }

    void endKeyFromEngine(const char* why) {
        noteKeyTouch();
        rules_.endKey(why, steadyMs());
        // THE PLUGIN'S KEY AND ITS WINDOW GO WITH IT (stub campaign B13): a stop, a transmitter changed or closed ends every key, and the plugin's is one.
        engine_.txPluginEnd(why);
    }

    // (THE WEB REMOTE'S KEY IS NOT HERE ANY MORE - stage 5d. The browser's PTT used to be a private path of its own: webRemotePtt for a
    // fake sender kWebSessionId, webRemoteStopped for "the server is not running", webRemoteBeat for the page's poll. The web server holds
    // an engine-internal session like any other client's (openInternal, kind Web): its PTT is `apply`'s key branch below, in the internal
    // tier, its liveness is that session's heartbeat, and the server stopping is that session closing - the next pass's sessionGone opens
    // its key. PTT 0's release in the SAME pass is the key drive's second run, applyTail.)

    // The control loop's last act, before it stops the Transmitter.
    void engineStopping() {
        noteKeyTouch();
        rules_.endKey("the engine is shutting down", steadyMs());
        engine_.txPluginEnd("the engine is shutting down");
    }

    ApiHost::TxFacts txFacts() const {
        ApiHost::TxFacts f;
        const std::int64_t now = steadyMs();
        f.owner = rules_.keyOwner();
        f.latched = rules_.latched();
        f.remoteArmed = rules_.remoteArmedBy() != 0;
        f.holdRemainingMs = rules_.holdRemainingMs(now);
        f.latchRemainingMs = rules_.latchRemainingMs(now);
        f.unkeyReason = rules_.unkeyReason().c_str();
        f.changes = rules_.changes();
        return f;
    }

    // ---- reads -------------------------------------------------------------

    // THE SESSION'S FOCUSED RADIO'S state (read_state).
    int32_t readState(ApiSession* s, FoxReceiverState* out) { return readRadioState(s, 0u, out); }

    // One radio's state (read_radio_state): radio 1..N, or 0 for the session's focused radio. NO_DEVICE for a radio the engine does not have. The seq groups
    // of the FOCUSED radio carry the session's focus changes (bumpSeqs), so a change of focus moves them all.
    int32_t readRadioState(ApiSession* s, std::uint32_t radio, FoxReceiverState* out) {
        if (out == nullptr || out->structSize < FOXAPI_MIN_RECEIVER_STATE) { return FOXAPI_BAD_ARGUMENT; }
        const std::uint32_t focus = s->focus.load(std::memory_order_acquire);
        if (radio == 0u) { radio = focus; }
        if (!engine_.receiverLive(radio)) { return FOXAPI_NO_DEVICE; }
        cascade::core::PublishedState p;
        // Through the slot lock (Engine::snapshotOf): this runs on the caller's thread and the radio may be closed by the pass at this moment.
        const std::shared_ptr<cascade::core::ReceiverSnapshot> snapshot = engine_.snapshotOf(radio);
        if (snapshot == nullptr) { return FOXAPI_NO_DEVICE; }
        if (!snapshot->read(p)) { return FOXAPI_BUSY; }
        FoxReceiverState st = p.rx;
        st.structSize = sizeof(st);
        st.grants = s->grants;
        if (p.app.txKeyOwner != 0 && p.app.txKeyOwner == s->id) { st.flags |= FOXAPI_RX_TX_KEY_MINE; }
        if (s->releaseFirst.load(std::memory_order_relaxed)) { st.flags |= FOXAPI_RX_TX_LATCH_RELEASE_FIRST; }
        // EACH RADIO'S SEQ GROUPS ARE ITS OWN COUNTERS, so two radios could show the same number: a radio other than the first carries its number in the high bits, so
        // that a client that moves from one radio to another (or a pane that reads each) never mistakes the one's figure for the other's unchanged one.
        if (radio != 1u) { bumpSeqs(st, static_cast<std::uint64_t>(radio - 1u) << 48); }
        if (radio == focus) { bumpSeqs(st, s->focusBump.load(std::memory_order_acquire)); }
        return copyOut(st, out, FOXAPI_MIN_RECEIVER_STATE);
    }

    // TESTS ONLY (ApiHost::publishSpectrumForTest; nothing in the product calls it): one frame
    // into the ring, as endPass puts the pipeline's newest there, so a hermetic engine that
    // runs no pipeline can still hand an interface a spectrum whose every bin is known.
    void publishSpectrumForTest(const float* bins, std::size_t count, double centreHz, double spanHz) {
        spectrum_.publish(bins, count, centreHz, spanHz, unixMs());
    }

    // The session's focused radio's spectrum (read_spectrum); radio 1..N or 0 (the focus) for read_radio_spectrum. Only radio 1 has a ring until RADIO_ADD
    // (stage 4) gives every other slot its own, here, beside this one: NO_DEVICE for a radio the engine does not have.
    int32_t readSpectrum(ApiSession* s, uint64_t since, FoxSpectrumInfo* info, float* bins, uint32_t cap) {
        return readRadioSpectrum(s, 0u, since, info, bins, cap);
    }
    int32_t readRadioSpectrum(ApiSession* s, std::uint32_t radio, uint64_t since, FoxSpectrumInfo* info, float* bins, uint32_t cap) {
        if (info == nullptr || info->structSize < FOXAPI_MIN_SPECTRUM_INFO || (bins == nullptr && cap != 0)) {
            return FOXAPI_BAD_ARGUMENT;
        }
        if (radio == 0u) { radio = s->focus.load(std::memory_order_acquire); }
        if (!engine_.receiverLive(radio)) { return FOXAPI_NO_DEVICE; }
        FoxSpectrumInfo local{};
        local.structSize = sizeof(local);
        const SpectrumRing* ring = radio == 1u ? &spectrum_ : radioRing(radio);
        if (ring == nullptr) { return FOXAPI_NO_CHANGE; }   // a radio that has not published a frame yet
        const int32_t r = ring->read(since, local, bins, cap);
        if (r != FOXAPI_OK) { return r; }
        copyOut(local, info, FOXAPI_MIN_SPECTRUM_INFO);
        return FOXAPI_OK;
    }

    // `radio` (multi-radio stage 6): which radio's copy of GAINS, ANTENNAS, SAMPLE_RATES and DECODERS - 0 is the session's focused radio (what read_list means for these
    // four); any other list is not one radio's and ignores it.
    int32_t readList(const ApiSession* s, uint32_t list, uint32_t index, FoxListItem* out, uint32_t radio = 0u);
    int32_t readRadioList(const ApiSession* s, uint32_t radio, uint32_t list, uint32_t index, FoxListItem* out) {
        if (list != FOXAPI_LIST_GAINS && list != FOXAPI_LIST_ANTENNAS && list != FOXAPI_LIST_SAMPLE_RATES && list != FOXAPI_LIST_DECODERS) { return FOXAPI_BAD_ARGUMENT; }
        if (radio > kMaxReceivers) { return FOXAPI_NO_DEVICE; }
        return readList(s, list, index, out, radio);
    }

    int32_t getSetting(ApiSession* s, const char* key, char* buf, std::size_t cap) {
        if (key == nullptr || (buf == nullptr && cap != 0)) { return FOXAPI_BAD_ARGUMENT; }
        std::string v;
        if (opt_.testHooks && std::strcmp(key, "test.sessionId") == 0) {
            v = std::to_string(s->id);  // test seam: which id the key state names this session by
        } else if (opt_.testHooks && std::strcmp(key, "test.queueDepth") == 0) {
            std::lock_guard<std::mutex> lk(queueMutex_);
            v = std::to_string(queue_.size());
        } else if (opt_.testHooks && std::strcmp(key, "test.tailDepth") == 0) {
            std::lock_guard<std::mutex> lk(queueMutex_);
            v = std::to_string(tailQueue_.size());
        } else if (opt_.testHooks && std::strcmp(key, "test.audioFeed") == 0) {
            // "feeding=<0|1> written=<frames the ring has been given>": whether the pass is topping the audio ring up now.
            std::lock_guard<std::mutex> lk(audioFeedMutex_);
            v = std::string("feeding=") + (audioFeeding_.load() ? "1" : "0") +
                " written=" + std::to_string(audioRing_ != nullptr ? audioRing_->written() : 0u);
        } else if (opt_.testHooks && std::strcmp(key, "test.keyState") == 0) {
            std::lock_guard<std::mutex> lk(keyStateMutex_);
            v = keyState_;
        } else if (std::strcmp(key, "fact.web.served") == 0 || std::strcmp(key, "fact.cat.accepted") == 0) {
            // THE TWO LISTENERS' USE, as counters (API 0.3 9.14). Read at the call from the servers' own atomics, not from the list block: a
            // request served moves them, and a block rebuilt per request would be a rebuild per page poll. They count what the servers' usage
            // callbacks used to be told: a request answered with anything but 404 or 401 (web), a client accepted (CAT). LOCAL: the use of a
            // listener is the machine's owner's, and a transport has no business reading it.
            if ((s->flags & FOXAPI_SESSION_LOCAL) == 0u) { return FOXAPI_DENIED; }
            const bool web = key[5] == 'w';  // ("fact.web.served" or "fact.cat.accepted")
            v = std::to_string(web ? engine_.servers().webCounters().served.load(std::memory_order_relaxed)
                                   : engine_.servers().catCounters().accepted.load(std::memory_order_relaxed));
        } else if (std::strcmp(key, "fact.tci.clients") == 0 || std::strcmp(key, "fact.tci.commands") == 0 || std::strcmp(key, "fact.tci.accepted") == 0 ||
                   std::strcmp(key, "fact.tci.audioPackets") == 0 || std::strcmp(key, "fact.tci.slowDropped") == 0 ||
                   std::strcmp(key, "fact.udp.sent") == 0 || std::strcmp(key, "fact.udp.errors") == 0) {
            // THE TCI SERVER'S AND THE AUDIO STREAM'S LIVE FIGURES (docs/API.md 6.22): read at the call from the servers' own atomics, like fact.cat.accepted
            // (a client served moves them, and a block rebuilt per client would be a rebuild per tick). LOCAL.
            if ((s->flags & FOXAPI_SESSION_LOCAL) == 0u) { return FOXAPI_DENIED; }
            const std::string k = key + 5;
            cascade::net::TciServer& tci = engine_.servers().tciServer();
            cascade::net::UdpAudioSender& udp = engine_.servers().udpSender();
            std::uint64_t n = 0;
            if (k == "tci.clients") { n = static_cast<std::uint64_t>(tci.clientCount()); }
            else if (k == "tci.commands") { n = tci.commandCount(); }
            else if (k == "tci.accepted") { n = engine_.servers().tciCounters().accepted.load(std::memory_order_relaxed); }
            else if (k == "tci.audioPackets") { n = tci.audioPackets(); }
            else if (k == "tci.slowDropped") { n = tci.slowDropped(); }
            else if (k == "udp.sent") { n = udp.packetsSent(); }
            else { n = udp.sendErrors(); }
            v = std::to_string(n);
        } else if (std::strcmp(key, "fact.config.interface") == 0) {
            // THE INTERFACE'S HALF OF THE SETTINGS FILE, as a document (API 0.3 9.16; core/config_halves.hpp): the half the engine holds, with every open flag
            // cleared (the start-up state). Read AT THE CALL, not from the list block, because the window reads it in its constructor - before the first
            // publish, and a pass run just to make one would add a pass to every stepped run's count. LOCAL: it carries the beta tester's token, and a
            // transport has no business reading it.
            if ((s->flags & FOXAPI_SESSION_LOCAL) == 0u) { return FOXAPI_DENIED; }
            v = engine_.interfaceConfigDocument();
        } else if (std::strncmp(key, "fact.consent.", 13) == 0) {
            // TWO RUNNING COPIES (0.99.115, brief 83; engine_consent.cpp): whether this copy holds the settings lock, and a count that moves when the copy that does adopted a Diagnostics or update-check
            // switch another copy changed in the file (the window follows it). Read at the call. LOCAL.
            if ((s->flags & FOXAPI_SESSION_LOCAL) == 0u) { return FOXAPI_DENIED; }
            if (!engine_.consentFact(key + 13, v)) { return FOXAPI_NOT_FOUND; }
        } else if (std::strncmp(key, "fact.perf.", 10) == 0) {
            // wire-c (row S5): THE RESOURCE READ-OUT, read AT THE CALL from the sampler's last published figures (engine_wire_c.cpp), not from the list block: the figures
            // change every second, and a fact in the block would move the list counter (listSeq) every second for every client. LOCAL.
            if ((s->flags & FOXAPI_SESSION_LOCAL) == 0u) { return FOXAPI_DENIED; }
            if (!engine_.wireCLiveFact(key + 5, v)) { return FOXAPI_NOT_FOUND; }
        } else if (std::strncmp(key, "fact.", 5) == 0) {
            // API 0.3's read-only facts, from the list block the pumping
            // thread built (docs/api-0.3-additions.md).
            std::shared_ptr<const ApiListBlock> b;
            {
                std::lock_guard<std::mutex> lk(listsMutex_);
                b = lists_;
            }
            if (b == nullptr) { return FOXAPI_NOT_FOUND; }
            const auto it = b->facts.find(key + 5);
            if (it == b->facts.end()) { return FOXAPI_NOT_FOUND; }
            if (it->second.localOnly && (s->flags & FOXAPI_SESSION_LOCAL) == 0u) { return FOXAPI_DENIED; }
            v = it->second.value;
        } else {
            return FOXAPI_NOT_FOUND;
        }
        if (cap > 0) {
            const std::size_t n = std::min(v.size(), cap - 1);
            std::memcpy(buf, v.data(), n);
            buf[n] = '\0';
        }
        return static_cast<int32_t>(v.size());
    }

    // ---- commands ----------------------------------------------------------

    int32_t submit(ApiSession* s, const FoxCommand* cmds, uint32_t count, FoxSubmitResult* results,
                   const std::string* longText = nullptr) {
        if (count == 0) { return 0; }
        if (count > FOXAPI_MAX_BATCH) { return FOXAPI_LIMIT; }
        if (cmds == nullptr || cmds[0].structSize < FOXAPI_MIN_COMMAND) { return FOXAPI_BAD_ARGUMENT; }
        const std::size_t stride = cmds[0].structSize;
        std::size_t rstride = 0;
        if (results != nullptr) {
            rstride = results[0].structSize;
            if (rstride < FOXAPI_MIN_SUBMIT_RESULT) { return FOXAPI_BAD_ARGUMENT; }
        }
        if (!s->token.empty() && !tokenValid(s->token.c_str())) {
            detachToken(s->token);
            return FOXAPI_DETACHED;
        }
        // The snapshot a command is validated against is the SESSION'S FOCUSED radio's (the radio the command means when it names none).
        cascade::core::PublishedState snap;
        bool haveSnap = false;
        if (const std::shared_ptr<cascade::core::ReceiverSnapshot> fs = engine_.snapshotOf(s->focus.load(std::memory_order_acquire)); fs != nullptr) {
            haveSnap = fs->read(snap);
        } else {
            haveSnap = engine_.receiverSnapshot_->read(snap);
        }
        const std::uint64_t gen = engine_.sourceGen_.load();
        int32_t taken = 0;
        std::lock_guard<std::mutex> lk(s->m);
        std::lock_guard<std::mutex> lq(queueMutex_);
        for (uint32_t i = 0; i < count; ++i) {
            const FoxCommand c = copyInAt<FoxCommand>(cmds, stride, i);
            FoxSubmitResult r{};
            r.structSize = sizeof(r);
            const int32_t refused = validate(*s, c, haveSnap ? &snap.rx : nullptr);
            const int kind = refused == FOXAPI_OK ? saferKind(c) : -1;
            if (kind < 0 && s->pending >= kMaxPendingPerSession) {
                r.status = FOXAPI_BUSY;
            } else {
                // THE RADIO THIS COMMAND IS FOR, and that radio's source generation (the guard that drops a command asked of a radio that has gone since is
                // per radio): validate has refused a target that names no radio, so a scoped command that is not refused names a live one.
                std::uint64_t cgen = gen;
                std::uint32_t cradio = s->focus.load(std::memory_order_acquire);
                if (refused == FOXAPI_OK && isRadioScopedOp(c.op)) {
                    const RadioPick pick = pickRadio(c.op, c.target, s->focus.load(), [this](std::uint32_t n) { return engine_.receiverLive(n); });
                    cradio = pick.radio;
                    if (pick.radio != FOXAPI_TARGET_ALL_RADIOS && engine_.receiverLive(pick.radio)) { cgen = engine_.receiverSourceGen(pick.radio); }
                }
                Pending p{c, 0, s->id, s->flags, refused, kind, false, cgen, s->principal, {}, s->internal, cradio, s->grants};
                if (longText != nullptr && refused == FOXAPI_OK) { p.longText = *longText; }
                if (kind < 0) {
                    r.status = FOXAPI_OK;
                    r.ticket = ++s->lastTicket;
                    ++s->pending;
                    ++taken;
                } else {
                    ApiSession::SaferSlot& slot = s->safer[static_cast<std::size_t>(kind)];
                    if (slot.ticket != 0 && !slot.read) {
                        r.status = FOXAPI_NO_CHANGE;
                        r.ticket = slot.ticket;
                        p.merged = true;
                    } else {
                        slot = ApiSession::SaferSlot{};
                        slot.ticket = ++s->lastTicket;
                        r.status = FOXAPI_OK;
                        r.ticket = slot.ticket;
                        ++taken;
                    }
                }
                p.ticket = r.ticket;
                ++submitted_;
                enqueueLocked(*s, p);
            }
            if (results != nullptr) { copyOutAt(r, results, rstride, i); }
        }
        queueCv_.notify_all();
        engine_.wakeControl();
        return taken;
    }

    // API 0.3: ONE command whose text is `text` rather than its text[]
    // slot. Validated on the slot's first 255 bytes, as the long-text
    // channel inside the app always has been (core/app_commands.hpp); applied
    // with the whole text.
    int32_t submitText(ApiSession* s, const FoxCommand* cmd, const char* text, uint32_t len, FoxSubmitResult* result) {
        if (cmd == nullptr || cmd->structSize < FOXAPI_MIN_COMMAND || (text == nullptr && len != 0)) {
            return FOXAPI_BAD_ARGUMENT;
        }
        if (len > FOXAPI_MAX_LONG_TEXT) { return FOXAPI_LIMIT; }
        FoxCommand c = copyInAt<FoxCommand>(cmd, cmd->structSize, 0);
        c.structSize = sizeof(c);
        const std::string whole(text == nullptr ? "" : text, len);
        const std::size_t n = std::min<std::size_t>(len, FOXAPI_TEXT_CHARS - 1);
        std::memset(c.text, 0, sizeof(c.text));
        std::memcpy(c.text, whole.data(), n);
        const std::string empty;
        return submit(s, &c, 1, result, len > n ? &whole : &empty);
    }

    // API 0.3: the newest frames of a scope tap (core/scope_tap.hpp - its
    // snapshot is lock-free and any thread may take one).
    int32_t readScope(ApiSession* s, uint32_t tap, FoxScopeInfo* info, float* out, uint32_t cap) {
        if (info != nullptr && info->structSize < FOXAPI_MIN_SCOPE_INFO) { return FOXAPI_BAD_ARGUMENT; }
        if (out == nullptr && cap != 0) { return FOXAPI_BAD_ARGUMENT; }
        const bool remote = (s->flags & FOXAPI_SESSION_REMOTE) != 0u;
        if (remote) { cap = std::min(cap, FOXAPI_SCOPE_REMOTE_FRAMES); }
        // 0.3 (8.11): the most one call can return - the ring's size, held to the remote limit for a
        // REMOTE session - so a client can size its request without having to guess the ring.
        const auto capacityOf = [remote](std::size_t ring) {
            const std::size_t most = remote ? std::min<std::size_t>(ring, FOXAPI_SCOPE_REMOTE_FRAMES) : ring;
            return static_cast<std::uint32_t>(std::min<std::size_t>(most, 0xFFFFFFFFu));
        };
        // THE SESSION'S FOCUSED RADIO's taps (stage 4), under the slot lock: the radio may be closed by the pass while this reads.
        std::shared_lock<std::shared_mutex> slotLock(engine_.receiverSlotsMutex_);
        const std::uint32_t focusRadio = s->focus.load(std::memory_order_acquire);
        const Receiver* const focused = focusRadio >= 1u && focusRadio <= kMaxReceivers ? engine_.receivers_[focusRadio - 1u].get() : nullptr;
        if (focused == nullptr) { return FOXAPI_NO_DEVICE; }
        cascade::core::PublishedState ps;
        const bool have = focused->receiverSnapshot_->read(ps);
        FoxScopeInfo local{};
        local.structSize = sizeof(local);
        local.tap = tap;
        std::size_t got = 0;
        const cascade::core::Pipeline& pl = focused->pipeline_;
        switch (tap) {
            case FOXAPI_SCOPE_AUDIO:
                local.channels = 1;
                local.rateHz = cascade::core::Pipeline::kAudioRateHz;
                local.capacityFrames = capacityOf(pl.scopeAudio().capacity());
                got = cap == 0 ? 0 : pl.scopeAudio().snapshot(out, cap);
                // READ AFTER THE SNAPSHOT (P6): the counter only grows, so a count read after the copy is at least the end of the span the
                // copy returned - never fewer frames ever written than frames handed back (read before it, a push landing in between
                // gave 65536 frames beside a smaller `written`: found by test_engine_api_03 under ThreadSanitizer).
                local.written = pl.scopeAudio().written();
                break;
            case FOXAPI_SCOPE_MPX:
                local.channels = 1;
                local.rateHz = have ? ps.rx.channelRateHz : 0.0;
                local.capacityFrames = capacityOf(pl.scopeMpx().capacity());
                got = cap == 0 ? 0 : pl.scopeMpx().snapshot(out, cap);
                // READ AFTER THE SNAPSHOT (P6): the counter only grows, so a count read after the copy is at least the end of the span the
                // copy returned - never fewer frames ever written than frames handed back (read before it, a push landing in between
                // gave 65536 frames beside a smaller `written`: found by test_engine_api_03 under ThreadSanitizer).
                local.written = pl.scopeMpx().written();
                break;
            case FOXAPI_SCOPE_IQ:
                // std::complex<float> is two floats, laid out as an array of
                // them (the standard's own guarantee): copied straight in.
                local.channels = 2;
                local.rateHz = have ? ps.rx.channelRateHz : 0.0;
                local.capacityFrames = capacityOf(pl.scopeIq().capacity());
                got = cap == 0 ? 0 : pl.scopeIq().snapshot(reinterpret_cast<std::complex<float>*>(out), cap);
                // READ AFTER THE SNAPSHOT (P6): the counter only grows, so a count read after the copy is at least the end of the span the
                // copy returned - never fewer frames ever written than frames handed back (read before it, a push landing in between
                // gave 65536 frames beside a smaller `written`: found by test_engine_api_03 under ThreadSanitizer).
                local.written = pl.scopeIq().written();
                break;
            default:
                return FOXAPI_UNSUPPORTED;
        }
        if (info != nullptr) { copyOut(local, info, FOXAPI_MIN_SCOPE_INFO); }
        return static_cast<int32_t>(got);
    }

    // TESTS ONLY (ApiHost::validateForTest; nothing in the product calls it): what submit would answer for `c` from session `s` against
    // the newest snapshot - the refusal at the door, with nothing queued and nothing applied. The profile tests ask it of every op there
    // is, which no real submit could do (a store fetch would fetch).
    int32_t validateForTest(ApiSession* s, const FoxCommand& c) {
        cascade::core::PublishedState snap;
        const bool haveSnap = engine_.receiverSnapshot_->read(snap);
        return validate(*s, c, haveSnap ? &snap.rx : nullptr);
    }

    // ---- read_audio (stage 5a) -------------------------------------------------------------------------------------------------
    //
    // THE FINISHED AUDIO the engine plays, mono at 48 kHz (what Pipeline::audioTap carries), from the ring the browser's /api/audio
    // has always been served from (net::AudioRing: 96 000 frames, two seconds; a reader that falls behind it is RESYNCED to the oldest
    // frame and told how many it lost - `dropped` - and nobody else is ever made to wait). The ring is filled from the pipeline's
    // 4096-frame tap by its monotonic produced-counter, exactly as AppWindow::publishWebAudio did it (the same cap, the same "re-mark
    // when the counter goes backwards") - but by whoever LOOKS first: every read_audio tops the ring up itself on the reader's thread
    // (read-time, as read_scope reads its tap), and the pass tops it up once a pass so a reader that polls more slowly than the tap's
    // 85 ms still has everything. Neither costs the pass anything when nobody listens: the pass feeds only for audioDemandMs after
    // the last read, and the first read of a quiet engine marks the counter and feeds from there on (a reader joins LIVE).
    //
    // WHAT IS DELIBERATELY AS IT WAS: the counter and the tap are two reads, so a block that lands between them shifts the copied
    // span by that block (a few frames repeated, the same few missed); the COUNT of frames the ring has been given is exact.
    // A cursor of 0 means "join live" and never names a frame: the ring starts with one frame of silence so a joined cursor is >= 1.
    // The audio of the session's FOCUSED radio (stage 4): the first radio's ring is the one above; every other radio has a ring and a feed state of its own,
    // under the same mutex, made by the first read of it. A reader of a radio that has gone gets NO_DEVICE.
    struct RadioFeed {
        std::unique_ptr<cascade::net::AudioRing> ring;
        std::uint64_t lastProduced = 0;
        bool feeding = false;
        std::int64_t demandUntilMs = 0;
    };
    std::array<RadioFeed, kMaxReceivers> radioFeeds_;
    // One feed step of radio `radio` (2 and up) under audioFeedMutex_ and the slot lock. `asked`: a reader is feeding.
    void feedRadioLocked(std::uint32_t radio, bool asked) {
        RadioFeed& f = radioFeeds_[radio - 1u];
        if (!f.ring) { return; }
        std::shared_lock<std::shared_mutex> slotLock(engine_.receiverSlotsMutex_);
        const std::unique_ptr<Receiver>& rcv = engine_.receivers_[radio - 1u];
        if (!rcv) { return; }
        const std::uint64_t produced = rcv->pipeline_.audioSamplesProduced();
        if (!f.feeding) {
            if (!asked) { return; }
            f.lastProduced = produced;
            f.feeding = true;
            return;
        }
        if (produced <= f.lastProduced) {
            f.lastProduced = produced;
            return;
        }
        std::uint64_t fresh = produced - f.lastProduced;
        if (fresh > kAudioTapFrames) { fresh = kAudioTapFrames; }
        const std::size_t got = rcv->pipeline_.audioTap(audioScratch_.data(), static_cast<std::size_t>(fresh));
        f.ring->write(audioScratch_.data(), got);
        f.lastProduced = produced;
    }
    int32_t readAudio(ApiSession* s, uint64_t* cursor, float* out, uint32_t cap, FoxStreamInfo* info) {
        const std::uint32_t focusRadio = s->focus.load(std::memory_order_acquire);
        if (focusRadio != 1u) { return readRadioAudio(s, focusRadio, cursor, out, cap, info); }
        return readFirstAudio(s, cursor, out, cap, info);
    }
    int32_t readRadioAudio(ApiSession* s, std::uint32_t radio, uint64_t* cursor, float* out, uint32_t cap, FoxStreamInfo* info) {
        if ((s->grants & FOXAPI_GRANT_AUDIO) == 0u) { return FOXAPI_DENIED; }
        if (cursor == nullptr || (out == nullptr && cap != 0)) { return FOXAPI_BAD_ARGUMENT; }
        if (info != nullptr && info->structSize < FOXAPI_MIN_STREAM_INFO) { return FOXAPI_BAD_ARGUMENT; }
        if (!engine_.receiverLive(radio)) { return FOXAPI_NO_DEVICE; }
        std::uint64_t dropped = 0;
        std::size_t n = 0;
        std::uint64_t written = 0;
        {
            std::lock_guard<std::mutex> lk(audioFeedMutex_);
            RadioFeed& f = radioFeeds_[radio - 1u];
            f.demandUntilMs = steadyMs() + opt_.audioDemandMs;
            if (!f.ring) {
                f.ring = std::make_unique<cascade::net::AudioRing>();
                const float lead = 0.0f;
                f.ring->write(&lead, 1);
            }
            feedRadioLocked(radio, true);
            if (*cursor == 0) {
                *cursor = f.ring->written();
            } else {
                n = f.ring->read(*cursor, out, cap, dropped);
            }
            written = f.ring->written();
        }
        if (info != nullptr) {
            FoxStreamInfo local{};
            local.structSize = sizeof(local);
            local.channels = 1;
            local.rateHz = cascade::core::Pipeline::kAudioRateHz;
            local.dropped = dropped;
            local.written = written;
            copyOut(local, info, FOXAPI_MIN_STREAM_INFO);
        }
        return static_cast<int32_t>(n);
    }
    int32_t readFirstAudio(ApiSession* s, uint64_t* cursor, float* out, uint32_t cap, FoxStreamInfo* info) {
        if ((s->grants & FOXAPI_GRANT_AUDIO) == 0u) { return FOXAPI_DENIED; }
        if (cursor == nullptr || (out == nullptr && cap != 0)) { return FOXAPI_BAD_ARGUMENT; }
        // A short info is refused BEFORE the cursor moves, never skipped: a caller that silently got no drop count would not know it
        // lost audio.
        if (info != nullptr && info->structSize < FOXAPI_MIN_STREAM_INFO) { return FOXAPI_BAD_ARGUMENT; }
        audioDemandUntilMs_.store(steadyMs() + opt_.audioDemandMs, std::memory_order_relaxed);
        std::uint64_t dropped = 0;
        std::size_t n = 0;
        std::uint64_t written = 0;
        {
            std::lock_guard<std::mutex> lk(audioFeedMutex_);
            if (audioRing_ == nullptr) {
                audioRing_ = std::make_unique<cascade::net::AudioRing>();
                // ONE LEADING FRAME OF SILENCE, so that a cursor that has joined the stream is never 0 (0 is "join live"): a reader that
                // joined an empty stream and kept 0 would join again at its next call, and skip whatever came between. `written` counts it.
                const float lead = 0.0f;
                audioRing_->write(&lead, 1);
            }
            feedAudioLocked(true);
            if (*cursor == 0) {
                *cursor = audioRing_->written();  // join LIVE
            } else {
                n = audioRing_->read(*cursor, out, cap, dropped);
            }
            written = audioRing_->written();
        }
        if (info != nullptr) {
            FoxStreamInfo local{};
            local.structSize = sizeof(local);
            local.channels = 1;
            local.rateHz = cascade::core::Pipeline::kAudioRateHz;
            local.dropped = dropped;
            local.written = written;
            copyOut(local, info, FOXAPI_MIN_STREAM_INFO);
        }
        return static_cast<int32_t>(n);
    }

    // Under audioFeedMutex_. `asked`: a reader is feeding (so an idle feed starts); the pass's call only continues a feed.
    void feedAudioLocked(bool asked) {
        if (audioRing_ == nullptr) { return; }
        const std::uint64_t produced = engine_.pipeline_.audioSamplesProduced();
        if (!audioFeeding_.load(std::memory_order_relaxed)) {
            if (!asked) { return; }
            // The first read of a quiet stream: start from live, not from everything since launch.
            audioLastProduced_ = produced;
            audioFeeding_.store(true, std::memory_order_relaxed);
            return;
        }
        if (produced <= audioLastProduced_) {
            // Equal is the ordinary "no new audio"; less can only mean the counter restarted, and the honest answer to both is to re-mark.
            audioLastProduced_ = produced;
            return;
        }
        std::uint64_t fresh = produced - audioLastProduced_;
        if (fresh > kAudioTapFrames) { fresh = kAudioTapFrames; }  // the tap holds no more: anything older is gone whatever we do
        const std::size_t got = engine_.pipeline_.audioTap(audioScratch_.data(), static_cast<std::size_t>(fresh));
        audioRing_->write(audioScratch_.data(), got);
        audioLastProduced_ = produced;
    }

    // The same for every radio but the first (stage 4): continue a feed that a reader started, stop it when nobody has asked for a while.
    void feedRadioAudioFromPass() {
        std::unique_lock<std::mutex> lk(audioFeedMutex_, std::try_to_lock);
        if (!lk.owns_lock()) { return; }
        for (std::uint32_t radio = 2; radio <= kMaxReceivers; ++radio) {
            RadioFeed& f = radioFeeds_[radio - 1u];
            if (!f.feeding) { continue; }
            if (steadyMs() >= f.demandUntilMs) {
                f.feeding = false;
                continue;
            }
            feedRadioLocked(radio, false);
        }
    }
    // The pumping thread, once a pass (endPass): feed while somebody is listening, and stop feeding when they stop. A reader that is
    // feeding at this moment has the same frames in hand: the pass skips rather than wait for it.
    void feedAudioFromPass() {
        feedRadioAudioFromPass();
        if (!audioFeeding_.load(std::memory_order_relaxed)) { return; }
        std::unique_lock<std::mutex> lk(audioFeedMutex_, std::try_to_lock);
        if (!lk.owns_lock()) { return; }
        if (steadyMs() >= audioDemandUntilMs_.load(std::memory_order_relaxed)) {
            audioFeeding_.store(false, std::memory_order_relaxed);  // nobody has asked for a while: the next read marks live again
            return;
        }
        feedAudioLocked(false);
    }

    // API 0.3: a patch radio's own spectrum, published once a pass beside the
    // main one (endPass), read exactly as read_spectrum reads that.
    int32_t readNodeSpectrum(uint64_t node, uint64_t since, FoxSpectrumInfo* info, float* bins, uint32_t cap) {
        if (info == nullptr || info->structSize < FOXAPI_MIN_SPECTRUM_INFO || (bins == nullptr && cap != 0)) {
            return FOXAPI_BAD_ARGUMENT;
        }
        std::shared_ptr<SpectrumRing> ring;
        {
            std::lock_guard<std::mutex> lk(nodeSpectraMutex_);
            const auto it = nodeSpectra_.find(node);
            if (it == nodeSpectra_.end()) { return FOXAPI_NOT_FOUND; }
            ring = it->second;
        }
        FoxSpectrumInfo local{};
        local.structSize = sizeof(local);
        const int32_t r = ring->read(since, local, bins, cap);
        if (r != FOXAPI_OK) { return r; }
        copyOut(local, info, FOXAPI_MIN_SPECTRUM_INFO);
        return FOXAPI_OK;
    }

    // API 0.3 8.12 (part 3): a patch decoder's picture, by the id its FOXAPI_EVENT_DECODER_IMAGE (or its PATCH_LIVE row)
    // carried. The set is read as a pointer under the short lock and the picture is copied OUTSIDE it: a picture is
    // immutable under its id (ApiImageSet), so what is copied is whole however the pass moves on, and the pass never
    // waits for a reader. NOT_FOUND once a newer picture has replaced it (a reader that fell behind skips, as the taps
    // do), or the node has gone. `info` and `pixels` are each optional (`pixels` with a cap of 0): the size and the
    // shape alone. The return is the picture's FULL byte count, whatever `cap` copied. A REMOTE session reads exactly
    // what a LOCAL one does: a picture is decoded traffic like the DECODER_LINES a REMOTE session already reads (8.12).
    int32_t readImage(uint64_t imageId, FoxImageInfo* info, uint8_t* pixels, size_t cap) {
        if (info != nullptr && info->structSize < FOXAPI_MIN_IMAGE_INFO) { return FOXAPI_BAD_ARGUMENT; }
        if (pixels == nullptr && cap != 0) { return FOXAPI_BAD_ARGUMENT; }
        std::shared_ptr<const ApiImageSet> set;
        {
            std::lock_guard<std::mutex> lk(listsMutex_);
            set = patchImages_;
        }
        if (set == nullptr || imageId == 0) { return FOXAPI_NOT_FOUND; }
        for (const ApiImageSet::Entry& e : set->entries) {
            if (e.id != imageId) { continue; }
            const cascade::core::HostImage& im = *e.image;
            const std::size_t bytes = im.pixels.size();
            if (bytes > static_cast<std::size_t>(std::numeric_limits<int32_t>::max())) { return FOXAPI_FAILED; }
            if (info != nullptr) {
                FoxImageInfo local{};
                local.structSize = sizeof(local);
                local.width = im.width;
                local.height = im.height;
                local.format = im.format;
                local.bytes = bytes;
                copyText(local.caption, e.caption.c_str());
                local.complete = im.complete ? 1u : 0u;
                local.sequence = im.sequence;
                copyOut(local, info, FOXAPI_MIN_IMAGE_INFO);
            }
            if (pixels != nullptr && cap != 0) { std::memcpy(pixels, im.pixels.data(), std::min(cap, bytes)); }
            return static_cast<int32_t>(bytes);
        }
        return FOXAPI_NOT_FOUND;
    }

    // API 0.3 8.7: a tune-away is waiting to be told (set by Engine::updateAudioMute, taken by the next
    // endPass - both on the pumping thread, so no lock). -1: none.
    void muteTuneAway(std::uint32_t names) { pendingMuteTuneAway_ = static_cast<std::int64_t>(names); }

    // The pumping thread hands over the decoder-output backlog: the lines
    // since the last pass go into a FIXED ring (no allocation, whatever the
    // decoders say). A line longer than a list item holds goes in as the rows
    // that follow each other (core/decoder_wrap.hpp), and `total` counts
    // those rows - so the ids stay the count, and nothing of a line is lost.
    void takeDecoderLines(const std::deque<cascade::core::DecodedLine>& log, std::uint64_t total) {
        if (total == decoderLinesSeen_) { return; }
        const std::uint64_t fresh = total - decoderLinesSeen_;
        // The new lines: from the log's end back until the new rows are covered, or the log (a bounded tail, emptied by Clear) runs out.
        std::size_t first = log.size();
        std::uint64_t rows = 0;
        while (first > 0 && rows < fresh) { rows += cascade::core::decoderRowCount(log[--first].text.c_str()); }
        std::uint64_t number = total - rows;
        std::lock_guard<std::mutex> lk(decoderLinesMutex_);
        for (std::size_t i = first; i < log.size(); ++i) {
            const std::string_view text(log[i].text.c_str());
            const std::size_t count = cascade::core::decoderRowCount(text);
            std::size_t from = 0, ended = 0;
            for (std::size_t r = 0; r < count; ++r) {
                const cascade::core::DecoderRow row = cascade::core::decoderRowAt(text, from, r == 0);
                DecoderLine& d = decoderLines_[decoderLinesNext_ % kDecoderLines];
                d.number = ++number;
                d.node = log[i].node;
                d.radio = log[i].radio;
                d.priv = log[i].privateData;
                d.part = static_cast<std::uint16_t>(r);
                d.spaces = static_cast<std::uint16_t>(r == 0 ? 0u : std::min<std::size_t>(row.begin - ended, 0xFFFFu));
                ended = row.begin + row.length;
                copyText(d.plugin, log[i].plugin.c_str());
                cascade::core::copyDecoderRow(d.text, text, row, r == 0, r + 1 == count && row.next < text.size());
                ++decoderLinesNext_;
                from = row.next;
            }
        }
        decoderLinesSeen_ = total;
    }

    int32_t pollResults(ApiSession* s, FoxCommandResult* out, uint32_t cap) {
        if (cap == 0) { return 0; }
        if (out == nullptr || out[0].structSize < FOXAPI_MIN_COMMAND_RESULT) { return FOXAPI_BAD_ARGUMENT; }
        const std::size_t stride = out[0].structSize;
        std::lock_guard<std::mutex> lk(s->m);
        uint32_t n = 0;
        while (n < cap && !s->results.empty()) {
            const FoxCommandResult& r = s->results.front();
            copyOutAt(r, out, stride, n);
            bool safer = false;
            for (ApiSession::SaferSlot& slot : s->safer) {
                if (slot.ticket != 0 && slot.ticket == r.ticket && slot.inResults) {
                    slot.inResults = false;
                    if (slot.copies == 0) {
                        slot = ApiSession::SaferSlot{};
                    } else {
                        slot.read = true;
                    }
                    safer = true;
                    break;
                }
            }
            if (!safer && s->pending > 0) { --s->pending; }
            s->results.pop_front();
            ++n;
        }
        return static_cast<int32_t>(n);
    }

    int32_t subscribe(ApiSession* s, uint64_t mask) {
        std::lock_guard<std::mutex> lk(s->m);
        s->eventMask = mask;
        return FOXAPI_OK;
    }

    int32_t pollEvents(ApiSession* s, FoxEvent* out, uint32_t cap) {
        if (cap == 0) { return 0; }
        if (out == nullptr || out[0].structSize < FOXAPI_MIN_EVENT) { return FOXAPI_BAD_ARGUMENT; }
        const std::size_t stride = out[0].structSize;
        std::lock_guard<std::mutex> lk(s->m);
        uint32_t n = 0;
        if (s->eventsDropped > 0) {
            FoxEvent e{};
            e.structSize = sizeof(e);
            e.kind = FOXAPI_EVENT_OVERFLOW;
            e.seq = ++s->eventSeq;
            e.unixMs = unixMs();
            e.value[0] = static_cast<double>(s->eventsDropped);
            copyOutAt(e, out, stride, n++);
            s->eventsDropped = 0;
        }
        while (n < cap && !s->events.empty()) {
            copyOutAt(s->events.front(), out, stride, n);
            s->events.pop_front();
            ++n;
        }
        return static_cast<int32_t>(n);
    }

    // ---- the pass (the pumping thread) -----------------------------------------

    void beginPass();
    void endPass();
    void applyTail();
    bool hostsServers() const { return !opt_.testHooks || opt_.servers; }

private:
    friend class ApiHost;

    static bool finite(const FoxCommand& c) {
        for (double d : c.num) {
            if (!std::isfinite(d)) { return false; }
        }
        return true;
    }

    // TX_PTT 0, TX_LATCH 0, RUN 0, TX_CLOSE, TX_REMOTE_ARM 0 (the API's five), TX_PLUGIN_ARM 0 and -1 (the application's two; kSaferArmOff / kSaferArmLive). ARM -1 and a later ARM 0
    // do not commute in general, but a merge only ever drops a repeat inside a TRAILING run of safer commands, and ARM -1 after ARM 0 is a no-op on a closed window
    // (txPluginArmOp answers NO_CHANGE), so [-1, 0, -1] and [-1, 0] leave the same window.
    static int saferKind(const FoxCommand& c) {
        switch (c.op) {
            case FOXAPI_OP_TX_PTT: return c.ival[0] == 0 ? 0 : -1;
            case FOXAPI_OP_TX_LATCH: return c.ival[0] == 0 ? 1 : -1;
            case FOXAPI_OP_RUN: return c.ival[0] == 0 ? 2 : -1;
            case FOXAPI_OP_TX_CLOSE: return 3;
            case FOXAPI_OP_TX_REMOTE_ARM: return c.ival[0] == 0 ? 4 : -1;
            case FOXAPP_OP_TX_PLUGIN_ARM: return c.ival[0] == 0 ? kSaferArmOff : (c.ival[0] == -1 ? kSaferArmLive : -1);
            default: return -1;
        }
    }

    static bool onlyMakesSafer(const FoxCommand& c) { return saferKind(c) >= 0; }

    // Every send keeps its own place; a merged send that cannot change
    // anything is dropped (see the reference engine's enqueueLocked, and
    // test_engine_api_merge for the proof).
    //
    // An INTERNAL session's commands go to the internal tier (tailQueue_), drained at the pull's old place (applyTail); everything else
    // to queue_, drained in beginPass. The merge rule is per session, so the same code serves both.
    void enqueueLocked(ApiSession& s, const Pending& p) {
        std::vector<Pending>& q = s.internal != InternalKind::None ? tailQueue_ : queue_;
        if (p.saferKind < 0) {
            q.push_back(p);
            return;
        }
        if (p.merged) {
            for (auto it = q.rbegin(); it != q.rend() && it->saferKind >= 0; ++it) {
                if (it->sessionId == p.sessionId && it->saferKind == p.saferKind) { return; }
            }
        }
        ++s.safer[static_cast<std::size_t>(p.saferKind)].copies;
        q.push_back(p);
    }

    static bool textTerminated(const FoxCommand& c) { return std::memchr(c.text, '\0', sizeof(c.text)) != nullptr; }

    // The grant each op needs (API.md section 5): TUNE for tuning, TRANSMIT
    // for the transmitter, ADMIN for administration, VIEW for the reports,
    // SETTINGS for the rest. The app's extension ops follow the same split.
    static uint64_t grantFor(uint32_t op) {
        switch (op) {
            case FOXAPI_OP_SET_CENTRE: case FOXAPI_OP_SET_FREQUENCY: case FOXAPI_OP_SET_VFO_OFFSET:
            case FOXAPI_OP_STEP_TUNE: case FOXAPI_OP_BOOKMARK_TUNE: case FOXAPI_OP_SCANNER_RUN:
            case FOXAPI_OP_SCANNER_SKIP: case FOXAPI_OP_SCANNER_CONFIG:
            case FOXAPP_OP_VFO_TO_ABSOLUTE: case FOXAPP_OP_SET_VFO_OFFSET_FREE: case FOXAPP_OP_SCANNER_RANGE:
            case FOXAPP_OP_AIRBAND: case FOXAPP_OP_SCANNER_LIST:   // (stub campaign B6: both tune the receiver)
                return FOXAPI_GRANT_TUNE;
            case FOXAPP_OP_SET_TRANSMIT_PAGE_OPEN: case FOXAPP_OP_SET_TRANSMIT_ARGS:
                return FOXAPI_GRANT_TRANSMIT;
            // A PLUGIN MAY KEY THE TRANSMITTER (stub campaign B13): the grant, the arming window and DATA (flat) are all the transmitter's, so all need TRANSMIT - and TRANSMIT held by a
            // REMOTE session is a PTT and nothing else (validate refuses every other TRANSMIT op to it), so none of the three is a remote session's even before they are app ops.
            case FOXAPP_OP_PLUGIN_TX_GRANT: case FOXAPP_OP_TX_PLUGIN_ARM: case FOXAPP_OP_TX_DATA_FLAT:
                return FOXAPI_GRANT_TRANSMIT;
            case FOXAPI_OP_SETTING_SET: case FOXAPI_OP_TELEMETRY_ENABLE: case FOXAPI_OP_SERVER_CONFIG:
            case FOXAPI_OP_UPDATE_CHECK: case FOXAPI_OP_STORE_FETCH: case FOXAPI_OP_STORE_INSTALL:
            case FOXAPI_OP_STORE_REMOVE: case FOXAPI_OP_STORE_CANCEL: case FOXAPI_OP_STORE_UPDATE_ALL:
            case FOXAPP_OP_STORE_UPDATE: case FOXAPP_OP_STORE_REMOVE_BLOCKED: case FOXAPP_OP_STORE_ADD_ALL:
            case FOXAPP_OP_STORE_SITE: case FOXAPP_OP_STORE_PICTURES_WANT: case FOXAPP_OP_STORE_CLEAN_OLD:
            case FOXAPP_OP_TELEMETRY_CONSENT: case FOXAPP_OP_SET_CATALOGUE_URL:
                return FOXAPI_GRANT_ADMIN;
            case FOXAPI_OP_RADIO_FOCUS:   // a session's own view of the engine: nothing is changed in it (VIEW, always granted)
            case FOXAPI_OP_PROBLEM_REPORT: case FOXAPI_OP_FEATURE_REQUEST: case FOXAPP_OP_NOTE_PANEL:
            case FOXAPP_OP_SET_PATCH_PAGE_OPEN: case FOXAPP_OP_TRACK_INFO_LINE: case FOXAPP_OP_PLUGIN_USE:
                return FOXAPI_GRANT_VIEW;
            default:
                if ((op & 0xFF00u) == 0x0A00u) { return FOXAPI_GRANT_TRANSMIT; }
                return FOXAPI_GRANT_SETTINGS;
        }
    }

    // Rule 2: validation and permission, answered at once on the caller's
    // thread against the published snapshot, delivered as a result.
    int32_t validate(const ApiSession& s, const FoxCommand& c, const FoxReceiverState* snap) const;

    enum class SessionFate { kOpen, kDetached, kClosed };
    SessionFate sessionFate(uint64_t id) {
        std::lock_guard<std::mutex> lk(sessionsMutex_);
        auto it = sessions_.find(id);
        if (it == sessions_.end()) { return reaped_.count(id) != 0 ? SessionFate::kDetached : SessionFate::kClosed; }
        return it->second->detached.load() ? SessionFate::kDetached : SessionFate::kOpen;
    }

    void reapDetached(const std::vector<uint64_t>& ids) {
        for (uint64_t id : ids) {
            std::shared_ptr<ApiSession> gone;
            {
                std::lock_guard<std::mutex> lk(sessionsMutex_);
                auto it = sessions_.find(id);
                if (it != sessions_.end() && it->second->detached.load()) {
                    gone = it->second;
                    reaped_[id] = it->second;
                    sessions_.erase(it);
                }
            }
            if (gone) {
                std::lock_guard<std::mutex> lk(gone->m);
                gone->results.release();
                gone->events.release();
            }
        }
    }

    void refreshLive() {
        live_.clear();
        std::lock_guard<std::mutex> lk(sessionsMutex_);
        for (auto& kv : sessions_) { live_.push_back(kv.second); }
    }

    void apply(const Pending& p);
    void applyTestHook(const Pending& p, FoxCommandResult& r, const std::string& key, const std::string& val);
    void deliverResult(uint64_t sessionId, int saferKind, const FoxCommandResult& r);
    void broadcast(FoxEvent e);
    static const char* refusalText(const Pending& p);

    static cascade::core::TxKeyTimers timersFrom(const Options& o) {
        cascade::core::TxKeyTimers t;
        t.pttHoldMs = o.pttHoldMs;
        t.latchTimeoutMs = o.latchTimeoutMs;
        t.keepaliveMs = o.keepaliveMs;
        t.remoteKeepaliveMs = o.remoteKeepaliveMs;
        return t.shortened();
    }

    // The sessions as the key rules see them: open, local or remote, and
    // when each last called heartbeat() (the web server's internal session's too).
    class SessionsView final : public cascade::core::TxKeyRules::Sessions {
    public:
        explicit SessionsView(ApiHostImpl& h) : h_(h) {}
        cascade::core::TxKeyRules::Liveness find(std::uint64_t id) const override {
            cascade::core::TxKeyRules::Liveness l;
            std::lock_guard<std::mutex> lk(h_.sessionsMutex_);
            auto it = h_.sessions_.find(id);
            if (it == h_.sessions_.end() || it->second->detached.load()) { return l; }
            l.present = true;
            l.remote = (it->second->flags & FOXAPI_SESSION_REMOTE) != 0u;
            l.lastBeatMs = it->second->lastBeatMs.load(std::memory_order_relaxed);
            return l;
        }

    private:
        ApiHostImpl& h_;
    };

    void txPass();
    // --- outside programs and transmit (lane E20B, core/tx_program_guard.hpp) -----------------------------------------------------------------
    // THE TRANSMIT OPERATOR'S OWN CONSENTED SESSION: the web page's own, or a REMOTE session a client opened, holding the TRANSMIT grant, while the desk's
    // "Allow remote transmit" is given, no plugin window is armed and no other session holds the key. Never CAT, TCI or a web listener. The pass thread.
    bool transmitOperator(InternalKind kind, std::uint64_t grants, std::uint64_t sessionId) const {
        if (kind != InternalKind::None && kind != InternalKind::Web) { return false; }
        if ((grants & FOXAPI_GRANT_TRANSMIT) == 0u || rules_.remoteArmedBy() == 0 || engine_.txArming_.armed()) { return false; }
        return rules_.keyOwner() == 0 || rules_.keyOwner() == sessionId;
    }
    // A SCAN AN OUTSIDE PROGRAM STARTED GOES ON TUNING WITH NO FURTHER REQUEST TO REFUSE, and with SPLIT off the transmitter would follow it: while transmit is
    // open it is stopped, unless the one who started it is the transmit operator (then it goes on until that ends). A scan anybody started since is not theirs.
    // Asked on the pass before the transmitter is brought onto the dial, and before the scanner's own step.
    struct OutsideScan {
        bool on = false;
        InternalKind kind = InternalKind::None;
        std::uint64_t grants = 0;
        std::uint64_t session = 0;
        std::uint64_t startCount = 0;
    };
    OutsideScan outsideScan_;
    // (the name the page gives it, as applyOutside's note of an outside tune)
    const char* outsideScanStarter() const {
        return outsideScan_.kind == InternalKind::Cat ? "CAT" : outsideScan_.kind == InternalKind::Tci ? "TCI" : outsideScan_.kind == InternalKind::None ? "remote" : "web";
    }
    void endOutsideScan() {
        if (!outsideScan_.on) { return; }
        if (outsideScan_.startCount != engine_.scanStartCount_ || !engine_.scanner_.active()) {
            // ENDED BY ITSELF (the scan ran its range out, or was stopped by someone), or replaced by another start: if it is still the outside program's own, the frequency it
            // left is theirs and is noted with their name (lane E44).
            if (outsideScan_.startCount == engine_.scanStartCount_) { engine_.noteOutsideScanEnd(outsideScanStarter()); }
            outsideScan_.on = false;
            return;
        }
        if (engine_.outsideChangeRefusal()[0] == '\0' || transmitOperator(outsideScan_.kind, outsideScan_.grants, outsideScan_.session)) { return; }
        outsideScan_.on = false;
        FoxCommand stop = cascade::core::cmd::makeInt(FOXAPI_OP_SCANNER_RUN, 0);
        stop.target = static_cast<std::uint32_t>(engine_.scannerSlot_) + 1u;
        (void)engine_.applyCommand(stop);
        engine_.noteOutsideScanEnd(outsideScanStarter());   // (lane E44: where it stopped is the outside program's frequency, and the page says so)
        cascade::core::diagLogf("scanner: a scan another program started was stopped because transmit is open");
    }
    // What a server's own thread reads (outsideRefusal) and what a plugin's call reads: said by every key drive, the last thing it does with the transmitter.
    void publishOutsideGate() {
        const bool open = engine_.outsideChangeRefusal()[0] != '\0';
        consentGate_.store(rules_.remoteArmedBy() != 0 && !engine_.txArming_.armed(), std::memory_order_release);
        outsideGate_.store(open ? kGateOpen : kGateClosed, std::memory_order_release);
        if (engine_.pluginApi_) { engine_.pluginApi_->setOutsideChangeRefused(open); }
    }
    const char* outsideRefusal(const FoxSession* session) const {
        const int gate = outsideGate_.load(std::memory_order_acquire);
        if (gate == kGateUnknown) { return cascade::core::kTxOutsideUnknownRefusal; }
        if (gate == kGateClosed) { return ""; }
        if (session != nullptr) {
            // (the fields read are fixed when the session is opened, and the caller's own session outlives its call)
            const ApiSession* s = static_cast<const ApiSession*>(session);
            if (s->internal == InternalKind::None && (s->flags & FOXAPI_SESSION_REMOTE) == 0u) { return ""; }   // the person at this computer
            if ((s->internal == InternalKind::Web || s->internal == InternalKind::None) && (s->grants & FOXAPI_GRANT_TRANSMIT) != 0u &&
                consentGate_.load(std::memory_order_acquire)) {
                const std::uint64_t owner = keyOwner_.load(std::memory_order_relaxed);
                if (owner == 0 || owner == s->id) { return ""; }
            }
        }
        return cascade::core::kTxOutsideRefusal;
    }
    static constexpr int kGateUnknown = 0, kGateClosed = 1, kGateOpen = 2;
    std::atomic<int> outsideGate_{kGateUnknown};
    std::atomic<bool> consentGate_{false};
    void publishNodeSpectra();
    std::string keyStateText() const;

    Engine& engine_;
    Options opt_;
    cascade::core::TxKeyRules rules_;        // the pumping thread
    SessionsView sessionsView_;
    std::atomic<std::uint64_t> keyOwner_{0};  // rules_.keyOwner(), for heartbeat()
    std::atomic<std::uint64_t> offPassKeyTouches_{0};  // noteKeyTouch: key-rule entries by a thread that is not the pump's
    bool lastPassFaulted_ = false;

    struct Outgoing {
        uint64_t sessionId;
        int saferKind;
        std::size_t order;  // application order, so the sort is stable without a buffer
        FoxCommandResult result;
    };
    std::vector<Outgoing> outbox_;                       // the pumping thread
    std::vector<std::shared_ptr<ApiSession>> live_;      // the pumping thread's scratch
    std::vector<Pending> work_;                          // the pumping thread's half of the queue
    std::vector<uint64_t> closedWork_;

    SpectrumRing spectrum_;
    cascade::core::SpectrumFrame frame_;                 // the pumping thread's copy, reused
    // THE OTHER RADIOS' SPECTRA (multi-radio stage 4): one ring a slot, made by the pass the first time that radio publishes a frame and kept until the
    // host goes (a ring's sequence only ever grows, so a radio added again into the same slot continues it and a reader's `since` is never ahead of it).
    // The pointer is read by any thread, so it is set once under radioRingsMutex_ and never changed; the ring itself is lock-free.
    mutable std::mutex radioRingsMutex_;
    std::array<std::unique_ptr<SpectrumRing>, kMaxReceivers> radioRings_;
    std::array<cascade::core::SpectrumFrame, kMaxReceivers> radioFrames_;   // the pass's copy of each radio's newest frame (its sequence is the radio's own)
    const SpectrumRing* radioRing(std::uint32_t radio) const {
        std::lock_guard<std::mutex> lk(radioRingsMutex_);
        return radioRings_[radio - 1u].get();
    }
    SpectrumRing& radioRingForPass(std::size_t slot) {
        std::lock_guard<std::mutex> lk(radioRingsMutex_);
        if (!radioRings_[slot]) { radioRings_[slot] = std::make_unique<SpectrumRing>(); }
        return *radioRings_[slot];
    }

    // read_audio (stage 5a). The tap holds this many frames (Pipeline::kAudioTapSize), the most one feed can copy.
    static constexpr std::size_t kAudioTapFrames = 4096;
    std::mutex audioFeedMutex_;                          // the feed, the ring's pointer and every read of it
    std::unique_ptr<cascade::net::AudioRing> audioRing_; // made by the first read (384 KB an engine nobody listens to never pays)
    std::vector<float> audioScratch_;                    // the tap's copy, reserved once: no allocation in the pass
    std::uint64_t audioLastProduced_ = 0;                // under audioFeedMutex_
    std::atomic<bool> audioFeeding_{false};
    std::atomic<std::int64_t> audioDemandUntilMs_{0};

    std::mutex sessionsMutex_;
    std::map<uint64_t, std::shared_ptr<ApiSession>> sessions_;
    std::map<uint64_t, std::shared_ptr<ApiSession>> reaped_;
    uint64_t nextSessionId_ = 0;

    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::vector<Pending> queue_;
    // The internal tier (stage 5a): what the engine-internal sessions submitted, drained by applyTail. Under queueMutex_ too.
    std::vector<Pending> tailQueue_;
    std::vector<Pending> tailWork_;                      // the pumping thread's half of it
    std::atomic<std::uint64_t> tailPhases_{0};           // how many times the pass ran the tier's phase (TESTS: ApiHost::tailPhasesForTest)
    std::vector<uint64_t> closedSessions_;
    uint64_t quietPageSession_ = 0;   // who asked for the Simple view's quiet page (the pumping thread's)

    std::mutex tokensMutex_;
    std::map<std::string, std::int64_t> tokens_;
    int loginFailures_ = 0;
    std::int64_t lockedUntilMs_ = 0;

    std::atomic<bool> localMarked_{false};
    std::atomic<int> openDelayMs_{0};
    int stallAfterPassMs_ = 0;
    uint64_t submitted_ = 0;
    uint64_t gather_ = 0;
    uint64_t gatherFrom_ = 0;
    std::mutex keyStateMutex_;
    std::string keyState_;

    std::mutex listsMutex_;
    std::shared_ptr<const ApiListBlock> lists_;  // under listsMutex_
    // API 0.3 8.12, PATCH_LIVE: the pass's copy of the running patch nodes' readings (a block apart, no listSeq).
    std::shared_ptr<const ApiLiveBlock> patchLive_;   // under listsMutex_
    // API 0.3 9.6, AIRBAND_CHANNELS: the pass's copy of the Airband monitor's channels (a block apart, no listSeq).
    std::shared_ptr<const ApiAirbandBlock> airbandLive_;   // under listsMutex_
    // API 0.3 8.12 (part 3): the patch decoders' newest pictures, one immutable set (read_image's only source).
    std::shared_ptr<const ApiImageSet> patchImages_;  // under listsMutex_
    // ...and the events for the pictures that arrived since the last endPass (the pumping thread's; room kept).
    struct PendingImage {
        uint64_t node = 0;
        uint64_t id = 0;
        char caption[FOXAPI_NAME_CHARS] = {};
    };
    std::vector<PendingImage> pendingImages_;
    // API 0.3 8.14: the presets applied since the last endPass, by the module's file name, with the preset's CASCADE_PRESET_* flags (the pumping
    // thread's; room kept).
    std::vector<std::pair<std::string, std::uint32_t>> pendingPresets_;

    // API 0.3: the patch radios' spectra, one ring per node with a radio
    // (made when a node's radio first publishes, dropped when it goes).
    std::mutex nodeSpectraMutex_;
    std::map<uint64_t, std::shared_ptr<SpectrumRing>> nodeSpectra_;
    std::map<uint64_t, uint64_t> nodeSpectraLast_;
    // API 0.3: the decoder-output backlog, a fixed ring.
    static constexpr std::size_t kDecoderLines = 500;
    struct DecoderLine {
        uint64_t number = 0;
        uint64_t node = 0;       // API 0.3 8.12: the patch decoder node the line came from, 0 = the receiver's own
        uint32_t radio = 0;      // the radio whose decoder said it (stage 7; DECODER_LINES value[1]), 0 = a patch decoder
        bool priv = false;       // the plugin set CASCADE_FLAG_PRIVATE_DATA (engine wiring W2): a REMOTE session reads the line with its text blank
        std::uint16_t part = 0;   // this row's place in its line, 0 the first (DECODER_LINES value[2])
        std::uint16_t spaces = 0; // the spaces between the row before and this one, which the row break swallows (value[3])
        char plugin[96] = {};
        char text[160] = {};
    };
    std::mutex decoderLinesMutex_;
    std::array<DecoderLine, kDecoderLines> decoderLines_{};
    uint64_t decoderLinesNext_ = 0;          // under decoderLinesMutex_
    uint64_t decoderLinesSeen_ = 0;          // the pumping thread's
    // FOXAPI_EVENT_PATCH: the graph as the last pass saw it.
    uint64_t lastPatchVersion_ = 0;
    uint64_t lastPatchEpoch_ = 0;
    bool lastPatchRunning_ = false;
    bool havePatch_ = false;

public:
    FoxSession* openInternalSession(InternalKind kind, const std::string& label, int32_t* status) {
        return openInternal(kind, label, status);
    }
    // ApiHost::readAudioOfRadio: the audio ring of a named radio for a session that serves several (see the header).
    int32_t readAudioOfRadio(ApiSession* s, std::uint32_t radio, uint64_t* cursor, float* out, uint32_t cap) {
        if (s == nullptr) { return FOXAPI_BAD_ARGUMENT; }
        if (radio == 1u) { return readFirstAudio(s, cursor, out, cap, nullptr); }
        return readRadioAudio(s, radio, cursor, out, cap, nullptr);
    }
    // TESTS ONLY (ApiHost::sessionCountForTest): the sessions the table holds now - every kind, detached ones included - and, of those,
    // the engine-internal ones of `kind`. What proves a server closes the session it opened (stage 5c).
    std::size_t sessionCount(InternalKind kind) {
        std::lock_guard<std::mutex> lk(sessionsMutex_);
        if (kind == InternalKind::None) { return sessions_.size(); }
        std::size_t n = 0;
        for (const auto& kv : sessions_) { n += kv.second->internal == kind ? 1u : 0u; }
        return n;
    }
    void setLists(std::shared_ptr<const ApiListBlock> l) {
        std::lock_guard<std::mutex> lk(listsMutex_);
        lists_ = std::move(l);
    }
    void setPatchLive(std::shared_ptr<const ApiLiveBlock> l) {
        std::lock_guard<std::mutex> lk(listsMutex_);
        patchLive_ = std::move(l);
    }
    void setAirbandLive(std::shared_ptr<const ApiAirbandBlock> l) {
        std::lock_guard<std::mutex> lk(listsMutex_);
        airbandLive_ = std::move(l);
    }
    void setPatchImages(std::shared_ptr<const ApiImageSet> s) {
        std::lock_guard<std::mutex> lk(listsMutex_);
        patchImages_ = std::move(s);
    }
    // API 0.3 8.14: a plugin's preset was applied (Engine::applyPluginPreset, on the pumping thread); the event is
    // broadcast by this pass's endPass, once per application.
    void presetApplied(const std::string& moduleFile, std::uint32_t presetFlags) { pendingPresets_.emplace_back(moduleFile, presetFlags); }
    // The pumping thread's: queued here, broadcast by this pass's endPass.
    void patchImageArrived(uint64_t node, uint64_t imageId, const std::string& caption) {
        PendingImage p;
        p.node = node;
        p.id = imageId;
        copyText(p.caption, caption.c_str());
        pendingImages_.push_back(p);
    }

private:

    // API 0.3 8.7: a tune-away waiting for the next endPass to tell it (the number of plugins muting); -1 none.
    std::int64_t pendingMuteTuneAway_ = -1;

    // What the last pass's snapshot carried, for FOXAPI_EVENT_STATE.
    bool haveLastSeqs_ = false;
    std::uint64_t lastSeqs_[7] = {};
    bool lastFaulted_ = false;
};

int32_t ApiHostImpl::validate(const ApiSession& s, const FoxCommand& c, const FoxReceiverState* snap) const {
    if (!finite(c) || !textTerminated(c)) { return FOXAPI_BAD_ARGUMENT; }
    const bool remote = (s.flags & FOXAPI_SESSION_REMOTE) != 0u;
    const bool keyOp = c.op == FOXAPI_OP_TX_PTT || c.op == FOXAPI_OP_TX_LATCH || c.op == FOXAPI_OP_TX_REMOTE_ARM;
    if (c.op != FOXAPI_OP_SETTING_SET && c.op != FOXAPI_OP_RADIO_FOCUS && !keyOp && !cascade::core::cmd::isKnownOp(c.op)) {
        return FOXAPI_UNSUPPORTED;  // a newer interface's op, or one not implemented: it degrades
    }
    // AN ENGINE-INTERNAL SESSION SPEAKS ITS PROFILE'S OPS AND NO OTHER (stage 5a). An op on the profile needs no ADMIN grant even
    // where the op is an ADMIN one (the page's plugin-store buttons): the profile is what grants it, and it is a closed list.
    const bool profiled = s.internal != InternalKind::None;
    const bool profileAllows = profiled && profileHas(s.internal, c.op);
    if (profiled && !profileAllows) { return FOXAPI_DENIED; }
    const std::uint64_t need = grantFor(c.op);
    if ((s.grants & need) == 0u && !(profileAllows && need == FOXAPI_GRANT_ADMIN)) { return FOXAPI_DENIED; }
    // SERVER_CONFIG changes what listens on this machine: the local operator's, and no REMOTE session is ever given ADMIN.
    if (c.op == FOXAPI_OP_SERVER_CONFIG && (s.flags & FOXAPI_SESSION_LOCAL) == 0u) { return FOXAPI_DENIED; }
    if (c.op == FOXAPI_OP_SETTING_SET &&
        (!opt_.testHooks || std::strncmp(c.text, "test.", 5) != 0)) {
        // Only the test hooks, and only in an engine created with them; the
        // settings store is not served through the table yet (CAP_SETTINGS
        // is not set).
        return FOXAPI_UNSUPPORTED;
    }
    // The app's own extension ops are the standard window's vocabulary, and
    // some name paths on this machine: LOCAL sessions only.
    if (remote && cascade::core::cmd::isAppOp(c.op) && !profileAllows) { return FOXAPI_DENIED; }
    // A REMOTE SESSION HAS THE WEB REMOTE'S POWER AND NO MORE: of the
    // transmitter it may only press and release the PTT, and pressing needs
    // the local operator's standing consent (TX_REMOTE_ARM, below).
    if (remote && grantFor(c.op) == FOXAPI_GRANT_TRANSMIT && c.op != FOXAPI_OP_TX_PTT) { return FOXAPI_DENIED; }
    // WHICH RADIO (multi-radio stage 3): an op that addresses one radio, sent with a target that names no radio the engine has, is refused NO_DEVICE now, at
    // the submit; the target ALL_RADIOS is for RUN alone. The sender's focus answers a target of 0.
    {
        const RadioPick pick = pickRadio(c.op, c.target, s.focus.load(), [this](std::uint32_t n) { return engine_.receiverLive(n); });
        if (pick.status != FOXAPI_OK) { return pick.status; }
    }
    const double v = c.num[0];
    switch (c.op) {
        case FOXAPI_OP_RADIO_FOCUS:
            // The radio's number, from 1: a number the engine does not number at all is out of range, one it has no radio at is NO_DEVICE.
            if (c.ival[0] < 1 || c.ival[0] > static_cast<long long>(kMaxReceivers)) { return FOXAPI_OUT_OF_RANGE; }
            return engine_.receiverLive(static_cast<std::uint32_t>(c.ival[0])) ? FOXAPI_OK : FOXAPI_NO_DEVICE;
        case FOXAPI_OP_SET_CENTRE:
        case FOXAPI_OP_SET_FREQUENCY:
            return (v > 0.0 && v <= 6.0e9) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_VFO_OFFSET:
            return std::fabs(v) < 1.0e8 ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_STEP_TUNE:
            return (v > 0.0 && v <= 1.0e9 && c.ival[0] != 0 && std::llabs(c.ival[0]) <= 1000000) ? FOXAPI_OK
                                                                                                   : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_MODE:
            return (c.ival[0] >= FOXAPI_DEMOD_NFM && c.ival[0] <= FOXAPI_DEMOD_RAW) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_BANDWIDTH:
            return (v >= 100.0 && v <= 1.0e7) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_SQUELCH:
            return (v >= -200.0 && v <= 20.0) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_VOLUME:
            return (v >= 0.0 && v <= 1.0) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_DEEMPHASIS:
            return (c.ival[0] >= 0 && c.ival[0] <= 2) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_NR:
            return (c.ival[1] == 0 || (v >= 0.0 && v <= 1.0)) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_AGC:
            // the mode 0..4; with ival[1] = 1 the fixed gain too, -20..+40 dB
            return (c.ival[0] >= 0 && c.ival[0] <= static_cast<long long>(FOXAPI_AGC_OFF) && (c.ival[1] == 0 || (v >= -20.0 && v <= 40.0)))
                       ? FOXAPI_OK
                       : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_NB:
            // with ival[1] = 1 the threshold, 6..30 dB above the average
            return (c.ival[1] == 0 || (v >= 6.0 && v <= 30.0)) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_EQ_BAND:
            return (c.ival[0] >= 0 && c.ival[0] <= 7 && c.num[0] >= -12.0 && c.num[0] <= 12.0) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_AUDIO_FILTERS:
            return ((c.ival[0] == 0 || c.ival[0] == 100 || c.ival[0] == 300) &&
                    (c.ival[1] == 0 || c.ival[1] == 2400 || c.ival[1] == 3000 || c.ival[1] == 6000))
                       ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_NOISE_SQUELCH:
            return (c.ival[1] == 0 || (c.num[0] >= -90.0 && c.num[0] <= 0.0 && c.num[1] >= 0.0 && c.num[1] <= 2000.0)) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_SPECTRUM:
            return (c.ival[0] >= 1024 && c.ival[0] <= 131072 && (c.ival[0] & (c.ival[0] - 1)) == 0 && c.ival[1] >= 0 && c.ival[1] <= 4 &&
                    (c.num[0] == 0.0 || (c.num[0] >= 1.0 && c.num[0] <= 120.0))) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_IQ_CORRECT:
            return (c.ival[0] >= 0 && c.ival[0] <= 7) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_AFC:
            return (c.ival[1] == 0 || (c.num[0] >= 50.0 && c.num[0] <= 20000.0)) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_CW_PEAK:
            return (c.ival[1] == 0 || (c.num[0] >= 30.0 && c.num[0] <= 500.0 && c.num[1] >= 0.0 && c.num[1] <= 24.0)) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_STEREO_PLACE:
            return (c.ival[0] >= 0 && c.ival[0] <= 3 && std::isfinite(c.num[0]) &&
                    (c.ival[0] == 0 || (c.ival[0] == 1 && c.num[0] >= -1.0 && c.num[0] <= 1.0) || (c.ival[0] == 2 && c.num[0] >= 0.0 && c.num[0] <= 1.0) ||
                     (c.ival[0] == 3 && c.num[0] >= -90.0 && c.num[0] <= 90.0))) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_RECORD_FORMAT:
            return (c.ival[0] >= 0 && c.ival[0] <= 1 && c.ival[1] >= 0 && c.ival[1] <= 2) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_FILTER_SHAPE:
            return (c.ival[0] >= 0 && c.ival[0] <= 3) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_CW_PITCH:
            return (c.num[0] >= 300.0 && c.num[0] <= 1200.0) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_NOTCH_SLOT: {
            // the slot 0..9 (a whole number, in num[2]); with ival[1] = 1 the frequency 20..21600 Hz and the width 1..2000 Hz
            const double slot = c.num[2];
            if (!(slot >= 0.0 && slot <= 9.0) || slot != std::floor(slot)) { return FOXAPI_OUT_OF_RANGE; }
            if (c.ival[1] == 0) { return FOXAPI_OK; }
            return (c.num[0] >= 20.0 && c.num[0] <= 21600.0 && c.num[1] >= 1.0 && c.num[1] <= 2000.0) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        }
        case FOXAPI_OP_SET_NR_METHOD:
            return (c.ival[0] >= 0 && c.ival[0] <= static_cast<long long>(FOXAPI_NR_LINE)) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_METER_UNITS:
            return (c.ival[0] >= 0 && c.ival[0] <= static_cast<long long>(FOXAPI_METER_DBM)) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_TONE_SQUELCH: {
            // the kind 0..2; with ival[1] = 1 the values too: a CTCSS tone of the 50 (or 0), a DCS code of the 83 written as digits (or 0), a polarity 0..2
            if (c.ival[0] < 0 || c.ival[0] > static_cast<long long>(FOXAPI_TONE_DCS)) { return FOXAPI_OUT_OF_RANGE; }
            if (c.ival[1] == 0) { return FOXAPI_OK; }
            const double code = c.num[1];
            const double pol = c.num[2];
            if (!(code >= 0.0 && code <= 777.0) || code != std::floor(code) || !(pol >= 0.0 && pol <= 2.0) || pol != std::floor(pol)) { return FOXAPI_OUT_OF_RANGE; }
            return (cascade::dsp::tone::validCtcssHz(c.num[0]) && cascade::dsp::tone::validDcsDigits(static_cast<int>(code))) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        }
        case FOXAPI_OP_SET_NOTCH:
            return (c.ival[1] == 0 || (v >= 10.0 && v <= 20000.0 && c.num[1] >= 0.1 && c.num[1] <= 1000.0))
                       ? FOXAPI_OK
                       : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_DISPLAY_RANGE:
            return (v >= -200.0 && v <= 40.0 && c.num[1] >= -200.0 && c.num[1] <= 40.0) ? FOXAPI_OK
                                                                                        : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_SAMPLE_RATE:
            return (v >= 8000.0 && v <= 61.44e6) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_SET_GAIN:
            return (c.text[0] != '\0' && v >= -50.0 && v <= 200.0) ? FOXAPI_OK : FOXAPI_BAD_ARGUMENT;
        case FOXAPI_OP_BOOKMARK_ADD:
        case FOXAPI_OP_BOOKMARK_REMOVE_GROUP:
            return c.text[0] != '\0' ? FOXAPI_OK : FOXAPI_BAD_ARGUMENT;
        case FOXAPI_OP_SELECT_SOURCE:
            // No remote session names a path on this machine (API.md 5).
            // "file:" and "pluto:" in API.md; the engine's own spellings of
            // the same two ("open-pluto:") and the sound card's open, too.
            if (remote && (std::strncmp(c.text, "file:", 5) == 0 || std::strncmp(c.text, "pluto:", 6) == 0 ||
                           std::strncmp(c.text, "open-pluto:", 11) == 0 ||
                           std::strncmp(c.text, "open-rtltcp:", 12) == 0 ||
                           std::strncmp(c.text, "open-kiwisdr:", 13) == 0 ||   // (an outward connection to an address the remote client chose)
                           std::strncmp(c.text, "open-rawiq:", 11) == 0 ||   // (a socket this machine connects to or listens on, at an address the remote client chose)
                           cascade::engine::wireb::isSourceOpenId(c.text) ||   // wire-b: an outward connection or a library load at an address or path the remote client chose
                           std::strncmp(c.text, "soundcard:", 10) == 0)) {
                return FOXAPI_DENIED;
            }
            return FOXAPI_OK;
        case FOXAPI_OP_SETTING_SET:
            return std::strchr(c.text, '=') != nullptr ? FOXAPI_OK : FOXAPI_BAD_ARGUMENT;
        case FOXAPI_OP_SCAN_SERIAL_PORTS:
            // The ports of THIS machine (API 0.3): LOCAL sessions only.
            return remote ? FOXAPI_DENIED : FOXAPI_OK;
        case FOXAPI_OP_GPS:
            // The reader opens its `text` as a serial port - and the port layer opens a typed name exactly as it opens a port: a file, or on Windows a UNC path
            // (an outbound SMB connection, with the user's credentials) or a drive path (opened read-write and exclusively for the length of the read). That is a
            // name on THIS machine, and no remote session names one (API.md 5: the file and address sources, the port scan above): a START is LOCAL only. A STOP
            // names nothing, and is as harmless as it ever was. (Deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31.)
            return (remote && c.ival[0] != 0) ? FOXAPI_DENIED : FOXAPI_OK;
        case FOXAPI_OP_TX_SET_MODE:
            return (c.ival[0] >= 0 && c.ival[0] <= FOXAPI_TX_MODE_LSB) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_TX_SET_FREQUENCY:
            return (v > 0.0 && v <= 6.0e9) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_TX_SET_POWER:
            return (v <= 0.0 && v >= -89.75) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_TX_PTT:
            // THE KEY IS NOT SIMPLY QUEUED: a key request with no transmitter
            // behind it is refused now, so it cannot sit in the queue while
            // somebody opens a radio underneath it.
            if (c.ival[0] != 0 && (snap == nullptr || (snap->flags & FOXAPI_RX_TX_AVAILABLE) == 0u)) {
                return FOXAPI_NO_DEVICE;
            }
            if (c.ival[0] != 0 && remote && (snap == nullptr || (snap->flags & FOXAPI_RX_TX_REMOTE_ARMED) == 0u)) {
                return FOXAPI_DENIED;  // no local consent to remote transmit
            }
            return FOXAPI_OK;
        case FOXAPP_OP_TX_PLUGIN_ARM:
            // The lengths the page offers (5, 15, 60), OFF, and "the page is live" - a window is a decision made from a short list, never a number a stray call can make up.
            {
                bool offered = c.ival[0] == -1 || c.ival[0] == 0;
                for (const int m : cascade::core::TxArming::kChoicesMinutes) { offered = offered || c.ival[0] == m; }   // (compared as 64 bits: a value that wraps to 5 is not 5)
                if (!offered) { return FOXAPI_OUT_OF_RANGE; }
            }
            return (c.ival[1] == 0 || c.ival[1] == 1) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPP_OP_PLUGIN_PRESSURE:
            return (c.ival[0] >= 1 && c.ival[0] <= 4) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPP_OP_PLUGIN_REENABLE:
            // Switching a faulted plugin back on is a person's decision at this computer (plugin containment P1): a remote session is refused
            // here as well as by the general rule above and again where the op is applied.
            if (c.text[0] == '\0') { return FOXAPI_BAD_ARGUMENT; }
            return remote ? FOXAPI_DENIED : FOXAPI_OK;
        case FOXAPP_OP_PLUGIN_TX_GRANT:
            if (c.text[0] == '\0') { return FOXAPI_BAD_ARGUMENT; }
            return (c.ival[0] == 0 || c.ival[0] == 1) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPP_OP_TX_DATA_FLAT:
            return (c.ival[0] == 0 || c.ival[0] == 1) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPP_OP_RADIO_SLOW:
            return (c.ival[0] >= FOXAPP_RADIO_SLOW_KEEP_WAITING && c.ival[0] <= FOXAPP_RADIO_SLOW_SERVICE_RESTARTED) ? FOXAPI_OK : FOXAPI_OUT_OF_RANGE;
        case FOXAPI_OP_TX_LATCH:
            if (c.ival[0] != 0) {
                // A latch keeps a radio keyed with nobody touching anything;
                // at the far end of a network that is the ordinary state.
                if ((s.flags & FOXAPI_SESSION_LOCAL) == 0u) { return FOXAPI_DENIED; }
                if (snap == nullptr || (snap->flags & FOXAPI_RX_TX_AVAILABLE) == 0u) { return FOXAPI_NO_DEVICE; }
            }
            return FOXAPI_OK;
        default:
            return FOXAPI_OK;
    }
}

const char* ApiHostImpl::refusalText(const Pending& p) {
    const bool remote = (p.sessionFlags & FOXAPI_SESSION_REMOTE) != 0u;
    switch (p.refused) {
        case FOXAPI_DENIED:
            if (p.internal != InternalKind::None && !profileHas(p.internal, p.cmd.op)) {
                return "this session's profile does not include that command";
            }
            if (remote && (p.cmd.op & 0xFF00u) == 0x0A00u) {
                return p.cmd.op == FOXAPI_OP_TX_PTT ? "the local operator has not given consent to remote transmit"
                                                    : "a remote session may only press and release the PTT";
            }
            if (remote && cascade::core::cmd::isAppOp(p.cmd.op)) {
                return "the application's own commands are for sessions on this machine";
            }
            if (remote && p.cmd.op == FOXAPI_OP_SERVER_CONFIG) {
                return "the servers are configured by the local operator only";
            }
            if (remote && p.cmd.op == FOXAPI_OP_TX_LATCH) {
                return "the latch is a hands-on control and cannot be closed remotely";
            }
            if (remote && p.cmd.op == FOXAPI_OP_SELECT_SOURCE) {
                return "a remote session cannot name a file or an address on this machine";
            }
            if (remote && p.cmd.op == FOXAPI_OP_GPS) {
                return "a remote session cannot name a serial port on this machine";
            }
            return "this session does not hold the grant for that";
        case FOXAPI_OUT_OF_RANGE: return "a value is outside what the engine accepts";
        case FOXAPI_BAD_ARGUMENT:
            if (p.cmd.target == FOXAPI_TARGET_ALL_RADIOS && isRadioScopedOp(p.cmd.op)) { return "a target of all radios is for RUN alone"; }
            return "the command is malformed (NaN, unterminated or empty text)";
        case FOXAPI_UNSUPPORTED: return "this engine does not implement that command";
        case FOXAPI_NO_DEVICE:
            return (isRadioScopedOp(p.cmd.op) || p.cmd.op == FOXAPI_OP_RADIO_FOCUS) ? "there is no radio with that number" : "there is no transmitter open";
        default: return "refused";
    }
}

void ApiHostImpl::apply(const Pending& p) {
    const FoxCommand& c = p.cmd;
    FoxCommandResult r{};
    r.structSize = sizeof(r);
    r.ticket = p.ticket;
    r.op = c.op;
    r.status = FOXAPI_OK;
    auto finish = [&] { outbox_.push_back({p.sessionId, p.saferKind, outbox_.size(), r}); };
    if (p.refused != FOXAPI_OK) {
        r.status = p.refused;
        copyText(r.message, refusalText(p));
        finish();
        return;
    }
    const SessionFate fate = sessionFate(p.sessionId);
    if (fate != SessionFate::kOpen && !onlyMakesSafer(c)) {
        r.status = FOXAPI_DETACHED;
        copyText(r.message, fate == SessionFate::kDetached ? "the session was detached before this command was applied"
                                                           : "the session closed before this command was applied");
        finish();
        return;
    }
    // TRANSMIT (lane E20B, core/tx_program_guard.hpp): a change from outside the person at the window - one of the engine's own server sessions, or a REMOTE
    // session - is refused while anything of transmit is open, unless it comes from the transmit operator's own consented session. Asked HERE, on the thread
    // that applies transmit's own commands, so nothing can open between the answer and the change. (SETTING_SET is the test hooks' alone: validate refuses it
    // in the product.)
    const bool outside = p.internal != InternalKind::None || (p.sessionFlags & FOXAPI_SESSION_REMOTE) != 0u;
    if (outside && c.op != FOXAPI_OP_SETTING_SET && !cascade::core::txOutsideAllows(c) && !transmitOperator(p.internal, p.grants, p.sessionId)) {
        const char* held = engine_.outsideChangeRefusal();
        if (held[0] != '\0') {
            r.status = FOXAPI_DENIED;
            r.flags |= FOXAPI_RESULT_REFUSED;
            copyText(r.message, held);
            finish();
            return;
        }
    }
    // A radio command asked of a radio that has gone since it was submitted
    // is not applied to the one there now (the local queue's rule,
    // Engine::drainLocalCommands).
    // ...and the same for a radio that is gone altogether (a slot closed since the submit), and per RADIO: the generation is the addressed radio's.
    const bool scoped = isRadioScopedOp(c.op) && p.radio != FOXAPI_TARGET_ALL_RADIOS;
    if (scoped && !engine_.receiverLive(p.radio)) {
        r.status = FOXAPI_NO_DEVICE;
        copyText(r.message, "there is no radio with that number");
        finish();
        return;
    }
    if (p.sourceGen != (scoped ? engine_.receiverSourceGen(p.radio) : engine_.sourceGen_.load()) && isDeviceScopedOp(c.op)) {
        r.status = FOXAPI_NO_DEVICE;
        copyText(r.message, "the radio this was sent for has closed since");
        finish();
        return;
    }
    if (c.op == FOXAPI_OP_RADIO_FOCUS) {
        // A SESSION'S OP, applied here where the sender is known (like the key ops): its focus is the session's, and it moves nothing else.
        std::shared_ptr<ApiSession> sess;
        {
            std::lock_guard<std::mutex> lk(sessionsMutex_);
            const auto it = sessions_.find(p.sessionId);
            if (it != sessions_.end()) { sess = it->second; }
        }
        const std::uint32_t radio = c.ival[0] < 1 || c.ival[0] > static_cast<long long>(kMaxReceivers) ? 0u : static_cast<std::uint32_t>(c.ival[0]);
        if (sess == nullptr) {
            r.status = FOXAPI_DETACHED;
            copyText(r.message, "the session closed before this command was applied");
        } else if (!engine_.receiverLive(radio)) {
            r.status = FOXAPI_NO_DEVICE;
            copyText(r.message, "there is no radio with that number");
        } else if (sess->focus.load() == radio) {
            r.status = FOXAPI_NO_CHANGE;
            r.applied[0] = static_cast<double>(radio);
            copyText(r.message, "that radio is the focus already");
        } else {
            sess->focus.store(radio, std::memory_order_release);
            sess->focusBump.fetch_add(1, std::memory_order_acq_rel);
            r.applied[0] = static_cast<double>(radio);
        }
        finish();
        return;
    }
    if (c.op == FOXAPI_OP_SETTING_SET) {
        const std::string kv = cascade::core::cmd::textOf(c, p.longText);
        const std::size_t eq = kv.find('=');
        applyTestHook(p, r, kv.substr(0, eq), kv.substr(eq + 1));
        finish();
        return;
    }
    if (c.op == FOXAPI_OP_TX_PTT || c.op == FOXAPI_OP_TX_LATCH || c.op == FOXAPI_OP_TX_REMOTE_ARM) {
        // THE KEY: decided by the rules, for THIS session, in its place in
        // the queue (core/tx_key_rules.hpp); the Transmitter follows at the
        // end of the pass (txPass).
        const bool remote = (p.sessionFlags & FOXAPI_SESSION_REMOTE) != 0u;
        const cascade::core::TxKeySender snd{p.sessionId, remote, p.principal, fate == SessionFate::kOpen};
        const bool on = c.ival[0] != 0;
        // NO KEY WHILE AN OPEN IS PENDING (review of 0e95c7e1, F1): the board that is installed is about to be replaced, so a key given to it now would be a key given to
        // the transmitter that is being opened. A key DOWN request is refused as busy; PTT 0 / LATCH 0 (the safer direction) and the consent switch go through as ever.
        const bool keyDownWhileOpening = on && c.op != FOXAPI_OP_TX_REMOTE_ARM && engine_.txOpenPending_;
        cascade::core::TxKeyAnswer a;
        if (on && engine_.receiveOnly_) {
            // VEHICLE MODE (FOXAPP_OP_RECEIVE_ONLY): no way of keying, and no consent to a remote one, while the hold is on. The safer direction goes through.
            a.status = FOXAPI_DENIED;
            a.message = "held to receive only: nothing may key";
        } else if (keyDownWhileOpening) {
            a.status = FOXAPI_BUSY;
            a.message = "the transmitter is still opening";
        } else {
            a = c.op == FOXAPI_OP_TX_REMOTE_ARM
                    ? rules_.arm(snd, on, steadyMs())
                    : rules_.key(snd, c.op == FOXAPI_OP_TX_LATCH, on, engine_.transmitter_.haveSink(), steadyMs());
        }
        r.status = a.status;
        r.applied[0] = a.applied0;
        copyText(r.message, a.message.c_str());
        if (a.status == FOXAPI_OK && on && c.op != FOXAPI_OP_TX_REMOTE_ARM) {
            // A key granted: the TX thread's front-end stamp is the holder's
            // LAST HEARTBEAT (a grant, a PTT re-assertion included, is never
            // a heartbeat of its own - API 0.2), and a remote PTT buys the
            // Transmitter's own hold.
            if (remote) {
                engine_.transmitter_.keyRemote();
            } else {
                engine_.transmitter_.frontEndAliveAt(sessionsView_.find(p.sessionId).lastBeatMs);
            }
            keyOwner_.store(rules_.keyOwner(), std::memory_order_relaxed);
        }
        finish();
        return;
    }
    if (c.op == FOXAPP_OP_TX_PLUGIN_ARM) {
        // THE ARMING WINDOW IS A SESSION'S (stub campaign B13): it is opened for the sender, kept alive by the sender and lost with the sender - so it is applied HERE, where the
        // sender is known, and applyCommand refuses it. The key follows at the end of this pass (txPass), which reads the window the engine holds.
        const bool remote = (p.sessionFlags & FOXAPI_SESSION_REMOTE) != 0u;
        if (engine_.receiveOnly_ && c.ival[0] > 0) {   // vehicle mode: no plugin's arming window opens (closing one, and the page's "still here", go through)
            r.status = FOXAPI_DENIED;
            copyText(r.message, "not armed: held to receive only");
            finish();
            return;
        }
        const FoxCommandResult a = engine_.txPluginArmOp(p.sessionId, remote, fate == SessionFate::kOpen, c);
        r.status = a.status;
        r.flags = a.flags;
        r.applied[0] = a.applied[0];
        r.applied[1] = a.applied[1];
        std::memcpy(r.message, a.message, sizeof(r.message));
        r.message[sizeof(r.message) - 1] = '\0';
        finish();
        return;
    }
    // WHERE THE COMMAND CAME FROM, for the one op that must know (the store's install of a plugin from a site the user added: a REMOTE session
    // - the web page's own is one - may not fit one). Set for the length of the call and cleared after it; the pass is the only thread here.
    engine_.commandFromRemote_ = (p.sessionFlags & FOXAPI_SESSION_REMOTE) != 0u;
    // THE RADIO A COMMAND THAT NAMES NONE MEANS is the sending session's focus, resolved at the submit (p.radio; the first radio for a target of ALL).
    engine_.commandFocus_ = p.radio == FOXAPI_TARGET_ALL_RADIOS ? 1u : p.radio;
    // THE PERSON AT THE WINDOW AND THE TRANSMIT OPERATOR are the ones whose tunes can bring a held transmitter across (lane E20B, Engine::TxDial).
    const bool byHand = !outside || transmitOperator(p.internal, p.grants, p.sessionId);
    const Engine::TxDialCommand dial = byHand ? engine_.transmitDialBeforeCommand(c) : Engine::TxDialCommand{};
    const FoxCommandResult applied = engine_.applyCommand(c, p.longText);
    engine_.commandFocus_ = 1u;
    engine_.commandFromRemote_ = false;
    if (byHand) {
        engine_.transmitDialAfterCommand(c, p.radio == FOXAPI_TARGET_ALL_RADIOS ? 1u : p.radio, dial, applied.status == FOXAPI_OK || applied.status == FOXAPI_NO_CHANGE);
    }
    // A FREQUENCY AN OUTSIDE PROGRAM SET is remembered, so the TRANSMIT page can name it if transmit opens soon after (lane E20B).
    if (outside && (applied.status == FOXAPI_OK || applied.status == FOXAPI_NO_CHANGE)) {
        const char* who = p.internal == InternalKind::Cat ? "CAT" : p.internal == InternalKind::Tci ? "TCI" : p.internal == InternalKind::None ? "remote" : "web";
        engine_.noteOutsideCommand(c, p.radio == FOXAPI_TARGET_ALL_RADIOS ? 1u : p.radio, who);
    }
    // A SCAN AN OUTSIDE PROGRAM STARTED is remembered with who started it: endOutsideScan() stops it if transmit opens while it still runs.
    if (outside && applied.status == FOXAPI_OK && c.op == FOXAPI_OP_SCANNER_RUN && c.ival[0] != 0) {
        outsideScan_ = OutsideScan{true, p.internal, p.grants, p.sessionId, engine_.scanStartCount_};
    }
    r.status = applied.status;
    r.flags = applied.flags;
    r.applied[0] = applied.applied[0];
    r.applied[1] = applied.applied[1];
    std::memcpy(r.message, applied.message, sizeof(r.message));
    r.message[sizeof(r.message) - 1] = '\0';
    finish();
}

void ApiHostImpl::applyTestHook(const Pending& p, FoxCommandResult& r, const std::string& key,
                                const std::string& val) {
    (void)p;
    if (key == "test.stall") {
        // The control pass is busy this long (at most a second), so a test
        // can queue commands and change a session behind them first.
        std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(std::atoi(val.c_str()), 0, 1000)));
    } else if (key == "test.stallAfterPass") {
        stallAfterPassMs_ = std::clamp(std::atoi(val.c_str()), 0, 1000);
    } else if (key == "test.scheduleHint") {
        // Stands in for a plugin that predicts something (CascadeScheduleHint): "label|aosUnixMs|losUnixMs|freqHz|mode|bandwidthHz|maxElDeg", added to the hints
        // the engine lists; an empty value takes them all away. (The plugin side - the table's set_schedule_hint - is tests/test_plugin_schedule_hint.cpp's.)
        if (val.empty()) {
            engine_.pluginHints_.clear();
        } else {
            std::vector<std::string> f;
            std::size_t a = 0;
            while (true) {
                const std::size_t b = val.find('|', a);
                f.push_back(val.substr(a, b == std::string::npos ? std::string::npos : b - a));
                if (b == std::string::npos) { break; }
                a = b + 1;
            }
            if (f.size() >= 7) {
                cascade::core::PluginApiCore::HostScheduleHint h;
                h.plugin = "test.dll";
                h.hint.structSize = sizeof(h.hint);
                h.hint.id = static_cast<std::uint32_t>(engine_.pluginHints_.size() + 1);
                h.hint.kind = CASCADE_SCHEDULE_HINT_PASS;
                std::snprintf(h.hint.label, sizeof(h.hint.label), "%s", f[0].c_str());
                h.hint.aosUnixMs = std::strtoll(f[1].c_str(), nullptr, 10);
                h.hint.losUnixMs = std::strtoll(f[2].c_str(), nullptr, 10);
                h.hint.freqHz = std::strtod(f[3].c_str(), nullptr);
                h.hint.demodMode = static_cast<std::uint32_t>(std::strtoul(f[4].c_str(), nullptr, 10));
                h.hint.bandwidthHz = std::strtod(f[5].c_str(), nullptr);
                h.hint.maxElDeg = std::strtod(f[6].c_str(), nullptr);
                engine_.pluginHints_.push_back(h);
            }
        }
        ++engine_.scheduleVersion_;
    } else if (key == "test.scheduleClock") {
        // The timed recordings' clock (unix milliseconds), so a test sets the time and steps it without sleeping; 0 gives the system clock back.
        engine_.scheduleClockMs_.store(std::strtoll(val.c_str(), nullptr, 10), std::memory_order_relaxed);
    } else if (key == "test.openDelay") {
        openDelayMs_.store(std::clamp(std::atoi(val.c_str()), 0, 1000));
    } else if (key == "test.gather") {
        std::lock_guard<std::mutex> lk(queueMutex_);
        gatherFrom_ = submitted_;
        gather_ = static_cast<uint64_t>(std::clamp(std::atoi(val.c_str()), 1, 64));
    } else if (key == "test.resetKey") {
        // Test seam: the key rules as a fresh engine has them (no key, no
        // latch, no mark, no consent), so one engine can run many cases that
        // must each start clean (test_engine_api_merge).
        const std::int64_t pttTimeout = rules_.pttTimeoutMs();   // (the operator's setting is not part of the key's state)
        rules_ = cascade::core::TxKeyRules(timersFrom(opt_));
        rules_.setPttTimeoutMs(pttTimeout);
        keyOwner_.store(0);
        lastPassFaulted_ = false;
    } else if (key == "test.fault") {
        // A worker "dies": the receiver stops and the key opens, exactly as a
        // USB radio pulled mid-stream does (the fault latches until RUN 1).
        engine_.testFault_ = val;
        if (!val.empty()) {
            rules_.endKey("a fault stopped the engine", steadyMs());
            // The receiver stops by the one control path (RUN 0), as every
            // stop does; the key already ended above, with the fault's reason.
            (void)engine_.applyCommand(cascade::core::cmd::makeInt(FOXAPI_OP_RUN, 0));
        }
    } else if (key == "test.decoderLine") {
        // Stands in for a decoder's output: "plugin|text", as
        // pumpDecoderOutput appends it.
        const std::size_t bar = val.find('|');
        engine_.appendDecoderLine({val.substr(0, bar), bar == std::string::npos ? std::string() : val.substr(bar + 1)});
        engine_.decoderLog_.back().privateData = engine_.pluginIsPrivate(engine_.decoderLog_.back().plugin);   // as pumpDecoderOutput stamps it
        if (engine_.pluginApi_) {   // ...and feeds the event ring
            const cascade::core::DecodedLine& line = engine_.decoderLog_.back();
            engine_.pluginApi_->hostPostEvent(line.plugin, line.privateData, CASCADE_EVENT_KIND_TEXT, line.text, engine_.currentAbsoluteHz());
        }
        while (engine_.decoderLog_.size() > Engine::kDecoderLogMax) { engine_.decoderLog_.pop_front(); }
    } else if (key == "test.muteBy") {
        // Stands in for decoder plugins that mute the audio on their preset:
        // "name@hz;name@hz" - each a running, muting plugin with one preset at
        // that frequency (so tuning there mutes, by that name, in the next
        // pass). An empty value takes them all away: with none running, the
        // latch the pass keeps after a tune-away lets go.
        // A plugin with sound of its own (CASCADE_CAP_AUDIO_OUT, lane MU2) is marked ":sound" after its frequency ("name@hz:sound"); without it the plugin is a data decoder.
        engine_.muteStates_.clear();
        std::size_t a = 0;
        while (a < val.size()) {
            const std::size_t semi = val.find(';', a);
            const std::string one = val.substr(a, semi == std::string::npos ? std::string::npos : semi - a);
            const std::size_t at = one.find('@');
            if (at != std::string::npos) {
                cascade::core::MutePlugin m;
                m.name = one.substr(0, at);
                m.key = m.name + ".dll";  // a module's file name, as pluginKey gives one: not its name
                m.running = true;
                m.mutes = true;
                m.ownSound = one.find(":sound", at) != std::string::npos;
                cascade::core::MutePreset ps;
                ps.frequencyHz = std::atof(one.c_str() + at + 1);
                ps.label = m.name;
                m.presets.push_back(std::move(ps));
                engine_.muteStates_.push_back(std::move(m));
            }
            if (semi == std::string::npos) { break; }
            a = semi + 1;
        }
    } else if (key == "test.audioPlaying") {
        // Stands in for an audio-out plugin holding the speakers, or handing
        // them back (empty): "name|gaps|gapFrames", the counters optional.
        // PluginRunner::setPlayingForTest.
        const std::size_t b1 = val.find('|');
        const std::size_t b2 = b1 == std::string::npos ? b1 : val.find('|', b1 + 1);
        const std::uint64_t gaps = b1 == std::string::npos ? 0 : std::strtoull(val.c_str() + b1 + 1, nullptr, 10);
        const std::uint64_t gapFrames = b2 == std::string::npos ? 0 : std::strtoull(val.c_str() + b2 + 1, nullptr, 10);
        engine_.pluginRunner_.setPlayingForTest(val.substr(0, b1), gaps, gapFrames);
    } else if (key == "test.audioClose") {
        // The output stream dies under a healthy receiver (a USB sound card
        // re-enumerating - the case the audio watchdog exists for): the stream
        // is closed from under the engine, which notices within its second and
        // reopens it. Never while a worker is inside the device's open.
        if (!engine_.audioOpen_.inFlight()) { engine_.pipeline_.audio().close(); }
    } else if (key == "test.biasStandIn") {
        // Stands in for FOXSDR_FORCE_BIAS_KEY (a bounded run's census seam): "accept" or
        // "refuse" puts the stand-in bias tee in front of the key (while no real radio with
        // one is open) and "none" takes it away; either way it starts off. API 0.3 8.3.
        engine_.biasStandIn_ = val == "accept"   ? cascade::gui::BiasStandIn::Accept
                               : val == "refuse" ? cascade::gui::BiasStandIn::Refuse
                                                 : cascade::gui::BiasStandIn::None;
        engine_.biasStandInOn_ = false;
    } else if (key == "test.gainUnit") {
        // The open radio's gain stages read in this unit: "step" (the
        // hardware's own steps, an Airspy's) or "dB". The fake radio has only
        // decibels.
        for (cascade::source::GainInfo& g : engine_.deviceGainRanges_) {
            g.unit = val == "step" ? cascade::source::GainUnit::Steps : cascade::source::GainUnit::Decibels;
        }
    } else if (key == "test.statusLine") {
        // Stands in for whatever writes a status line: "key|text".
        const std::size_t bar = val.find('|');
        const std::string k = val.substr(0, bar);
        const std::string t = bar == std::string::npos ? std::string() : val.substr(bar + 1);
        if (k == "presetNote") { engine_.presetNote_ = t; }
        if (k == "recordNotice") { engine_.recordNotice_ = t; }
        if (k == "transmitError") { engine_.transmitError_ = t; }
        if (k == "audioHealth") { engine_.audioHealthNote_ = t; }
        if (k == "bookmarkNote") { engine_.bookmarkImportNote_ = t; }
        if (k == "bookmarkError") { engine_.bookmarkError_ = t; }
        if (k == "installReport") { engine_.installReport_ = t; }
        if (k == "installError") { engine_.installError_ = t; }
        if (k == "catalogStatus") { engine_.catalogStatus_ = t; }
        if (k == "addAllSummary") { engine_.addAllSummary_ = t; }
        if (k == "addAllFailed") { engine_.addAllFailed_ = t == "1"; }  // (the level of addAllSummary: 3 when set)
    } else if (key == "test.rds") {
        // Stands in for the RDS decoder's snapshot (API 0.3 8.4):
        // "flags;pi;pty;groups;errors;ps;radioText" - flags a word of S (synced),
        // P (PI valid), N (PS valid), T (TP) and A (TA); pi in hex; the radio text
        // is the rest of the value, so it may hold a ';'. An empty value hands
        // the decoder back to the real pipeline.
        engine_.testRdsOn_ = !val.empty();
        engine_.testRds_ = cascade::core::RdsSnapshot{};
        if (!val.empty()) {
            std::vector<std::string> f;
            std::size_t a = 0;
            for (int i = 0; i < 6; ++i) {
                const std::size_t semi = val.find(';', a);
                f.push_back(val.substr(a, semi == std::string::npos ? std::string::npos : semi - a));
                if (semi == std::string::npos) {
                    a = std::string::npos;
                    break;
                }
                a = semi + 1;
            }
            f.resize(6);
            cascade::core::RdsSnapshot& s = engine_.testRds_;
            s.synced = f[0].find('S') != std::string::npos;
            s.state.piValid = f[0].find('P') != std::string::npos;
            s.state.psValid = f[0].find('N') != std::string::npos;
            s.state.tp = f[0].find('T') != std::string::npos;
            s.state.ta = f[0].find('A') != std::string::npos;
            s.state.pi = static_cast<std::uint16_t>(std::strtoul(f[1].c_str(), nullptr, 16));
            s.state.pty = static_cast<std::uint8_t>(std::atoi(f[2].c_str()));
            s.state.groupsDecoded = static_cast<std::uint32_t>(std::strtoul(f[3].c_str(), nullptr, 10));
            s.state.blockErrors = static_cast<std::uint32_t>(std::strtoul(f[4].c_str(), nullptr, 10));
            s.state.ps = f[5];
            s.state.radioText = a == std::string::npos ? std::string() : val.substr(a);
        }
    } else if (key == "test.autoNotch") {
        // Stands in for the auto-notch's readout: a frequency in Hz (engaged
        // there), "searching" (no tone found), "searching:800" (no tone found,
        // while the pipeline's frequency still reads 800 - the last it had), or
        // empty (the real pipeline).
        const bool searching = val.rfind("searching", 0) == 0;
        engine_.testAutoNotchOn_ = !val.empty();
        engine_.testAutoNotchEngaged_ = !val.empty() && !searching;
        const std::size_t colon = val.find(':');
        engine_.testAutoNotchHz_ = searching ? (colon == std::string::npos ? 0.0 : std::atof(val.c_str() + colon + 1))
                                             : std::atof(val.c_str());
    } else if (key == "test.pilot") {
        // Stands in for the stereo decoder's pilot lock: "1" locked, "0" not, or
        // empty (the real pipeline).
        engine_.testPilotOn_ = !val.empty();
        engine_.testPilotLocked_ = val == "1";
    } else if (key == "test.bandPlanDir") {
        // The folder the band plans are read from (the shipped ones sit beside
        // cascade.exe, which no test executable is); the plan is loaded again
        // from it at once. Empty: the folder beside the executable.
        engine_.bandPlanDirForTest_ = val;
        engine_.loadBandPlan();
    } else if (key == "test.catalogue") {
        // Stands in for a fetched catalogue entry: "id|name|legal notice".
        cascade::core::PluginCatalogEntry e;
        const std::size_t a = val.find('|');
        const std::size_t b = a == std::string::npos ? a : val.find('|', a + 1);
        e.id = val.substr(0, a);
        e.name = a == std::string::npos ? std::string() : val.substr(a + 1, b - a - 1);
        e.legalNotice = b == std::string::npos ? std::string() : val.substr(b + 1);
        e.version = "1.0.0";
        engine_.catalog_.push_back(std::move(e));
        ++engine_.catalogSeq_;
    } else if (key == "test.bookmark") {
        // Stands in for an import: "name|hz|mode|bw|group", mode a
        // FOXAPI_DEMOD_* - a grouped bookmark, as an imported list makes.
        std::vector<std::string> f;
        std::size_t a = 0;
        while (true) {
            const std::size_t bar = val.find('|', a);
            f.push_back(val.substr(a, bar == std::string::npos ? std::string::npos : bar - a));
            if (bar == std::string::npos) { break; }
            a = bar + 1;
        }
        const int demod = f.size() == 5 ? std::atoi(f[2].c_str()) : 0;
        if (f.size() != 5 || demod < 1 || demod > 8) {
            r.status = FOXAPI_BAD_ARGUMENT;
            copyText(r.message, "test.bookmark is name|hz|mode|bw|group");
            return;
        }
        cascade::core::Bookmark b;
        b.name = f[0];
        b.freqHz = std::atof(f[1].c_str());
        b.mode = cascade::net::kDemodNames[demod];
        b.bandwidthHz = std::atof(f[3].c_str());
        b.group = f[4];
        engine_.freqMgr_.add(b);
        engine_.saveBookmarks();
    } else {
        r.status = FOXAPI_NOT_FOUND;
        copyText(r.message, "no such test hook");
    }
}

void ApiHostImpl::deliverResult(uint64_t sessionId, int saferKind, const FoxCommandResult& r) {
    std::shared_ptr<ApiSession> s;
    {
        std::lock_guard<std::mutex> lk(sessionsMutex_);
        auto it = sessions_.find(sessionId);
        if (it == sessions_.end()) { return; }  // closed meanwhile: nobody to tell
        s = it->second;
    }
    FoxCommandResult out = r;
    if (out.status != FOXAPI_OK) {
        out.flags |= FOXAPI_RESULT_REFUSED;
    } else {
        out.flags &= ~FOXAPI_RESULT_REFUSED;
    }
    std::lock_guard<std::mutex> lk(s->m);
    if (saferKind < 0) {
        // Bounded by FOXAPI_MAX_PENDING: the command counts until polled.
        if (!s->results.full()) { s->results.push_back(out); }
        return;
    }
    ApiSession::SaferSlot& slot = s->safer[static_cast<std::size_t>(saferKind)];
    if (slot.ticket != r.ticket) { return; }
    if (slot.copies > 0) { --slot.copies; }
    if (slot.read) {
        if (slot.copies == 0) { slot = ApiSession::SaferSlot{}; }
        return;
    }
    if (slot.inResults) {
        for (std::size_t i = 0; i < s->results.size(); ++i) {
            if (s->results.at(i).ticket == r.ticket) {
                s->results.at(i) = out;
                break;
            }
        }
    } else {
        if (!s->results.full()) { s->results.push_back(out); }
        slot.inResults = true;
    }
}

void ApiHostImpl::broadcast(FoxEvent e) {
    e.structSize = sizeof(e);
    e.unixMs = unixMs();
    for (auto& s : live_) {
        std::lock_guard<std::mutex> lk(s->m);
        if ((s->eventMask & FOXAPI_EVENT_MASK(e.kind)) == 0u) { continue; }
        if (s->events.full()) {
            s->events.pop_front();
            ++s->eventsDropped;
        }
        e.seq = ++s->eventSeq;
        s->events.push_back(e);
    }
}

void ApiHostImpl::beginPass() {
    noteKeyTouch();  // the pass itself (sessionGone, the key commands, txPass below) is the rules' one legitimate caller
    work_.clear();
    closedWork_.clear();
    {
        std::unique_lock<std::mutex> lk(queueMutex_);
        if (gather_ > 0) {
            // Test seam (test.gather): this pass takes the queue only once
            // `gather_` more commands have been submitted (at most 2 s).
            const uint64_t want = gatherFrom_ + gather_;
            queueCv_.wait_for(lk, std::chrono::seconds(2), [this, want] { return submitted_ >= want; });
            gather_ = 0;
        }
        work_.swap(queue_);
        closedWork_.swap(closedSessions_);
    }
    refreshLive();
    // Sessions closed or detached since the last pass are dealt with FIRST,
    // before any command is applied (the reference engine's round-3 rule):
    // any key or consent they held goes now, nothing they queued can act for
    // them, and only the safer commands they left are applied.
    for (uint64_t id : closedWork_) {
        rules_.sessionGone(id, sessionFate(id) == SessionFate::kDetached, steadyMs());
        if (id == quietPageSession_) { engine_.forgetQuietPage(); quietPageSession_ = 0; }   // the window is gone
    }
    for (const Pending& p : work_) {
        if (p.cmd.op == FOXAPP_OP_QUIET_PAGE_PLUGIN) { quietPageSession_ = p.sessionId; }
        apply(p);
    }
    reapDetached(closedWork_);
    expireTokens();
    txPass();
    if (opt_.testHooks) {
        const std::string ks = keyStateText();
        std::lock_guard<std::mutex> lk(keyStateMutex_);
        keyState_ = ks;
    }
}

// THE INTERNAL TIER (stage 5a), at the place the web remote's and CAT's pull has always had in the pass: after the local queue, the API
// queue (beginPass) and the inputs, before the plugins' requests and the scanner. The web session's commands first, then the CAT
// connections', each session's in the order it submitted them - the pull's own order (web, then CAT). It is the table's one `apply`:
// the same range checks, the same key rules, the same Engine::applyCommand as every session's, so what the internal tier adds is WHEN
// (after the operator at the machine), nothing else.
//
// THE KEY DRIVE RUNS AGAIN - THE SECOND KEY DRIVE. txPass sits at the end of beginPass, before this phase; the old pull released a PTT 0
// itself (the retired webRemotePtt told the Transmitter at once), while the table's way is to decide in the rules and let txPass drive the
// Transmitter. Without this second drive a browser's PTT 0 would keep the radio keyed until the NEXT pass - the browser's release is the
// one that must not wait (API 0.2: PTT 0 releases now), and a pass is up to 16 ms of carrier nobody asked for. The drive is idempotent
// (the rules' clocks and the Transmitter's tick are levels), so it runs only when the tier had something to apply.
// (tests/test_remote_control_pull.cpp A5 holds it - the Transmitter let go after ONE pump - and is red with this call removed.)
void ApiHostImpl::applyTail() {
    noteKeyTouch();
    tailPhases_.fetch_add(1, std::memory_order_relaxed);
    tailWork_.clear();
    {
        std::lock_guard<std::mutex> lk(queueMutex_);
        if (tailQueue_.empty()) { return; }
        tailWork_.swap(tailQueue_);
    }
    for (const InternalKind kind : {InternalKind::Web, InternalKind::WebListener, InternalKind::Cat, InternalKind::Tci, InternalKind::Udp}) {
        for (const Pending& p : tailWork_) {
            if (p.internal == kind) { apply(p); }
        }
    }
    tailWork_.clear();
    txPass();
}

// Once a pass, after the commands: the rules' clocks (the hold, the latch's
// deadline, every key holder's and consenter's keep-alive), then the
// Transmitter driven from what they decided and ticked - the control stamp
// its TX thread watches - and, if the Transmitter let go by itself (a fault,
// its own dead-man's handle, a radio that would not key), the rules told.
void ApiHostImpl::txPass() {
    const std::int64_t now = steadyMs();
    cascade::core::Transmitter& tx = engine_.transmitter_;
    const bool faulted = engine_.pipeline_.faulted() || !engine_.testFault_.empty();
    if (faulted && !lastPassFaulted_) {
        rules_.endKey("a fault stopped the engine", now);
        engine_.txPluginEnd("a fault stopped the engine");   // (a plugin's key and window too: stub campaign B13)
    }
    lastPassFaulted_ = faulted;
    // THE PC WENT TO SLEEP (lane E14, 2026-11-30): the sink was stopped on the notice's own thread (Transmitter::cutForSleep); here the rules let go of
    // what they still hold, BEFORE anything below can drive the transmitter from them. Taking the cut is also what lets keys be made again once awake.
    if (tx.takeSleepCut()) {
        rules_.endKeyNeedingRelease(cascade::core::Transmitter::sleepReason(), now);
        engine_.txPluginEnd(cascade::core::Transmitter::sleepReason());
    }
    rules_.tick(now, sessionsView_);
    // Drive: the latch and a local PTT's hold are levels; a remote PTT's hold
    // was bought when it was applied (keyRemote) and is dropped here the
    // moment the rules end it.
    const bool keyed = rules_.keyed();
    const bool remoteOwner = keyed && rules_.ownerRemote();
    tx.setLatched(rules_.latched());
    tx.setPttHeld(keyed && !remoteOwner && rules_.holding());
    if (!(remoteOwner && rules_.holding())) {
        tx.releaseRemote(rules_.unkeyReason().empty() ? "the remote let go" : rules_.unkeyReason().c_str());
    }
    // THE PLUGIN'S KEY (stub campaign B13, engine_tx_plugin.cpp): decided HERE, in master's frame order - the hands' levels above, THEN the plugin's request, THEN the tick that acts
    // on all of them, THEN what the tick did. The engine holds the grant and the window; what it asks of the table's host is the window's LEASE, the one thing only the host knows:
    // whether the session that opened it is still open and still beating.
    {
        TxPluginLease lease;
        // The owner is read ONCE (an atomic: a thread that closed the window beside the pass - a test's direct applyCommand - may zero it between a test and a use; the one
        // value read is then either the owner or none, and a session that is gone is a lost lease, the safe answer).
        const std::uint64_t armOwner = engine_.txArmOwner_.load(std::memory_order_seq_cst);
        if (armOwner != 0) {
            const cascade::core::TxKeyRules::Liveness l = sessionsView_.find(armOwner);
            lease.sessionPresent = l.present;
            lease.sessionRemote = l.remote;
            lease.beatAgeMs = now - l.lastBeatMs;
        }
        engine_.txPluginStep(lease);
    }
    // THE TRANSMITTER IS ON THE DIAL BEFORE THE TICK THAT CAN KEY IT (the owner's decision of 2026-11-02, docs/engine-stage4.md 6.31). The transmit frequency is frozen from
    // key-down, and the engine brings the transmitter onto the dial once a pass, at the END of it (pumpPublish) - after this tick. A batch that moves the dial and presses
    // the key (a web client's two messages in one tick, a script) would otherwise key the radio while the transmitter was still on the dial's previous place, and the freeze
    // would hold it there for the whole transmission: a carrier on a frequency nobody chose. A no-op unless the dial has moved; held, silently, once the radio is keyed.
    endOutsideScan();   // (lane E20B: before the transmitter follows the dial)
    engine_.followTransmitFrequency();
    tx.tick();
    engine_.txPluginAfterTick();
    if (rules_.keyed() && !tx.pttHeld() && !tx.latched() && !tx.remoteKeyed()) {
        std::string why = tx.lastAutoUnkeyReason();
        if (why.empty()) {
            const std::string err = tx.lastError();
            why = err.empty() ? std::string("the transmitter stopped on its own") : "the radio would not key: " + err;
        }
        // (A key the sleep took, or one pressed into it, is not one a still-held PTT may resume.) NOR IS ONE THE TRANSMITTER ENDED BECAUSE THE MICROPHONE WENT SILENT OR THE
        // RADIO REFUSED A POWER CHANGE (lane E44): the window sends TX_PTT 1 on every frame while the key is down, so a plain endKey let the next frame press it again and the
        // carrier came back - cut hard, keyed, cut, for as long as the hand stayed down - at the old power. The PTT stays refused until that session lets go.
        if (tx.sleeping() || why == cascade::core::Transmitter::sleepReason() || why == cascade::core::Transmitter::micStoppedReason() ||
            why == cascade::core::Transmitter::powerRefusedReason()) {
            rules_.endKeyNeedingRelease(why, now);
        } else {
            rules_.endKey(why, now);
        }
    }
    keyOwner_.store(rules_.keyOwner(), std::memory_order_relaxed);
    publishOutsideGate();
    for (const std::string& why : rules_.takeUnkeyEvents()) {
        FoxEvent e{};
        e.kind = FOXAPI_EVENT_TX_UNKEYED;
        copyText(e.text, why.c_str());
        broadcast(e);
    }
    // FOXAPI_RX_TX_LATCH_RELEASE_FIRST, per session (it may trail the
    // snapshot by this pass).
    for (const auto& s : live_) { s->releaseFirst.store(rules_.releaseFirst(s->principal, s->id)); }
    localMarked_.store(rules_.marked("local"), std::memory_order_relaxed);
}

std::string ApiHostImpl::keyStateText() const {
    return rules_.stateText() + " running=" + std::to_string(engine_.pipeline_.running() ? 1 : 0) +
           " tx=" + std::to_string(engine_.transmitter_.haveSink() ? 1 : 0);
}

void ApiHostImpl::publishNodeSpectra() {
    const auto& spectra = engine_.patchSpectra_;
    bool changedSet = spectra.size() != nodeSpectraLast_.size();
    if (!changedSet) {
        for (const auto& e : spectra) {
            if (nodeSpectraLast_.count(e.first) == 0) {
                changedSet = true;
                break;
            }
        }
    }
    if (changedSet) {
        std::lock_guard<std::mutex> lk(nodeSpectraMutex_);
        for (auto it = nodeSpectra_.begin(); it != nodeSpectra_.end();) {
            it = spectra.count(it->first) == 0 ? nodeSpectra_.erase(it) : std::next(it);
        }
        for (auto it = nodeSpectraLast_.begin(); it != nodeSpectraLast_.end();) {
            it = spectra.count(it->first) == 0 ? nodeSpectraLast_.erase(it) : std::next(it);
        }
        for (const auto& e : spectra) {
            if (nodeSpectra_.count(e.first) == 0) {
                nodeSpectra_[e.first] = std::make_shared<SpectrumRing>();
                nodeSpectraLast_[e.first] = 0;
            }
        }
    }
    for (const auto& e : spectra) {
        uint64_t& last = nodeSpectraLast_[e.first];
        if (e.second.seq == last || e.second.db.empty()) { continue; }
        last = e.second.seq;
        std::shared_ptr<SpectrumRing> ring;
        {
            std::lock_guard<std::mutex> lk(nodeSpectraMutex_);
            ring = nodeSpectra_[e.first];
        }
        double centre = 0.0, span = 0.0;
        const auto r = engine_.patchRadios_.find(e.first);
        if (r != engine_.patchRadios_.end()) {
            centre = r->second->centreHz();
            span = r->second->rateHz();
        }
        ring->publish(e.second.db.data(), e.second.db.size(), centre, span, unixMs());
    }
}

void ApiHostImpl::endPass() {
    // THE SPECTRUM, copied from the pipeline's newest frame into the ring
    // interfaces read without a lock (one lock of the pipeline's frame slot a
    // pass - the lock the window took once a frame before stage 4).
    if (engine_.pipeline_.getLatestFrame(frame_) && !frame_.dbBins.empty()) {
        cascade::source::IqSource& src = engine_.pipeline_.activeSource();
        WireA::of(engine_).displayFrame(0, frame_.dbBins, src.centerFrequencyHz(), src.sampleRateHz(), engine_.clockS());   // wire-a: the display chain and the waterfall history
        spectrum_.publish(frame_.dbBins.data(), frame_.dbBins.size(), src.centerFrequencyHz(), src.sampleRateHz(),
                          unixMs());
    }
    // THE OTHER RADIOS' SPECTRA (stage 4), each into its own ring: the radio's newest frame, as the first radio's goes into spectrum_.
    for (std::size_t slot = 1; slot < kMaxReceivers; ++slot) {
        const std::unique_ptr<Receiver>& rcv = engine_.receivers_[slot];
        if (!rcv) { continue; }
        // A scratch frame of the radio's own: getLatestFrame answers "is there one newer than the one I hold", and each pipeline counts its frames from 1.
        cascade::core::SpectrumFrame& mine = radioFrames_[slot];
        if (rcv->pipeline_.getLatestFrame(mine) && !mine.dbBins.empty()) {
            cascade::source::IqSource& src = rcv->pipeline_.activeSource();
            WireA::of(engine_).displayFrame(slot, mine.dbBins, src.centerFrequencyHz(), src.sampleRateHz(), engine_.clockS());   // wire-a
            radioRingForPass(slot).publish(mine.dbBins.data(), mine.dbBins.size(), src.centerFrequencyHz(), src.sampleRateHz(), unixMs());
        }
    }
    // API 0.3: THE PATCH RADIOS' SPECTRA, each into its own ring (a ring is
    // made only when a node's radio first appears, and dropped with it).
    publishNodeSpectra();
    // Results go out only now, AFTER the state they describe has been
    // published, and in TICKET order per session (a merged safer command is
    // applied in the place of its LAST send). std::sort on (session, ticket,
    // order) is stable by construction and allocates nothing.
    std::sort(outbox_.begin(), outbox_.end(), [](const Outgoing& x, const Outgoing& y) {
        if (x.sessionId != y.sessionId) { return x.sessionId < y.sessionId; }
        if (x.result.ticket != y.result.ticket) { return x.result.ticket < y.result.ticket; }
        return x.order < y.order;
    });
    for (const Outgoing& o : outbox_) { deliverResult(o.sessionId, o.saferKind, o.result); }
    outbox_.clear();
    // Events: which groups the pass's publish moved, and a fault.
    cascade::core::PublishedState ps;
    if (engine_.receiverSnapshot_->read(ps)) {
        const std::uint64_t seqs[7] = {ps.rx.tuneSeq, ps.rx.modeSeq, ps.rx.deviceSeq, ps.rx.audioSeq,
                                       ps.rx.displaySeq, ps.rx.txSeq, ps.rx.listSeq};
        if (haveLastSeqs_) {
            uint32_t moved = 0;
            for (int i = 0; i < 7; ++i) {
                if (seqs[i] != lastSeqs_[i]) { moved |= 1u << i; }
            }
            if (moved != 0u) {
                FoxEvent e{};
                e.kind = FOXAPI_EVENT_STATE;
                e.value[0] = moved;
                broadcast(e);
            }
        }
        std::copy(seqs, seqs + 7, lastSeqs_);
        haveLastSeqs_ = true;
        const bool faulted = (ps.rx.flags & FOXAPI_RX_FAULTED) != 0u;
        if (faulted && !lastFaulted_) {
            FoxEvent e{};
            e.kind = FOXAPI_EVENT_FAULT;
            copyText(e.text, ps.rx.faultMessage);
            broadcast(e);
        }
        lastFaulted_ = faulted;
    }
    // API 0.3: FOXAPI_EVENT_PATCH - the graph, its epoch or whether it runs
    // moved in this pass (from the list block the pass published).
    if (const ApiListBlock* b = engine_.apiLists_.get()) {
        if (havePatch_ && (b->patchVersion != lastPatchVersion_ || b->patchEpoch != lastPatchEpoch_ ||
                           b->patchRunning != lastPatchRunning_)) {
            FoxEvent e{};
            e.kind = FOXAPI_EVENT_PATCH;
            e.value[0] = static_cast<double>(b->patchEpoch);
            e.value[1] = b->patchRunning ? 1.0 : 0.0;
            broadcast(e);
        }
        havePatch_ = true;
        lastPatchVersion_ = b->patchVersion;
        lastPatchEpoch_ = b->patchEpoch;
        lastPatchRunning_ = b->patchRunning;
    }
    // API 0.3 8.12 (part 3): FOXAPI_EVENT_DECODER_IMAGE - a patch decoder's newest picture changed in this pass. The set
    // that holds it was handed over before (Engine::publishApiLists), so an interface that is told can read.
    if (!pendingImages_.empty()) {
        for (const PendingImage& p : pendingImages_) {
            FoxEvent e{};
            e.kind = FOXAPI_EVENT_DECODER_IMAGE;
            e.target = static_cast<uint32_t>(p.node);
            e.value[0] = static_cast<double>(p.id);
            e.value[1] = 1.0;  // a PATCH decoder (the node); the receiver's own plugins' pictures are the host process's
            copyText(e.text, p.caption);
            broadcast(e);
        }
        pendingImages_.clear();
    }
    // API 0.3 8.14: FOXAPI_EVENT_PRESET_APPLIED - a plugin's preset was applied in this pass (or since the last endPass, for
    // an application made between passes). The state it changed is in the publish above, so an interface that is told reads it.
    if (!pendingPresets_.empty()) {
        for (const auto& [file, flags] : pendingPresets_) {
            FoxEvent e{};
            e.kind = FOXAPI_EVENT_PRESET_APPLIED;
            // value[0]: the preset's CASCADE_PRESET_* flags (stub campaign B5), which decide whether the shared Decoder output window opens beside
            // a module's own window (CASCADE_PRESET_SHOW_TEXT_OUTPUT). 0 for a preset that sets none.
            e.value[0] = static_cast<double>(flags);
            copyText(e.text, file.c_str());
            broadcast(e);
        }
        pendingPresets_.clear();
    }
    // API 0.3 8.7: FOXAPI_EVENT_MUTE_TUNE_AWAY - the receiver tuned off its muting plugins' presets while they
    // were still running (armed by Engine::updateAudioMute, which runs after the pass's publish). Broadcast HERE,
    // after the publish that shows the held mute, so MUTE_CAUSES already names them when this arrives.
    if (pendingMuteTuneAway_ >= 0) {
        FoxEvent e{};
        e.kind = FOXAPI_EVENT_MUTE_TUNE_AWAY;
        e.value[0] = static_cast<double>(pendingMuteTuneAway_);
        pendingMuteTuneAway_ = -1;
        broadcast(e);
    }
    // read_audio (stage 5a): the ring is topped up while somebody listens.
    feedAudioFromPass();
    if (stallAfterPassMs_ > 0) {  // test seam: test.stallAfterPass
        const int ms = stallAfterPassMs_;
        stallAfterPassMs_ = 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
}

int32_t ApiHostImpl::readList(const ApiSession* s, uint32_t list, uint32_t index, FoxListItem* out, uint32_t radio) {
    if (out != nullptr && out->structSize < FOXAPI_MIN_LIST_ITEM) { return FOXAPI_BAD_ARGUMENT; }
    const bool local = (s->flags & FOXAPI_SESSION_LOCAL) != 0u;
    std::shared_ptr<const ApiListBlock> b;
    {
        std::lock_guard<std::mutex> lk(listsMutex_);
        b = lists_;
    }
    if (b == nullptr) { b = std::make_shared<const ApiListBlock>(); }
    // THE FOUR LISTS THAT DESCRIBE ONE RADIO follow the radio asked for (read_radio_list) or, with none named, the session's focus (read_list): radio 1's are the block's own
    // fields, another radio's are copied over them into a block of this read's own, so that the one switch below serves every radio.
    if (list == FOXAPI_LIST_GAINS || list == FOXAPI_LIST_ANTENNAS || list == FOXAPI_LIST_SAMPLE_RATES || list == FOXAPI_LIST_DECODERS) {
        if (radio == 0u) { radio = s->focus.load(std::memory_order_acquire); }
        if (!engine_.receiverLive(radio)) { return FOXAPI_NO_DEVICE; }
        if (radio != 1u) {
            if (radio < 2u || radio > ApiListBlock::kRadios || !b->radios[radio - 1u].present) { return FOXAPI_NO_DEVICE; }
            const ApiListBlock::RadioLists& rl = b->radios[radio - 1u];
            auto view = std::make_shared<ApiListBlock>();
            view->rates = rl.rates;
            view->rateLabels = rl.rateLabels;
            view->rateHz = rl.rateHz;
            view->gains = rl.gains;
            view->antennas = rl.antennas;
            view->antenna = rl.antenna;
            view->decoders = rl.decoders;
            b = std::move(view);
        }
    }
    FoxListItem it{};
    it.structSize = sizeof(it);
    it.list = list;
    it.index = index;
    int32_t count = 0;
    const auto want = [&](std::size_t n) {
        count = static_cast<int32_t>(n);
        return static_cast<std::size_t>(index) < n;
    };
    switch (list) {
        case FOXAPI_LIST_MODES:
            // value[0]: FOXAPI_DEMOD_*; value[1]: the mode's default bandwidth.
            if (want(8)) {
                it.id = cascade::gui::abiDemodForModeIndex(static_cast<int>(index));
                it.value[0] = static_cast<double>(it.id);
                it.value[1] = cascade::gui::kBwHz[cascade::gui::kModeDefaultBw[index]];
                copyText(it.name, cascade::gui::kModeNames[index]);
                if (static_cast<uint32_t>(it.id) == b->mode) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        case FOXAPI_LIST_BANDWIDTHS:
            if (want(static_cast<std::size_t>(cascade::gui::kBwCount))) {
                it.value[0] = cascade::gui::kBwHz[index];
                char label[32];
                cascade::gui::formatBandwidth(it.value[0], label, sizeof(label));
                copyText(it.name, label);
                if (it.value[0] == b->bandwidthHz) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        case FOXAPI_LIST_DEVICES:
            if (want(b->devices.size())) {
                const auto& d = b->devices[index];
                it.id = index + 1u;
                copyText(it.name, d.label.c_str());
                copyText(it.detail, d.id.c_str());
                if (d.active) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        case FOXAPI_LIST_SAMPLE_RATES:
            if (want(b->rates.size())) {
                it.value[0] = b->rates[index];
                // 0.3 (8.10): the caption the Rate combo letters the row with ("2.400 MS/s").
                if (index < b->rateLabels.size()) { copyText(it.detail, b->rateLabels[index].c_str()); }
                if (it.value[0] == b->rateHz) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        case FOXAPI_LIST_GAINS:
            if (want(b->gains.size())) {
                const auto& g = b->gains[index];
                copyText(it.name, g.name.c_str());
                copyText(it.detail, g.unit);  // 0.3: "dB" or "step" (docs/api-0.3-additions.md 5.1)
                it.value[0] = g.minDb;
                it.value[1] = g.maxDb;
                it.value[2] = g.stepDb;
                it.value[3] = g.currentDb;
                if (g.agc) { it.flags |= FOXAPI_ITEM_AGC; }  // 0.3 (8.3): its own AGC is driving it
            }
            break;
        case FOXAPI_LIST_ANTENNAS:
            if (want(b->antennas.size())) {
                copyText(it.name, b->antennas[index].c_str());
                if (b->antennas[index] == b->antenna) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        case FOXAPI_LIST_BOOKMARKS: {
            // The default block (no publish yet, or a rebuilt host) has no
            // bookmarks pointer: test it BEFORE dereferencing (a reference
            // bound through a null shared_ptr is undefined behaviour, and
            // aborts a standard library built with assertions).
            if (want(b->bookmarks ? b->bookmarks->size() : 0)) {
                const cascade::core::Bookmark& bm = (*b->bookmarks)[index];
                it.id = bm.id;
                copyText(it.name, bm.name.c_str());
                copyText(it.detail, bm.group.c_str());
                it.value[0] = bm.freqHz;
                it.value[1] = static_cast<double>(cascade::core::cmd::foxDemodFromName(bm.mode.c_str()));
                it.value[2] = bm.bandwidthHz;
                it.value[3] = bm.heardSeconds;  // 0.3 (9.6): the Airband monitor's "which ones are busy" figure
                if (bm.favourite) { it.flags |= FOXAPI_ITEM_FAVOURITE; }
                if (bm.scan) { it.flags |= FOXAPI_ITEM_TICKED; }
            }
            break;
        }
        case FOXAPI_LIST_BOOKMARK_GROUPS: {
            // Named groups, sorted by name, with their counts (the bookmarks
            // are sorted by frequency, so the groups are gathered here).
            std::map<std::string, int> groups;
            if (b->bookmarks) {
                for (const cascade::core::Bookmark& bm : *b->bookmarks) {
                    if (!bm.group.empty()) { ++groups[bm.group]; }
                }
            }
            if (want(groups.size())) {
                auto g = std::next(groups.begin(), static_cast<std::ptrdiff_t>(index));
                copyText(it.name, g->first.c_str());
                it.value[0] = g->second;
            }
            break;
        }
        case FOXAPI_LIST_AUDIO_DEVICES:
            if (want(b->audioDevices.size())) {
                const auto& a = b->audioDevices[index];
                it.id = index + 1u;
                it.value[0] = static_cast<double>(a.index);
                copyText(it.name, a.name.c_str());
                copyText(it.detail, std::to_string(a.index).c_str());
                if (a.active) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        case FOXAPI_LIST_PLUGINS:
            if (want(b->plugins.size())) {
                const auto& p = b->plugins[index];
                it.id = index + 1u;
                copyText(it.name, p.name.empty() ? p.fileName.c_str() : p.name.c_str());
                copyText(it.detail, p.fileName.c_str());
                // 0.3 (8.7): the capability word as the plugin declared it (a refused file's is empty or, for a
                // duplicate, kept), and the three states a window draws a plugin's row from.
                it.value[0] = static_cast<double>(p.capabilities);
                // 0.3 (8.8): the module file's size (measured by the engine) and its newest notice's level.
                it.value[1] = static_cast<double>(p.sizeBytes);
                it.value[2] = static_cast<double>(p.noticeLevel);
                // 0.3 (8.8, stub campaign B2): how the plugin runs - bits 0-1 AUTO/ALWAYS/STOPPED, bit 2 asleep.
                it.value[3] = static_cast<double>(p.runWord);
                if (p.loaded) { it.flags |= FOXAPI_ITEM_ACTIVE; }
                if (p.stopped) { it.flags |= FOXAPI_ITEM_STOPPED; }
                if (p.tuneAllowed) { it.flags |= FOXAPI_ITEM_TUNE_ALLOWED; }
                if (p.settingsAllowed) { it.flags |= FOXAPI_ITEM_SETTINGS_ALLOWED; }
                if (p.matched) { it.flags |= FOXAPI_ITEM_MATCHED; }
                if (p.askedSettings) { it.flags |= FOXAPI_ITEM_ASKED_SETTINGS; }
                if (p.digestMismatch) { it.flags |= FOXAPI_ITEM_DIGEST_MISMATCH; }
            }
            break;
        // ---- the 0.2 lists step 1 left out ----------------------------------
        case FOXAPI_LIST_DECODERS:
            if (want(b->decoders.size())) {
                const auto& d = b->decoders[index];
                it.id = index + 1u;
                copyText(it.name, d.name.c_str());
                cascade::core::copyListSentence(it.detail, d.status.c_str());
                it.value[0] = static_cast<double>(d.radio);   // multi-radio stage 6: the radio the plugin runs on
                it.value[1] = d.wantRateHz;                   // lane E36: the rate it needs, for a rate mismatch (0 otherwise)
                it.value[2] = static_cast<double>(d.idleKind);   // lane E36: the runner's reason as a number (0 running)
                if (d.running) { it.flags |= FOXAPI_ITEM_ACTIVE; }
                if (d.fed) { it.flags |= FOXAPI_ITEM_FED; }
                if (d.mutes) { it.flags |= FOXAPI_ITEM_MUTES; }  // 0.3 (8.7)
            }
            break;
        case FOXAPI_LIST_CATALOGUE:
            if (want(b->store.size())) {
                const auto& e = b->store[index];
                it.id = index + 1u;
                copyText(it.name, e.name.c_str());
                copyText(it.detail, e.id.c_str());
                // 0.3 (8.9): the ABI the entry's build declares, the size of the build for this machine as the
                // catalogue states it (0: not stated), and whether a build for this machine exists at all.
                it.value[0] = static_cast<double>(e.abiVersion);
                it.value[1] = static_cast<double>(e.sizeBytes);
                if (e.installed) { it.flags |= FOXAPI_ITEM_INSTALLED; }
                if (e.compatible) { it.flags |= FOXAPI_ITEM_COMPATIBLE; }
                if (e.buildHere) { it.flags |= FOXAPI_ITEM_BUILD_HERE; }
            }
            break;
        case FOXAPI_LIST_TX_DEVICES:
            // The transmitter this engine opens is a Pluto by address: ONE
            // entry, the address TX_OPEN will be given.
            if (want(1)) {
                it.id = 1;
                copyText(it.name, "ADALM-Pluto");
                // The address is the transmitter's, on this machine's network: the same value as fact.transmit.args, which is LOCAL only, and every other list
                // that names something of this machine's blanks it for a REMOTE session (deep review of engine/stage4, batch A; docs/api-0.3-additions.md 5.2).
                if (local) { copyText(it.detail, b->txArgs.c_str()); }
                if (b->txOpen) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        case FOXAPI_LIST_MARKERS:
            if (want(b->markers.size())) {
                const auto& m = b->markers[index];
                it.id = m.id;
                copyText(it.name, m.label.c_str());
                copyText(it.detail, m.plugin.c_str());
                it.value[0] = m.freqHz;
                it.value[1] = m.widthHz;
                it.value[2] = m.colourRgba;
                // 0.3 (8.7): the kind of mark and its two drawing flags.
                if (m.span) { it.flags |= FOXAPI_ITEM_SPAN; }
                if (m.dashed) { it.flags |= FOXAPI_ITEM_DASHED; }
                if (m.spectrumOnly) { it.flags |= FOXAPI_ITEM_SPECTRUM_ONLY; }
            }
            break;
        case FOXAPI_LIST_BAND_PLAN:
            if (want(b->bandPlan.size())) {
                const auto& e = b->bandPlan[index];
                copyText(it.name, e.name.c_str());
                copyText(it.detail, e.service.c_str());
                it.value[0] = e.startHz;
                it.value[1] = e.endHz;
                it.value[2] = e.colourRgba;
            }
            break;
        case FOXAPI_LIST_PRESETS:
            if (want(b->presets ? b->presets->size() : 0)) {
                const auto& pr = (*b->presets)[index];
                it.id = pr.index;
                copyText(it.name, pr.label.c_str());
                copyText(it.detail, pr.plugin.c_str());
                it.value[0] = pr.freqHz;
                it.value[1] = pr.demodMode;
                it.value[2] = pr.bandwidthHz;
                it.value[3] = pr.rateHz;   // 0.3 (9.9): the preset's own sample rate, for the patch's blueprints; 0 = none named
                if (pr.deviceCentre) { it.flags |= FOXAPI_ITEM_DEVICE_CENTRE; }  // 0.3 (8.7)
            }
            break;
        case FOXAPI_LIST_USER_PRESETS:
            if (want(b->userPresets.size())) {
                const auto& pr = b->userPresets[index];
                it.id = pr.index + 1u;
                copyText(it.name, pr.label.c_str());
                copyText(it.detail, pr.plugin.c_str());
                it.value[0] = pr.freqHz;
                it.value[1] = pr.demodMode;
                it.value[2] = pr.bandwidthHz;
            }
            break;
        case FOXAPI_LIST_DEVICE_OPTIONS:
            if (want(b->deviceOptions.size())) {
                copyText(it.name, b->deviceOptions[index].first.c_str());
                if (b->deviceOptions[index].second) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        case FOXAPI_LIST_SERIAL_PORTS:
            if (want(b->serialPorts.size())) { copyText(it.name, b->serialPorts[index].c_str()); }
            break;
        // ---- API 0.3 (docs/api-0.3-additions.md) ------------------------------
        case FOXAPI_LIST_STATUS_LINES: {
            std::size_t n = 0;
            for (const auto& l : b->statusLines) { n += l.text.empty() ? 0 : 1; }
            if (want(n)) {
                std::size_t k = 0;
                for (const auto& l : b->statusLines) {
                    if (l.text.empty()) { continue; }
                    if (k++ == index) {
                        copyText(it.name, l.key);
                        cascade::core::copyListSentence(it.detail, l.text.c_str());
                        it.value[0] = l.level;
                        break;
                    }
                }
            }
            break;
        }
        case FOXAPI_LIST_CONVERTERS:
            if (want(b->converters.size())) {
                const auto& c = b->converters[index];
                // A radio key names a device on this machine: LOCAL only.
                if (local) { copyText(it.detail, c.radioKey.c_str()); }
                it.value[0] = c.mode;
                it.value[1] = c.loHz;
                it.value[2] = c.inverted ? 1.0 : 0.0;
                // 0.3 (8.3), the open radio's entry: the radio's own centre
                // readback, LIVE from the pass's atomic (a retune rebuilds no block).
                if (c.radioCentre != nullptr) { it.value[3] = c.radioCentre->load(std::memory_order_relaxed); }
                if (c.active) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        case FOXAPI_LIST_GAIN_MODES:
        case FOXAPI_LIST_DECIMATIONS: {
            const auto& v = list == FOXAPI_LIST_GAIN_MODES ? b->gainModes : b->decimations;
            if (want(v.size())) {
                copyText(it.name, v[index].name.c_str());
                it.value[0] = v[index].value;
                it.value[1] = v[index].value2;
                if (v[index].active) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        }
        case FOXAPI_LIST_PATCH_NODES:
            if (want(b->patchNodes.size())) {
                const auto& n = b->patchNodes[index];
                it.id = n.id;
                copyText(it.name, n.name.c_str());
                copyText(it.detail, n.kind);
                it.value[0] = n.x;
                it.value[1] = n.y;
                it.value[2] = n.freqHz;
                it.value[3] = n.rateHz;
                if (n.on) { it.flags |= FOXAPI_ITEM_ACTIVE; }
                if (n.refused) { it.flags |= FOXAPI_ITEM_REFUSED; }
                if (n.fault) { it.flags |= FOXAPI_ITEM_FAULT; }
            }
            break;
        case FOXAPI_LIST_PATCH_WIRES:
            if (want(b->patchWires.size())) {
                const auto& w = b->patchWires[index];
                it.id = index + 1u;
                it.value[0] = static_cast<double>(w.from);
                it.value[1] = static_cast<double>(w.fromPort);
                it.value[2] = static_cast<double>(w.to);
                it.value[3] = static_cast<double>(w.toPort);
            }
            break;
        case FOXAPI_LIST_PATCH_PROBLEMS:
            if (want(b->patchProblems.size())) {
                const auto& pr = b->patchProblems[index];
                it.id = pr.node;
                copyText(it.name, pr.problem.c_str());
                cascade::core::copyListSentence(it.detail, pr.text.c_str());
            }
            break;
        case FOXAPI_LIST_PATCH_PARTS:
            if (want(b->patchParts.size())) {
                const auto& pp = b->patchParts[index];
                it.id = index + 1u;
                copyText(it.name, pp.name.c_str());
                copyText(it.detail, pp.key.c_str());
                it.value[0] = pp.feed;
                it.value[1] = pp.rateHz;
                it.value[2] = pp.tracks ? 1.0 : 0.0;
            }
            break;
        case FOXAPI_LIST_PATCH_DEVICES:
            if (want(b->patchDevices.size())) {
                const auto& d = b->patchDevices[index];
                it.id = index + 1u;
                copyText(it.name, d.label.c_str());
                // A device key names hardware (and a recording a path) on this machine: LOCAL sessions only.
                if (local) { copyText(it.detail, d.key.c_str()); }
                it.value[0] = d.rateHz;
            }
            break;
        case FOXAPI_LIST_PATCH_LIVE: {
            // The pass's copy, from a block of its own (see ApiLiveBlock): read the pointer, never the nodes.
            std::shared_ptr<const ApiLiveBlock> lv;
            {
                std::lock_guard<std::mutex> lk(listsMutex_);
                lv = patchLive_;
            }
            const std::size_t n = lv != nullptr ? lv->entries.size() : 0u;
            if (want(n)) {
                const auto& e = lv->entries[index];
                it.id = e.node;
                copyText(it.name, e.name.c_str());
                // A private plugin's newest line (a decoder's face) is blank for a REMOTE session, as its DECODER_LINES rows are.
                if (!(e.priv && (s->flags & FOXAPI_SESSION_REMOTE) != 0u)) { cascade::core::copyListSentence(it.detail, e.detail.c_str()); }
                it.value[0] = e.v0;
                it.value[1] = e.v1;
                it.value[2] = static_cast<double>(e.kind);
                if (e.open) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        }
        case FOXAPI_LIST_AIRBAND_CHANNELS: {
            // The pass's copy, from a block of its own (see ApiAirbandBlock): read the pointer, never the monitor's table.
            std::shared_ptr<const ApiAirbandBlock> ab;
            {
                std::lock_guard<std::mutex> lk(listsMutex_);
                ab = airbandLive_;
            }
            const std::size_t n = ab != nullptr ? ab->entries.size() : 0u;
            if (want(n)) {
                const auto& e = ab->entries[index];
                it.id = e.id;
                copyText(it.name, e.name.c_str());
                it.value[0] = e.freqHz;
                it.value[1] = e.bandwidthHz;
                it.value[2] = e.levelDb;
                it.value[3] = e.heardS;
                if (e.open) { it.flags |= FOXAPI_ITEM_ACTIVE; }
                if (e.onAir) { it.flags |= FOXAPI_ITEM_ON_AIR; }
            }
            break;
        }
        case FOXAPI_LIST_GPS: {
            // ONE entry, read AT THE CALL from the reader (an engine-lifetime member behind its own mutex, so a live
            // read can neither dangle nor wait on the pass) and never part of the block: a listening reader's seconds
            // and sentence change every second and must not rebuild the lists. The state, the flags and the
            // numbers come from ONE copy of the reader's status, so they cannot disagree. The port and the sentence
            // name a device on this machine: LOCAL sessions only. No coordinate is in it (the status carries none
            // outside `fix`, which is not read).
            const cascade::core::GpsReader::Status st = engine_.gpsReader_.status();
            if (want(1)) {
                using State = cascade::core::GpsReader::State;
                it.id = 1;
                if (local && st.state != State::Idle) {
                    copyText(it.name, st.port.c_str());
                    cascade::core::copyListSentence(it.detail, cascade::core::gpsStatusLine(st).c_str());
                }
                it.value[0] = static_cast<double>(st.state);  // Idle 0, Listening 1, Fixed 2, Failed 3, TimedOut 4
                it.value[1] = st.elapsedS;
                it.value[2] = static_cast<double>(st.satellites);
                it.value[3] = static_cast<double>(st.baud);
                if (st.state == State::Listening) { it.flags |= FOXAPI_ITEM_ACTIVE; }
                if (st.state == State::Failed || st.state == State::TimedOut) { it.flags |= FOXAPI_ITEM_FAULT; }
            }
            break;
        }
        case FOXAPI_LIST_PATCH_RADIOS:
            if (want(b->patchRadios.size())) {
                const auto& r = b->patchRadios[index];
                it.id = r.node;
                copyText(it.name, r.device.c_str());
                cascade::core::copyListSentence(it.detail, r.error.c_str());
                it.value[0] = r.rateHz;
                it.value[1] = r.centreHz;
                it.value[2] = r.pending ? 1.0 : 0.0;
                if (r.open) { it.flags |= FOXAPI_ITEM_ACTIVE; }
                if (r.fault) { it.flags |= FOXAPI_ITEM_FAULT; }
            }
            break;
        case FOXAPI_LIST_PATCH_PLAN:
            if (want(b->patchPlan.size())) {
                const auto& e = b->patchPlan[index];
                it.id = e.node;
                if (e.decoder) {
                    copyText(it.name, e.key.c_str());
                    copyText(it.detail, e.source);
                } else {
                    copyText(it.detail, "channel");
                }
                for (int k = 0; k < 4; ++k) { it.value[k] = e.v[k]; }
            }
            break;
        case FOXAPI_LIST_RECORDINGS:
            if (want(b->recordings.size())) {
                const auto& r = b->recordings[index];
                it.id = index + 1u;
                copyText(it.name, r.name.c_str());
                if (local) { cascade::core::copyWholeOrNothing(it.detail, r.path.c_str()); }  // a path on this machine: whole or not at all (a cut path is a different one; fact.recorder.* holds it)
                it.value[0] = r.kind;
                it.value[2] = r.rateHz;
                if (const auto* rec = static_cast<const cascade::core::Recorder*>(r.recorder)) {
                    // LIVE: the recorder's own atomics, no rebuild per block.
                    it.value[1] = static_cast<double>(rec->bytesWritten());
                    // ...and the take's length from the recorder's own steady
                    // stamps (0.3): live too, so a take that is growing moves
                    // neither the block nor listSeq.
                    it.value[3] = rec->elapsedSeconds();
                    if (rec->recording()) { it.flags |= FOXAPI_ITEM_ACTIVE; }
                    if (rec->sizeLimitReached()) {
                        it.flags |= FOXAPI_ITEM_FULL;
                    } else if (rec->writeFailed()) {
                        it.flags |= FOXAPI_ITEM_STALLED;
                    }
                } else if (r.active) {
                    it.flags |= FOXAPI_ITEM_ACTIVE;
                }
            }
            break;
        case FOXAPI_LIST_DECODER_LINES: {
            std::lock_guard<std::mutex> lk(decoderLinesMutex_);
            const std::size_t n = static_cast<std::size_t>(std::min<uint64_t>(decoderLinesNext_, kDecoderLines));
            if (want(n)) {
                const DecoderLine& d = decoderLines_[(decoderLinesNext_ - n + index) % kDecoderLines];
                it.id = d.number;
                copyText(it.name, d.plugin);
                // A PRIVATE PLUGIN'S LINE reaches a REMOTE session (the web page, a network client) with its text blank: the line is still
                // counted and numbered, so a reader's cursor and the line count stay true, and the plugin's name says who was quiet.
                if (!(d.priv && (s->flags & FOXAPI_SESSION_REMOTE) != 0u)) { copyText(it.detail, d.text); }
                it.value[0] = static_cast<double>(d.node);  // (API 0.3 8.12) the patch decoder node, 0 = the receiver's
                it.value[1] = static_cast<double>(d.radio); // (stage 7) the radio whose decoder said it; 0 = a patch decoder's line
                it.value[2] = static_cast<double>(d.part);    // a long line is served as rows: this row's place in it, 0 the first
                it.value[3] = static_cast<double>(d.spaces);  // ...and the spaces between the row before and this one, so a reader can put the line back
            }
            break;
        }
        case FOXAPI_LIST_STORE_BLOCKED:
        case FOXAPI_LIST_STORE_UPDATES: {
            const auto& v = list == FOXAPI_LIST_STORE_BLOCKED ? b->storeBlocked : b->storeUpdates;
            if (want(v.size())) {
                it.id = index + 1u;
                copyText(it.name, v[index].first.c_str());
                cascade::core::copyListSentence(it.detail, v[index].second.c_str());
            }
            break;
        }
        case FOXAPI_LIST_BAND_PLANS:
            if (want(b->bandPlans.size())) {
                const auto& pl = b->bandPlans[index];
                it.id = index + 1u;
                copyText(it.name, pl.name.c_str());
                copyText(it.detail, pl.id.c_str());
                if (pl.active) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        // ---- API 0.3 8.7: the plugin-mute cluster and the tune grants -----------------------------------
        case FOXAPI_LIST_MUTE_CAUSES:
            if (want(b->muteCauses.size())) {
                const auto& c = b->muteCauses[index];
                it.id = index + 1u;
                copyText(it.name, c.name.c_str());
                copyText(it.detail, c.key.c_str());
                it.value[0] = c.kept ? 1.0 : 0.0;
                it.flags |= FOXAPI_ITEM_ACTIVE;  // every entry is muting now: that is what listing it says
            }
            break;
        case FOXAPI_LIST_STALE_GRANTS:
            if (want(b->staleGrants.size())) {
                const auto& g = b->staleGrants[index];
                it.id = index + 1u;
                copyText(it.name, g.file.c_str());
                if (g.refused) { it.flags |= FOXAPI_ITEM_REFUSED; }
            }
            break;
        // ---- API 0.3 8.9: the plugin store ---------------------------------------------------------------
        case FOXAPI_LIST_STORE_ACTIVITY: {
            // At most two entries, told apart by id: 1 a transfer in flight, 2 an ADD ALL run. With only the run
            // going, it is the first entry and still has id 2.
            const ApiListBlock::StoreActivity& a = b->storeActivity;
            if (want((a.transfer ? 1u : 0u) + (a.addAll ? 1u : 0u))) {
                const bool run = !a.transfer || index == 1u;
                it.flags |= FOXAPI_ITEM_ACTIVE;
                if (!run) {
                    it.id = 1;
                    copyText(it.name, a.transferName.c_str());
                    // LIVE: the repo's own atomic (no rebuild per tick, and nothing allocated), as a recording's bytes.
                    it.value[0] = a.repo != nullptr ? static_cast<double>(a.repo->progress()) : 0.0;
                    it.value[1] = static_cast<double>(a.transferKind);
                } else {
                    it.id = 2;
                    copyText(it.name, a.addAllName.c_str());
                    it.value[0] = static_cast<double>(a.addAllPosition);
                    it.value[1] = static_cast<double>(a.addAllTotal);
                }
            }
            break;
        }
        // ---- API 0.3 8.10: the Source section and the sound card ----------------------------------------------------
        case FOXAPI_LIST_UNBOUND_RADIOS:
            if (want(b->unbound.size())) {
                const auto& u = b->unbound[index];
                it.id = index + 1u;
                copyText(it.name, u.description.c_str());
                copyText(it.detail, u.family.c_str());
                it.value[0] = static_cast<double>(u.vid);
                it.value[1] = static_cast<double>(u.pid);
            }
            break;
        case FOXAPI_LIST_SCAN_EVIDENCE:
            // Paths on this machine, and where its vendor installs are: LOCAL sessions only.
            if (!local) { return FOXAPI_DENIED; }
            if (want(b->evidence.size())) {
                const auto& e = b->evidence[index];
                it.id = index + 1u;
                copyText(it.name, e.name.c_str());
                cascade::core::copyListSentence(it.detail, e.detail.c_str());
                it.value[0] = static_cast<double>(e.kind);
            }
            break;
        case FOXAPI_LIST_SOUND_CARDS:
            if (want(b->soundCards.size())) {
                const auto& c = b->soundCards[index];
                it.id = index + 1u;
                copyText(it.name, c.name.c_str());
                copyText(it.detail, c.hostApi.c_str());
                if (c.active) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        case FOXAPI_LIST_SOUND_CARD_RATES:
            if (want(b->soundCardRates.size())) {
                const auto& r = b->soundCardRates[index];
                it.id = index + 1u;
                it.value[0] = r.hz;
                if (r.exclusive) { it.flags |= FOXAPI_ITEM_EXCLUSIVE; }
                if (r.active) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        case FOXAPI_LIST_SOUND_CARD_FORM:
            if (want(1)) {
                const auto& f = b->soundCardForm;
                it.id = 1;
                // The card's name is the machine's own setting (fact.soundcard.device is LOCAL): not shown to a
                // REMOTE session.
                if (local) {
                    copyText(it.name, f.device.c_str());
                    copyText(it.detail, f.hostApi.c_str());
                }
                it.value[0] = f.rateHz;
                it.value[1] = f.centreHz;
                it.value[2] = static_cast<double>(f.channel);
                if (f.iqStereo) { it.flags |= FOXAPI_ITEM_IQ_STEREO; }
                if (f.swapIq) { it.flags |= FOXAPI_ITEM_SWAP_IQ; }
                if (f.picked) { it.flags |= FOXAPI_ITEM_PICKED; }
            }
            break;
        // ---- API 0.3 8.8: the fitted modules --------------------------------------------------------------
        // ---- API 0.3 8.16: the web server and the CAT listener --------------------------------------------------------
        case FOXAPI_LIST_SERVERS:
            // What listens on this machine, on which port, and why a start was refused: the local operator's business.
            if (!local) { return FOXAPI_DENIED; }
            if (want(b->servers.size())) {
                const auto& sv = b->servers[index];
                it.id = index + 1u;
                copyText(it.name, sv.name.c_str());
                cascade::core::copyListSentence(it.detail, sv.refusal.c_str());
                it.value[0] = static_cast<double>(sv.port);
                if (const auto* live = static_cast<const ServerHost::Counters*>(sv.live)) {
                    live->sample();  // 5b: a running server's figures are read off it at the call
                    it.value[1] = static_cast<double>(live->clients.load(std::memory_order_relaxed));
                    it.value[2] = static_cast<double>(live->audioListeners.load(std::memory_order_relaxed));
                    it.value[3] = static_cast<double>(live->commands.load(std::memory_order_relaxed));
                }
                if (sv.running) { it.flags |= FOXAPI_ITEM_ACTIVE; }
                if (sv.fault) { it.flags |= FOXAPI_ITEM_FAULT; }
            }
            break;
        // ---- API 0.3 8.9 (stub campaign B3): the store's pictures ------------------------------------------------------------------
        case FOXAPI_LIST_STORE_PICTURES:
            if (want(b->storePictures.size())) {
                const auto& pic = b->storePictures[index];
                // The first 64 bits of the digest: stable for the picture's life, and what a reader can hold the row by.
                it.id = std::strtoull(pic.sha256.substr(0, 16).c_str(), nullptr, 16);
                copyText(it.name, pic.sha256.c_str());
                // A cached file's path is this machine's (LOCAL sessions only); a failure's reason is a sentence.
                if (pic.state == 2) {
                    if (local) { copyText(it.detail, pic.path.c_str()); }
                } else if (pic.state == 3) {
                    cascade::core::copyListSentence(it.detail, pic.reason.c_str());
                }
                it.value[0] = static_cast<double>(pic.state);
                if (pic.active) { it.flags |= FOXAPI_ITEM_ACTIVE; }
            }
            break;
        // ---- API 0.3 9.7 (stub campaign B9): the settings forms the modules declare -------------------------------------------------
        case FOXAPI_LIST_PLUGIN_SETTINGS:
            // What a person typed into a plugin's box - a callsign, a path on this machine - is the local operator's business.
            if (!local) { return FOXAPI_DENIED; }
            if (want(b->pluginSettings.size())) {
                const auto& f = b->pluginSettings[index];
                it.id = index + 1u;
                copyText(it.name, f.label.c_str());
                copyText(it.detail, f.file.c_str());
                it.value[0] = static_cast<double>(f.kind);
                it.value[1] = static_cast<double>(f.maxLength);
            }
            break;
        // ---- API 0.3 9.8 (stub campaign B10): the waterfall's markers --------------------------------------------------------------
        case FOXAPI_LIST_FREQ_MARKERS:
            // A marker's note is the local operator's own words.
            if (!local) { return FOXAPI_DENIED; }
            if (want(b->freqMarkers.size())) {
                const auto& m = b->freqMarkers[index];
                it.id = static_cast<std::uint64_t>(m.number);
                copyText(it.name, m.note.c_str());
                it.value[0] = m.freqHz;
                it.value[1] = static_cast<double>(m.notedUnix);
            }
            break;
        case FOXAPI_LIST_PLUGIN_COMMANDS:
            if (want(b->pluginCommands.size())) {
                const auto& c = b->pluginCommands[index];
                it.id = c.id;  // what FOXAPI_OP_PLUGIN_COMMAND takes in ival[0], with the file name as its text
                copyText(it.name, c.label.c_str());
                copyText(it.detail, c.file.c_str());
                it.value[0] = c.rowOnly ? 1.0 : 0.0;  // 1: pressed by its panel rows, not drawn as a key on the module's page
            }
            break;
        default:
            return FOXAPI_UNSUPPORTED;
    }
    if (out != nullptr && static_cast<int32_t>(index) < count) { copyOut(it, out, FOXAPI_MIN_LIST_ITEM); }
    return count;
}

// ---------------------------------------------------------------------------
// ApiHost
// ---------------------------------------------------------------------------

ApiHost::ApiHost(Engine& engine, const std::string& options)
    : impl_(std::make_unique<ApiHostImpl>(engine, options)) {}

ApiHost::~ApiHost() = default;

FoxEngine* ApiHost::handle() { return impl_.get(); }

void ApiHost::beginPass() { impl_->beginPass(); }
void ApiHost::applyTail() { impl_->applyTail(); }
std::uint64_t ApiHost::tailPhasesForTest() const { return impl_->tailPhases_.load(std::memory_order_relaxed); }
bool ApiHost::hostsServers() const { return impl_->hostsServers(); }
std::int32_t ApiHost::validateForTest(FoxSession* s, const FoxCommand& c) {
    return s == nullptr ? FOXAPI_BAD_ARGUMENT : impl_->validateForTest(static_cast<ApiSession*>(s), c);
}
std::size_t ApiHost::sessionCountForTest(InternalKind kind) { return impl_->sessionCount(kind); }
std::int32_t ApiHost::readAudioOfRadio(FoxSession* s, std::uint32_t radio, std::uint64_t* cursor, float* out, std::uint32_t capFrames) {
    try {
        return impl_->readAudioOfRadio(static_cast<ApiSession*>(s), radio, cursor, out, capFrames);
    } catch (...) {
        return FOXAPI_FAILED;
    }
}
FoxSession* ApiHost::openInternalSession(InternalKind kind, const std::string& label, std::int32_t* status) {
    try {
        return impl_->openInternalSession(kind, label, status);
    } catch (...) {
        if (status != nullptr) { *status = FOXAPI_FAILED; }
        return nullptr;
    }
}
void ApiHost::endKeyFromEngine(const char* why) { impl_->endKeyFromEngine(why); }
void ApiHost::setPttTimeoutMs(std::int64_t ms) { impl_->setPttTimeoutMs(ms); }
void ApiHost::radioClosed(std::size_t slot) { impl_->radioClosed(slot); }
void ApiHost::takeDecoderLines(const std::deque<cascade::core::DecodedLine>& log, std::uint64_t total) {
    impl_->takeDecoderLines(log, total);
}
void ApiHost::muteTuneAway(std::uint32_t names) { impl_->muteTuneAway(names); }
void ApiHost::presetApplied(const std::string& moduleFile, std::uint32_t presetFlags) { impl_->presetApplied(moduleFile, presetFlags); }
void ApiHost::engineStopping() { impl_->engineStopping(); }
std::uint64_t ApiHost::offPassKeyTouches() const { return impl_->offPassKeyTouches(); }
ApiHost::TxFacts ApiHost::txFacts() const { return impl_->txFacts(); }
const char* ApiHost::outsideRefusal(const FoxSession* s) const { return impl_->outsideRefusal(s); }
void ApiHost::setLists(std::shared_ptr<const ApiListBlock> lists) { impl_->setLists(std::move(lists)); }
void ApiHost::setPatchLive(std::shared_ptr<const ApiLiveBlock> live) { impl_->setPatchLive(std::move(live)); }
void ApiHost::setAirbandLive(std::shared_ptr<const ApiAirbandBlock> live) { impl_->setAirbandLive(std::move(live)); }
void ApiHost::setPatchImages(std::shared_ptr<const ApiImageSet> images) { impl_->setPatchImages(std::move(images)); }
void ApiHost::patchImageArrived(std::uint64_t node, std::uint64_t imageId, const std::string& caption) {
    impl_->patchImageArrived(node, imageId, caption);
}
void ApiHost::endPass() { impl_->endPass(); }
void ApiHost::publishSpectrumForTest(const float* bins, std::size_t count, double centreHz, double spanHz) {
    impl_->publishSpectrumForTest(bins, count, centreHz, spanHz);
}

// ---------------------------------------------------------------------------
// The C table
// ---------------------------------------------------------------------------

namespace {

ApiSession* S(FoxSession* s) { return static_cast<ApiSession*>(s); }
ApiHostImpl* H(FoxEngine* e) { return static_cast<ApiHostImpl*>(e); }

// NOTHING THROWS ACROSS THE C BOUNDARY.
template <class F>
int32_t guarded(F&& f) noexcept {
    try {
        return f();
    } catch (...) {
        return FOXAPI_FAILED;
    }
}

template <class F>
int32_t onSession(FoxSession* s, F&& f) noexcept {
    if (s == nullptr) { return FOXAPI_BAD_ARGUMENT; }
    if (S(s)->detached.load(std::memory_order_relaxed)) { return FOXAPI_DETACHED; }
    return guarded([&] { return f(S(s)); });
}

int32_t FOXAPI_CALL apiCreate(const FoxEngineParams* p, FoxEngine** out) {
    if (out == nullptr) { return FOXAPI_BAD_ARGUMENT; }
    *out = nullptr;
    const char* opts = nullptr;
    if (p != nullptr) {
        if (p->structSize < FOXAPI_MIN_ENGINE_PARAMS) { return FOXAPI_BAD_ARGUMENT; }
        opts = p->options;
    }
    return guarded([&] {
        const std::string options = opts != nullptr ? opts : "";
        auto engine = std::make_unique<Engine>();
        engine->configureApi(options);
        engine->initialise();
        ApiHostImpl& host = engine->api().impl();
        if (host.options().running) { (void)engine->applyCommand(cascade::core::cmd::makeInt(FOXAPI_OP_RUN, 1)); }
        // One pass before the control thread starts, so the first snapshot
        // (and the lists) are published before create() returns: a session
        // opened at once reads a real state, never the empty initial one.
        engine->controlPass();
        engine->startControlThread();
        host.owned = engine.release();
        *out = &host;
        return FOXAPI_OK;
    });
}

void FOXAPI_CALL apiDestroy(FoxEngine* e) {
    try {
        if (e == nullptr) { return; }
        Engine* owned = H(e)->owned;
        if (owned == nullptr) { return; }  // the host process's own engine: not the table's to destroy
        owned->shutdown();
        delete owned;
    } catch (...) {
    }
}

int32_t FOXAPI_CALL apiOpenSession(FoxEngine* e, const FoxSessionParams* p, FoxSession** out) {
    if (e == nullptr) { return FOXAPI_BAD_ARGUMENT; }
    return guarded([&] { return H(e)->openSession(p, out); });
}

void FOXAPI_CALL apiCloseSession(FoxSession* s) {
    if (s == nullptr) { return; }
    try {
        S(s)->host->closeSession(S(s));
    } catch (...) {
    }
}

int32_t FOXAPI_CALL apiHeartbeat(FoxSession* s) {
    return onSession(s, [&](ApiSession* x) { return x->host->heartbeat(x); });
}

int32_t FOXAPI_CALL apiReadState(FoxSession* s, FoxReceiverState* out) {
    return onSession(s, [&](ApiSession* x) { return x->host->readState(x, out); });
}

int32_t FOXAPI_CALL apiReadSpectrum(FoxSession* s, uint64_t since, FoxSpectrumInfo* info, float* bins,
                                    uint32_t cap) {
    return onSession(s, [&](ApiSession* x) { return x->host->readSpectrum(x, since, info, bins, cap); });
}

int32_t FOXAPI_CALL apiReadRadioState(FoxSession* s, uint32_t radio, FoxReceiverState* out) {
    return onSession(s, [&](ApiSession* x) { return x->host->readRadioState(x, radio, out); });
}

int32_t FOXAPI_CALL apiReadRadioSpectrum(FoxSession* s, uint32_t radio, uint64_t since, FoxSpectrumInfo* info, float* bins, uint32_t cap) {
    return onSession(s, [&](ApiSession* x) { return x->host->readRadioSpectrum(x, radio, since, info, bins, cap); });
}

int32_t FOXAPI_CALL apiSubmit(FoxSession* s, const FoxCommand* c, uint32_t n, FoxSubmitResult* r) {
    return onSession(s, [&](ApiSession* x) { return x->host->submit(x, c, n, r); });
}

int32_t FOXAPI_CALL apiPollResults(FoxSession* s, FoxCommandResult* out, uint32_t cap) {
    return onSession(s, [&](ApiSession* x) { return x->host->pollResults(x, out, cap); });
}

int32_t FOXAPI_CALL apiSubscribe(FoxSession* s, uint64_t mask) {
    return onSession(s, [&](ApiSession* x) { return x->host->subscribe(x, mask); });
}

int32_t FOXAPI_CALL apiPollEvents(FoxSession* s, FoxEvent* out, uint32_t cap) {
    return onSession(s, [&](ApiSession* x) { return x->host->pollEvents(x, out, cap); });
}

int32_t FOXAPI_CALL apiReadAudio(FoxSession* s, uint64_t* cursor, float* out, uint32_t capFrames, FoxStreamInfo* info) {
    return onSession(s, [&](ApiSession* x) { return x->host->readAudio(x, cursor, out, capFrames, info); });
}

int32_t FOXAPI_CALL apiReadIq(FoxSession* s, uint64_t*, float*, uint32_t, FoxStreamInfo*) {
    return onSession(s, [&](ApiSession*) { return FOXAPI_UNSUPPORTED; });
}

int32_t FOXAPI_CALL apiReadList(FoxSession* s, uint32_t list, uint32_t index, FoxListItem* out) {
    return onSession(s, [&](ApiSession* x) { return x->host->readList(x, list, index, out); });
}

int32_t FOXAPI_CALL apiReadRadioList(FoxSession* s, uint32_t radio, uint32_t list, uint32_t index, FoxListItem* out) {
    return onSession(s, [&](ApiSession* x) { return x->host->readRadioList(x, radio, list, index, out); });
}

int32_t FOXAPI_CALL apiGetSetting(FoxSession* s, const char* key, char* buf, size_t cap) {
    return onSession(s, [&](ApiSession* x) { return x->host->getSetting(x, key, buf, cap); });
}

int32_t FOXAPI_CALL apiReadImage(FoxSession* s, uint64_t imageId, FoxImageInfo* info, uint8_t* pixels, size_t cap) {
    return onSession(s, [&](ApiSession* x) { return x->host->readImage(imageId, info, pixels, cap); });
}

int32_t FOXAPI_CALL apiLogin(FoxEngine* e, const char* user, const char* password, char* token, size_t cap) {
    if (e == nullptr) { return FOXAPI_BAD_ARGUMENT; }
    return guarded([&] { return H(e)->login(user, password, token, cap); });
}

int32_t FOXAPI_CALL apiLogout(FoxEngine* e, const char* token) {
    if (e == nullptr) { return FOXAPI_BAD_ARGUMENT; }
    return guarded([&] { return H(e)->logout(token); });
}

int32_t FOXAPI_CALL apiReadScope(FoxSession* s, uint32_t tap, FoxScopeInfo* info, float* out, uint32_t cap) {
    return onSession(s, [&](ApiSession* x) { return x->host->readScope(x, tap, info, out, cap); });
}

int32_t FOXAPI_CALL apiReadNodeSpectrum(FoxSession* s, uint64_t node, uint64_t since, FoxSpectrumInfo* info,
                                        float* bins, uint32_t cap) {
    return onSession(s, [&](ApiSession* x) { return x->host->readNodeSpectrum(node, since, info, bins, cap); });
}

int32_t FOXAPI_CALL apiSubmitText(FoxSession* s, const FoxCommand* c, const char* text, uint32_t len,
                                  FoxSubmitResult* r) {
    return onSession(s, [&](ApiSession* x) { return x->host->submitText(x, c, text, len, r); });
}

int32_t FOXAPI_CALL apiGetLocalExtension(FoxEngine* e, uint32_t extension, const FoxLocalExtensionArgs* args, void** out) {
    if (e == nullptr) { return FOXAPI_BAD_ARGUMENT; }
    return guarded([&] { return H(e)->localExtension(extension, args, out); });
}

const FoxEngineApi kApi = {
    sizeof(FoxEngineApi),
    FOXAPI_VERSION_MAJOR,
    FOXAPI_VERSION_MINOR,
    0,
    // ONLY WHAT IS IMPLEMENTED, and every bit of it (stage 5a, docs/api-0.3-additions.md 8.16 states the reason for each bit, set and
    // clear). The word was set once, at plan step 1, with what the table then did; the rest of the 0.2 vocabulary was served by later
    // steps and never declared, and an interface that greys out what a bit does not promise (the header's own rule) would have greyed
    // out most of the engine. Clear, on purpose: IQ_STREAM (read_iq), DECODERS (the text EVENTS), SETTINGS (SETTING_SET is the test
    // hooks), REPORTS, TELEMETRY (the API's own switch is refused), TRACKS (the list is a gap).
    FOXAPI_CAP_RECEIVER | FOXAPI_CAP_SPECTRUM | FOXAPI_CAP_AUDIO_LEVELS | FOXAPI_CAP_AUDIO_STREAM | FOXAPI_CAP_SOURCES |
        FOXAPI_CAP_GAINS | FOXAPI_CAP_AUDIO_DSP | FOXAPI_CAP_RDS | FOXAPI_CAP_PATCH | FOXAPI_CAP_RECORDER |
        FOXAPI_CAP_BOOKMARKS | FOXAPI_CAP_SCANNER | FOXAPI_CAP_PLUGIN_STORE | FOXAPI_CAP_EVENTS | FOXAPI_CAP_BAND_PLAN |
        FOXAPI_CAP_POSITION | FOXAPI_CAP_TRANSMIT |
        // API 0.3 (docs/api-0.3-additions.md).
        FOXAPI_CAP_FACTS | FOXAPI_CAP_LONG_TEXT | FOXAPI_CAP_SCOPE | FOXAPI_CAP_NODE_SPECTRUM | FOXAPI_CAP_IMAGES |
        // API 0.3 9.15 (shell retirement R4): the in-process extension points (the plugin UI plane). An engine that serves them says so; a
        // transport's client library does not, and a REMOTE session is refused them whatever the word says.
        FOXAPI_CAP_LOCAL_EXT |
        // API 0.3, multi-radio (stages 3, 4 and 6): several radios, the per-radio reads and the plugins' radio.
        FOXAPI_CAP_RADIOS,
    "FoxSDR engine",
    CASCADE_VERSION_STRING,
    apiCreate,
    apiDestroy,
    apiOpenSession,
    apiCloseSession,
    apiHeartbeat,
    apiReadState,
    apiReadSpectrum,
    apiSubmit,
    apiPollResults,
    apiSubscribe,
    apiPollEvents,
    apiReadAudio,
    apiReadIq,
    apiReadList,
    apiGetSetting,
    apiReadImage,
    apiLogin,
    apiLogout,
    apiReadScope,
    apiReadNodeSpectrum,
    apiSubmitText,
    apiGetLocalExtension,
    // 0.3, multi-radio (stages 3 and 6): FOXAPI_CAP_RADIOS says the set is served; FOXAPI_HAS is still the test of one function.
    apiReadRadioState,
    apiReadRadioSpectrum,
    apiReadRadioList,
};

}  // namespace

const FoxEngineApi* engineApi(std::uint32_t apiMajor, std::uint32_t apiMinor) {
    if (apiMajor != FOXAPI_VERSION_MAJOR) { return nullptr; }
    if (FOXAPI_VERSION_MAJOR == 0u && apiMinor != FOXAPI_VERSION_MINOR) { return nullptr; }
    return &kApi;
}

}  // namespace cascade::engine

// The engine module's one entry point (FOXAPI_ENGINE_QUERY_NAME): what a host
// looks up in an engine module, and what the headless engine exports.
extern "C" FOXAPI_EXPORT const FoxEngineApi* FOXAPI_CALL foxsdr_engine_query(uint32_t apiMajor, uint32_t apiMinor) {
    return cascade::engine::engineApi(apiMajor, apiMinor);
}
