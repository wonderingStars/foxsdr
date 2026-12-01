// A REAL plugin module that DECLARES NOTICES (CASCADE_CAP_NOTICES, 0.99.118), for tests/test_engine_api_notices.cpp and the new window's drive scripts.
//
// Two notices. "zzn-positions" is WAITING until the user accepts it - the shape of the pager plugins' notice before positions are shown: the module keeps its
// own consent in its own settings, "<fingerprint of every word, 16 hex>;<YYYY-MM-DD>;<FoxSDR version>", and asks again when the words change.
// "zzn-upload" was accepted before the module moved to the call (an acceptance it already holds, dated 2026-11-20) and can be withdrawn.
//
// Every word carries the marker ZZNOTICE, and so do the two ids ("zzn-"): the test that nothing of a notice leaves the PC searches for them.
//
// It is built several times from this one source (tests/CMakeLists.txt): NOTICES_FIXTURE_NAME the declared name, NOTICES_FIXTURE_VERSION the version,
// NOTICES_FIXTURE_WORDS a sentence added to the waiting notice's body - changed words are a changed fingerprint.
//
// The panel (so the module has something usable) has one row that says whether the "positions" feature is on: it reads the consent through the host table
// as a running plugin does. Exports of its own let a test count what the host called and make the record unreadable.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "plugin_abi.h"

#ifndef NOTICES_FIXTURE_NAME
#define NOTICES_FIXTURE_NAME "Notice Fixture"
#endif
#ifndef NOTICES_FIXTURE_VERSION
#define NOTICES_FIXTURE_VERSION "1.0.0"
#endif
#ifndef NOTICES_FIXTURE_WORDS
#define NOTICES_FIXTURE_WORDS "ZZNOTICE first words."
#endif

namespace {

const char* const kPosTitle = "ZZNOTICE Before positions are shown";
const char* const kPosBody = "ZZNOTICE paragraph one: messages can say where people are.\n" NOTICES_FIXTURE_WORDS;
const char* const kPosTick = "ZZNOTICE I understand and accept this.";
const char* const kUpTitle = "ZZNOTICE Before anything is sent";
const char* const kUpBody = "ZZNOTICE this feature sends what it decodes to a server you name.";
const char* const kUpTick = "ZZNOTICE Send what I decode.";

std::atomic<int> g_creates{0}, g_attaches{0}, g_stateCalls{0}, g_answerCalls{0};
std::atomic<int> g_refuseState{0};
std::atomic<std::uint32_t> g_known{0};
const CascadeHostApi* g_host = nullptr;

// FNV-1a 64 over every word of one notice, in order.
std::uint64_t fingerprint(const char* const* parts, std::size_t n) {
    std::uint64_t h = 14695981039346656037ull;
    for (std::size_t i = 0; i < n; ++i) {
        for (const char* p = parts[i]; *p != '\0'; ++p) {
            h ^= static_cast<unsigned char>(*p);
            h *= 1099511628211ull;
        }
        h ^= 0xFFu;
        h *= 1099511628211ull;
    }
    return h;
}

struct Which {
    const char* id;
    const char* key;
    const char* words[3];
    bool heldBefore;  // accepted before the move to the call: no stored value means accepted
};
const Which kWhich[2] = {
    {"zzn-positions", "zzn.positions", {kPosTitle, kPosBody, kPosTick}, false},
    {"zzn-upload", "zzn.upload", {kUpTitle, kUpBody, kUpTick}, true},
};

const Which* whichOf(const char* id) {
    for (const Which& w : kWhich) {
        if (id != nullptr && std::strcmp(w.id, id) == 0) { return &w; }
    }
    return nullptr;
}

void today(const CascadeNoticeHost* host, char* out, std::size_t cap) {
    std::snprintf(out, cap, "%s", "0000-00-00");
    const std::time_t t = static_cast<std::time_t>(host->unix_time_ms(host->ctx) / 1000);
    std::tm tmv{};
#if defined(_WIN32)
    if (gmtime_s(&tmv, &t) != 0) { return; }
#else
    if (gmtime_r(&t, &tmv) == nullptr) { return; }
#endif
    std::strftime(out, cap, "%Y-%m-%d", &tmv);
}

// What a stored value says. "" is never stored.
std::uint32_t readStored(const Which& w, const char* stored, char (&date)[CASCADE_NOTICE_DATE_CHARS]) {
    date[0] = '\0';
    if (std::strncmp(stored, "withdrawn;", 10) == 0) {
        std::snprintf(date, sizeof(date), "%.10s", stored + 10);
        return CASCADE_NOTICE_DECLINED;
    }
    char want[24];
    std::snprintf(want, sizeof(want), "%016llx;", static_cast<unsigned long long>(fingerprint(w.words, 3)));
    if (std::strncmp(stored, want, 17) != 0) { return CASCADE_NOTICE_UNANSWERED; }  // other words: asked again
    std::snprintf(date, sizeof(date), "%.10s", stored + 17);
    return CASCADE_NOTICE_ACCEPTED;
}

std::int32_t getState(const CascadeNoticeHost* host, const char* id, CascadeNoticeState* out) {
    ++g_stateCalls;
    const Which* w = whichOf(id);
    if (w == nullptr || host == nullptr || out == nullptr) { return CASCADE_API_NOT_FOUND; }
    if (g_refuseState.load() != 0) { return CASCADE_API_BUSY; }
    char stored[128] = {};
    const std::int32_t r = host->settings_get(host->ctx, w->key, stored, sizeof(stored));
    if (r == CASCADE_API_NOT_FOUND) {
        out->state = w->heldBefore ? CASCADE_NOTICE_ACCEPTED : CASCADE_NOTICE_UNANSWERED;
        std::snprintf(out->date, sizeof(out->date), "%s", w->heldBefore ? "2026-11-20" : "");
        return CASCADE_API_OK;
    }
    if (r < 0) { return r; }  // a refused read is not an answer
    char date[CASCADE_NOTICE_DATE_CHARS];
    out->state = readStored(*w, stored, date);
    std::snprintf(out->date, sizeof(out->date), "%s", date);
    return CASCADE_API_OK;
}

std::int32_t answer(const CascadeNoticeHost* host, const char* id, std::uint32_t what) {
    ++g_answerCalls;
    const Which* w = whichOf(id);
    if (w == nullptr || host == nullptr) { return CASCADE_API_NOT_FOUND; }
    char date[16];
    today(host, date, sizeof(date));
    char value[128];
    if (what == CASCADE_NOTICE_ANSWER_ACCEPT) {
        std::snprintf(value, sizeof(value), "%016llx;%s;%.32s", static_cast<unsigned long long>(fingerprint(w->words, 3)), date, host->hostVersion);
    } else if (what == CASCADE_NOTICE_ANSWER_WITHDRAW) {
        std::snprintf(value, sizeof(value), "withdrawn;%s", date);
    } else {
        return CASCADE_API_BAD_ARGUMENT;
    }
    return host->settings_set(host->ctx, w->key, value);
}

CascadeNoticeSpec spec(const char* id, const char* title, const char* body, const char* tick) {
    CascadeNoticeSpec s{};
    s.structSize = static_cast<std::uint32_t>(sizeof(CascadeNoticeSpec));
    std::snprintf(s.id, sizeof(s.id), "%s", id);
    s.title = title;
    s.body = body;
    s.tickLabel = tick;
    return s;
}

const CascadeNoticeSpec kSpecs[2] = {spec("zzn-positions", kPosTitle, kPosBody, kPosTick), spec("zzn-upload", kUpTitle, kUpBody, kUpTick)};

const CascadeNoticesApi kNotices = {static_cast<std::uint32_t>(sizeof(CascadeNoticesApi)), 2u, kSpecs, &getState, &answer};

void hostAttach(const CascadeHostApi* h) {
    ++g_attaches;
    g_host = h;
    if (CASCADE_HOST_COVERS(h, knownCapabilities)) { g_known.store(h->knownCapabilities); }
}
const CascadeHostClientApi kHostClient = {static_cast<std::uint32_t>(sizeof(CascadeHostClientApi)), &hostAttach};

// Whether the running plugin finds its feature accepted, read through the host table as a running plugin reads its settings.
bool featureOn() {
    if (g_host == nullptr || !CASCADE_HOST_HAS(g_host, settings_get)) { return false; }
    char stored[128] = {};
    if (g_host->settings_get(g_host->ctx, kWhich[0].key, stored, sizeof(stored)) < 0) { return false; }
    char date[CASCADE_NOTICE_DATE_CHARS];
    return readStored(kWhich[0], stored, date) == CASCADE_NOTICE_ACCEPTED;
}

int g_panel = 0;
void* panelCreate(void) {
    ++g_creates;
    return &g_panel;
}
std::uint32_t panelColumns(void*, char headings[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]) {
    std::snprintf(headings[0], CASCADE_PANEL_CELL_CHARS, "%s", "Feature");
    return 1u;
}
std::int32_t panelRows(void*, CascadePanelRow* rows, std::uint32_t cap) {
    if (cap == 0) { return 0; }
    std::memset(&rows[0], 0, sizeof(rows[0]));
    rows[0].kind = CASCADE_ROW_CELLS;
    std::snprintf(rows[0].cells[0], CASCADE_PANEL_CELL_CHARS, "%s", featureOn() ? "positions: on" : "positions: off");
    return 1;
}
void panelDestroy(void*) {}
const CascadePanelApi kPanel = {static_cast<std::uint32_t>(sizeof(CascadePanelApi)), NOTICES_FIXTURE_NAME, &panelCreate, &panelColumns, &panelRows, &panelDestroy};

const CascadeCapabilityEntry kCapabilities[] = {
    {CASCADE_CAP_PANEL, static_cast<std::uint32_t>(sizeof(CascadePanelApi)), &kPanel},
    {CASCADE_CAP_HOST_CLIENT, static_cast<std::uint32_t>(sizeof(CascadeHostClientApi)), &kHostClient},
    {CASCADE_CAP_NOTICES, static_cast<std::uint32_t>(sizeof(CascadeNoticesApi)), &kNotices},
};

const CascadePluginDesc kDesc = {
    static_cast<std::uint32_t>(sizeof(CascadePluginDesc)),
    CASCADE_PLUGIN_ABI_VERSION,
    NOTICES_FIXTURE_NAME,
    NOTICES_FIXTURE_VERSION,
    "FoxSDR tests",
    "PolyForm-Noncommercial-1.0.0",
    CASCADE_CAP_PANEL | CASCADE_CAP_HOST_CLIENT | CASCADE_CAP_NOTICES,
    static_cast<std::uint32_t>(sizeof(kCapabilities) / sizeof(kCapabilities[0])),
    kCapabilities,
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(std::uint32_t hostAbiVersion) {
    if (hostAbiVersion != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    return &kDesc;
}

// For the test: what the host has called (create, attach, get_state, answer), and the knownCapabilities word the host table carried at the last attach.
extern "C" CASCADE_PLUGIN_EXPORT void notices_fixture_counts(int* creates, int* attaches, int* stateCalls, int* answerCalls) {
    *creates = g_creates.load();
    *attaches = g_attaches.load();
    *stateCalls = g_stateCalls.load();
    *answerCalls = g_answerCalls.load();
}
extern "C" CASCADE_PLUGIN_EXPORT std::uint32_t notices_fixture_known() {
    // The table the module KEPT is read now, as a running plugin reads it.
    return g_host != nullptr && CASCADE_HOST_COVERS(g_host, knownCapabilities) ? g_host->knownCapabilities : g_known.load();
}
extern "C" CASCADE_PLUGIN_EXPORT void notices_fixture_refuse(int on) { g_refuseState.store(on); }
extern "C" CASCADE_PLUGIN_EXPORT int notices_fixture_feature_on() { return featureOn() ? 1 : 0; }
