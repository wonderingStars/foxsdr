// A REAL plugin module for tests/test_engine_api_settings_follow.cpp (0.99.118, lane E22): it reads its
// settings ONLY when it first starts and again when settings_seq moves - the shape of a plugin that keeps
// state of its own across the host's rebuilds (a module-wide worker, a "have I read yet" flag), and the
// shape the host's constructor used to defeat: it was attached while the settings store was still empty,
// and loading the saved settings moved no counter, so it kept the empty read for good.
//
// It is built TWICE from this source, under two declared names (SETTINGS_FOLLOW_NAME), which the test
// installs one after the other under one catalogue id - a plugin that was renamed between two runs.
//
// The test asks it what it knows through settings_follow_tick(), an export of its own: one "tick" of the
// plugin's worker. It reads the keys "station" and "zone" if it has never read or if settings_seq moved,
// and answers "<station>|<zone>", "(unset)" for a key the store does not have. settings_follow_write()
// stores a value the way the plugin itself would (settings_set).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "plugin_abi.h"

#ifndef SETTINGS_FOLLOW_NAME
#define SETTINGS_FOLLOW_NAME "Follow Fixture Old"
#endif
// The renamed build is the newer one, as an update is: two files of one id and the same version would be two copies, and only one runs.
#ifndef SETTINGS_FOLLOW_VERSION
#define SETTINGS_FOLLOW_VERSION "1.0.0"
#endif

namespace {

const CascadeHostApi* g_host = nullptr;
bool g_started = false;
uint64_t g_seenSeq = 0;
char g_station[64] = "(never read)";
char g_zone[64] = "(never read)";

void readOne(const char* key, char (&out)[64]) {
    char buf[64] = {};
    const int32_t n = g_host->settings_get(g_host->ctx, key, buf, sizeof(buf));
    // A REFUSED READ IS NOT "UNSET" (the week's plugin rule): only NOT_FOUND means the key is not there.
    if (n >= 0) {
        std::snprintf(out, sizeof(out), "%s", buf);
    } else if (n == CASCADE_API_NOT_FOUND) {
        std::snprintf(out, sizeof(out), "%s", "(unset)");
    }
}

void tickOnce() {
    if (g_host == nullptr || !CASCADE_HOST_HAS(g_host, settings_get) || !CASCADE_HOST_HAS(g_host, settings_seq)) { return; }
    const uint64_t seq = g_host->settings_seq(g_host->ctx);
    if (!g_started || seq != g_seenSeq) {
        g_started = true;
        g_seenSeq = seq;
        readOne("station", g_station);
        readOne("zone", g_zone);
    }
}

// Two commands, for the test of what the engine's PLUGIN_COMMANDS list says of each: 1 a key on the plate, 2 one only a row presses.
void addCommands() {
    if (g_host == nullptr || !CASCADE_HOST_HAS(g_host, add_command) || !CASCADE_HOST_HAS(g_host, set_command_flags)) { return; }
    (void)g_host->add_command(g_host->ctx, 1u, "Plate key");
    (void)g_host->add_command(g_host->ctx, 2u, "Row only");
    (void)g_host->set_command_flags(g_host->ctx, 2u, CASCADE_COMMAND_FLAG_ROW_ONLY);
}

void hostAttach(const CascadeHostApi* h) {
    g_host = h;
    addCommands();
    tickOnce();
}

const CascadeHostClientApi kHostClient = {
    static_cast<uint32_t>(sizeof(CascadeHostClientApi)),
    &hostAttach,
};

// A panel, only because the host will not load a module whose one capability is the host table. It reads nothing.
int g_panelHandle = 0;
void* panelCreate(void) { return &g_panelHandle; }
uint32_t panelColumns(void*, char headings[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]) {
    std::snprintf(headings[0], CASCADE_PANEL_CELL_CHARS, "%s", "Settings follow");
    return 1u;
}
int32_t panelRows(void*, CascadePanelRow*, uint32_t) { return 0; }
void panelDestroy(void*) {}

const CascadePanelApi kPanel = {
    static_cast<uint32_t>(sizeof(CascadePanelApi)), "Settings follow", &panelCreate, &panelColumns, &panelRows, &panelDestroy,
};

const CascadeCapabilityEntry kCapabilities[] = {
    {CASCADE_CAP_PANEL, static_cast<uint32_t>(sizeof(CascadePanelApi)), &kPanel},
    {CASCADE_CAP_HOST_CLIENT, static_cast<uint32_t>(sizeof(CascadeHostClientApi)), &kHostClient},
};

const CascadePluginDesc kDesc = {
    static_cast<uint32_t>(sizeof(CascadePluginDesc)),
    CASCADE_PLUGIN_ABI_VERSION,
    SETTINGS_FOLLOW_NAME,
    SETTINGS_FOLLOW_VERSION,
    "FoxSDR tests",
    "PolyForm-Noncommercial-1.0.0",
    CASCADE_CAP_PANEL | CASCADE_CAP_HOST_CLIENT,
    static_cast<uint32_t>(sizeof(kCapabilities) / sizeof(kCapabilities[0])),
    kCapabilities,
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t hostAbiVersion) {
    if (hostAbiVersion != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    return &kDesc;
}

extern "C" CASCADE_PLUGIN_EXPORT void settings_follow_tick(char* out, uint32_t cap) {
    tickOnce();
    std::snprintf(out, cap, "%s|%s", g_station, g_zone);
}

extern "C" CASCADE_PLUGIN_EXPORT int32_t settings_follow_write(const char* key, const char* value) {
    if (g_host == nullptr || !CASCADE_HOST_HAS(g_host, settings_set)) { return CASCADE_API_DETACHED; }
    return g_host->settings_set(g_host->ctx, key, value);
}
