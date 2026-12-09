// A REAL plugin module for the open-request tests (0.99.119): a panel whose rows are KEYS, the way TETRA Monitor's SOUND section is, and whose keys ask the host to open a
// web page or the plugin's own library folder (plugin_abi.h request_open_url / request_open_library_folder). Against the plugin ABI and nothing else.
//
// THE FAULT it reproduces: a user who pressed such a row saw nothing happen, because the host's confirmation was only at the foot of SYSTEM, "Needed libraries".
//
// Its panel ("Open Ask Panel", two columns), in order:
//   SOUND                          heading
//   Open the download page         key 1: request_open_url, an acceptable https address
//   Open that folder               key 2: request_open_library_folder
//   Ask for a plain web address    key 3: request_open_url with an http:// address, which the host refuses
//   Ask for another page           key 4: request_open_url, a second https address (the newest request replaces the first)
//   Ask for a long address         key 5: request_open_url, an acceptable address near the longest the host takes (it wraps to several lines)
//   This row is only text          no key
//
// A host opens NOTHING for any of these without the user's press; nothing here opens anything.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "plugin_abi.h"

namespace {

const CascadeHostApi* g_host = nullptr;
bool g_registered = false;
const char* const kLongUrl = "https://example.org/downloads/mbelib-neo/releases/download/version-3/windows-x64/libraries/mbelib-neo-with-its-companion-files-for-this-computer-and-its-checksums/mbelib-neo-windows.zip";
uint32_t g_asks = 0;   // how many requests the plugin has made, shown in a text row so a script can see that a press arrived
int32_t g_last = 0;    // what the host answered the last one

void registerCommands() {
    if (g_registered || g_host == nullptr || !CASCADE_HOST_HAS(g_host, add_command)) { return; }
    bool all = g_host->add_command(g_host->ctx, 1u, "Ask page") == CASCADE_API_OK;
    all = g_host->add_command(g_host->ctx, 2u, "Ask folder") == CASCADE_API_OK && all;
    all = g_host->add_command(g_host->ctx, 3u, "Ask plain") == CASCADE_API_OK && all;
    all = g_host->add_command(g_host->ctx, 4u, "Ask second") == CASCADE_API_OK && all;
    all = g_host->add_command(g_host->ctx, 5u, "Ask long") == CASCADE_API_OK && all;
    g_registered = all;
}

void hostAttach(const CascadeHostApi* h) {
    g_host = h;
    registerCommands();
}

const CascadeHostClientApi kHostClient = {static_cast<uint32_t>(sizeof(CascadeHostClientApi)), &hostAttach};

void takePresses() {
    if (g_host == nullptr || !CASCADE_HOST_HAS(g_host, poll_command)) { return; }
    uint32_t id = 0;
    while (g_host->poll_command(g_host->ctx, &id) == 1) {
        if (!CASCADE_HOST_HAS(g_host, request_open_url) || !CASCADE_HOST_HAS(g_host, request_open_library_folder)) { continue; }
        if (id == 1u) { g_last = g_host->request_open_url(g_host->ctx, "https://example.org/mbelib-neo/releases"); }
        else if (id == 2u) { g_last = g_host->request_open_library_folder(g_host->ctx); }
        else if (id == 3u) { g_last = g_host->request_open_url(g_host->ctx, "http://example.org/plain"); }
        else if (id == 4u) { g_last = g_host->request_open_url(g_host->ctx, "https://example.org/second"); }
        else if (id == 5u) { g_last = g_host->request_open_url(g_host->ctx, kLongUrl); }
        else { continue; }
        ++g_asks;
    }
}

int g_panelHandle = 0;
void* panelCreate(void) { return &g_panelHandle; }

uint32_t panelColumns(void*, char headings[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]) {
    std::snprintf(headings[0], CASCADE_PANEL_CELL_CHARS, "%s", "Field");
    std::snprintf(headings[1], CASCADE_PANEL_CELL_CHARS, "%s", "Value");
    return 2u;
}

void put(CascadePanelRow* out, uint32_t& n, uint32_t cap, uint32_t kind, uint32_t flags, const char* a, const char* b) {
    if (n >= cap) { return; }
    CascadePanelRow r;
    std::memset(&r, 0, sizeof r);
    r.kind = kind;
    r.flags = flags;
    std::snprintf(r.cells[0], CASCADE_PANEL_CELL_CHARS, "%s", a);
    std::snprintf(r.cells[1], CASCADE_PANEL_CELL_CHARS, "%s", b);
    out[n++] = r;
}

int32_t panelPollRows(void*, CascadePanelRow* out, uint32_t cap) {
    registerCommands();
    takePresses();
    uint32_t n = 0;
    put(out, n, cap, CASCADE_ROW_HEADING, 0u, "SOUND", "");
    put(out, n, cap, CASCADE_ROW_CELLS, CASCADE_ROW_KEY_FLAGS(1u), "Open the download page", "mbelib-neo");
    put(out, n, cap, CASCADE_ROW_CELLS, CASCADE_ROW_KEY_FLAGS(2u), "Open that folder", "for the two files");
    put(out, n, cap, CASCADE_ROW_CELLS, CASCADE_ROW_KEY_FLAGS(3u), "Ask for a plain web address", "not accepted");
    put(out, n, cap, CASCADE_ROW_CELLS, CASCADE_ROW_KEY_FLAGS(4u), "Ask for another page", "second");
    put(out, n, cap, CASCADE_ROW_CELLS, CASCADE_ROW_KEY_FLAGS(5u), "Ask for a long address", "long");
    char asked[CASCADE_PANEL_CELL_CHARS];
    std::snprintf(asked, sizeof asked, "%u asked, answer %d", static_cast<unsigned>(g_asks), static_cast<int>(g_last));
    put(out, n, cap, CASCADE_ROW_CELLS, 0u, "This row is only text", asked);
    return static_cast<int32_t>(n);
}

void panelDestroy(void*) {}

const CascadePanelApi kPanel = {static_cast<uint32_t>(sizeof(CascadePanelApi)), "Open Ask Panel", &panelCreate, &panelColumns, &panelPollRows, &panelDestroy};

const CascadeCapabilityEntry kCapabilities[] = {
    {CASCADE_CAP_PANEL, static_cast<uint32_t>(sizeof(CascadePanelApi)), &kPanel},
    {CASCADE_CAP_HOST_CLIENT, static_cast<uint32_t>(sizeof(CascadeHostClientApi)), &kHostClient},
};

const CascadePluginDesc kDesc = {
    static_cast<uint32_t>(sizeof(CascadePluginDesc)),
    CASCADE_PLUGIN_ABI_VERSION,
    "Open Ask Fixture",
    "1.0.0",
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
