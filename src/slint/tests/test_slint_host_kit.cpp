// The plugin kit's pure logic (src/slint/kit_logic.hpp) against a STUB TABLE: the lists and facts a running engine would publish for a
// handful of plugins, filled by hand, and the rules the ImGui window applies to them held here - the list reader's joins, the fitted
// state's precedence and sentences, the chip words, the plugin-use table, the preset-lit test, the settings form's machine, the
// decoder-lines tail, the map pages' book-keeping. No Slint, no engine.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kit_logic.hpp"
#include "test_check.hpp"

#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace foxsdr::slintkit;

namespace {

#define EQ(a, b) do { ++g_checksRun; if (!((a) == (b))) { ++g_checksFailed; std::printf("FAIL %s:%d  %s == %s\n      got: %s\n", __FILE__, __LINE__, #a, #b, std::string(a).c_str()); } } while (0)

// A table of lists and facts a test fills in. Every list entry is a FoxListItem as read_list would fill it.
class StubTable : public TableReader {
public:
    std::map<std::uint32_t, std::vector<FoxListItem>> lists;
    std::map<std::string, std::string> facts;
    int listReads = 0;

    std::int32_t readList(std::uint32_t list, std::uint32_t index, FoxListItem* out) override {
        ++listReads;
        const auto it = lists.find(list);
        const std::int32_t n = it == lists.end() ? 0 : static_cast<std::int32_t>(it->second.size());
        if (out != nullptr && static_cast<std::int32_t>(index) < n) { *out = it->second[index]; }
        return n;
    }
    bool fact(const std::string& key, std::string& out) override {
        const auto it = facts.find(key);
        if (it == facts.end()) { out.clear(); return false; }
        out = it->second;
        return true;
    }
    FoxListItem& add(std::uint32_t list, std::uint64_t id, const char* name, const char* detail, std::uint32_t flags = 0, double v0 = 0, double v1 = 0, double v2 = 0, double v3 = 0) {
        FoxListItem it{};
        it.structSize = sizeof(it);
        it.id = id;
        std::snprintf(it.name, sizeof(it.name), "%s", name);
        std::snprintf(it.detail, sizeof(it.detail), "%s", detail);
        it.flags = flags;
        it.value[0] = v0; it.value[1] = v1; it.value[2] = v2; it.value[3] = v3;
        lists[list].push_back(it);
        return lists[list].back();
    }
};

// Four plugins: a fed text decoder with presets (APRS), an asleep picture decoder (APT), a stopped panel+instrument module (POCSAG) and a
// refused file (FT8 1.0 for a newer host); one user preset for APRS; one stale grant; two settings fields for APRS.
StubTable sample() {
    StubTable t;
    t.add(FOXAPI_LIST_PLUGINS, 1, "APRS / AX.25 Packet Decoder", "aprs-decoder-1.0.2-abi3-win-x64.dll", FOXAPI_ITEM_ACTIVE | FOXAPI_ITEM_TUNE_ALLOWED | FOXAPI_ITEM_MATCHED,
          CASCADE_CAP_DECODER | CASCADE_CAP_PRESET | CASCADE_CAP_SETTINGS_UI | CASCADE_CAP_HOST_CLIENT, 123456, 2, 1);
    t.add(FOXAPI_LIST_PLUGINS, 2, "NOAA Weather Pictures (APT)", "apt-decoder-1.0.0-abi3-win-x64.dll", FOXAPI_ITEM_ACTIVE, CASCADE_CAP_IMAGE_DECODER | CASCADE_CAP_PRESET, 0, 0, 4);
    t.add(FOXAPI_LIST_PLUGINS, 3, "POCSAG", "pocsag-decoder-1.0.5-abi3-win-x64.dll", FOXAPI_ITEM_ACTIVE | FOXAPI_ITEM_STOPPED,
          CASCADE_CAP_IQ_DECODER | CASCADE_CAP_PANEL | CASCADE_CAP_INSTRUMENT | CASCADE_CAP_PRESET, 0, 0, 2);
    t.add(FOXAPI_LIST_PLUGINS, 4, "ft8-decoder-1.0.0-abi3-win-x64.dll", "ft8-decoder-1.0.0-abi3-win-x64.dll", 0, 0, 0, 0, 0);
    t.add(FOXAPI_LIST_DECODERS, 1, "APRS / AX.25 Packet Decoder", "", FOXAPI_ITEM_ACTIVE | FOXAPI_ITEM_FED | FOXAPI_ITEM_MUTES);
    t.add(FOXAPI_LIST_DECODERS, 2, "NOAA Weather Pictures (APT)", "asleep: nothing is using it", 0);
    t.add(FOXAPI_LIST_DECODERS, 3, "POCSAG", "stopped by you", 0);
    t.add(FOXAPI_LIST_PRESETS, 0, "APRS Europe 144.800", "APRS / AX.25 Packet Decoder", 0, 144.8e6, 0, 0);
    t.add(FOXAPI_LIST_PRESETS, 1, "", "APRS / AX.25 Packet Decoder", 0, 144.39e6, 0, 12500);
    t.add(FOXAPI_LIST_PRESETS, 0, "NOAA 19 137.100", "NOAA Weather Pictures (APT)", FOXAPI_ITEM_DEVICE_CENTRE, 137.1e6, 0, 0);
    t.add(FOXAPI_LIST_USER_PRESETS, 7, "145.5000 MHz", "aprs-decoder", 0, 145.5e6, 0, 0);
    t.add(FOXAPI_LIST_MUTE_CAUSES, 0, "APRS / AX.25 Packet Decoder", "aprs-decoder-1.0.2-abi3-win-x64.dll", FOXAPI_ITEM_ACTIVE, 1);
    t.add(FOXAPI_LIST_STALE_GRANTS, 0, "old-tracker-0.9.0-abi3-win-x64.dll", "", FOXAPI_ITEM_REFUSED);
    t.add(FOXAPI_LIST_PLUGIN_COMMANDS, 4, "CLEAR LOG", "aprs-decoder-1.0.2-abi3-win-x64.dll");
    t.add(FOXAPI_LIST_PLUGIN_COMMANDS, 9, "SEND BEACON", "aprs-decoder-1.0.2-abi3-win-x64.dll");
    t.add(FOXAPI_LIST_PLUGIN_SETTINGS, 1, "Callsign filter", "aprs-decoder-1.0.2-abi3-win-x64.dll", 0, 0, 16);
    t.add(FOXAPI_LIST_PLUGIN_SETTINGS, 2, "Log to file", "aprs-decoder-1.0.2-abi3-win-x64.dll", 0, 2, 1);
    t.add(FOXAPI_LIST_STORE_BLOCKED, 0, "adsb-decoder-1.4.0-abi3-win-x64.dll", "needs FoxSDR 0.99");
    t.facts["fact.plugin.aprs-decoder-1.0.2-abi3-win-x64.dll.record"] = "aprs-decoder\t3\t1762128000\tvoice-data";
    t.facts["fact.plugin.aprs-decoder-1.0.2-abi3-win-x64.dll.version"] = "1.0.2";
    t.facts["fact.plugin.aprs-decoder-1.0.2-abi3-win-x64.dll.author"] = "FOX & SCHIRMYVER";
    t.facts["fact.plugin.aprs-decoder-1.0.2-abi3-win-x64.dll.path"] = "C:\\plugins\\aprs-decoder-1.0.2-abi3-win-x64.dll";
    t.facts["fact.plugin.aprs-decoder-1.0.2-abi3-win-x64.dll.notice"] = "bad checksum, frame dropped";
    t.facts["fact.plugin.pocsag-decoder-1.0.5-abi3-win-x64.dll.windows"] = "panel\tPager memory\ninstrument\tPOCSAG pager";
    t.facts["fact.plugin.ft8-decoder-1.0.0-abi3-win-x64.dll.error"] = "built for plugin ABI 5; this build is ABI 4";
    t.facts["fact.plugin.setting.1.spec"] = std::string("callsign_filter") + '\x1F' + "e.g. M0ABC";
    t.facts["fact.plugin.setting.1"] = "M0ABC";
    t.facts["fact.plugin.setting.2.spec"] = std::string("log_to_file") + '\x1F' + "";
    t.facts["fact.plugin.setting.2"] = "1";
    t.facts["fact.plugin.setting.1.choices"] = std::string("1") + '' + "PSK" + '' + "2" + '' + "Olivia";   // screen lane M, row 18: named choices on the first field only
    t.facts["fact.blocked.adsb-decoder-1.4.0-abi3-win-x64.dll.message"] = "adsb-decoder 1.4.0 is retired: needs FoxSDR 0.99";
    t.facts["fact.blocked.adsb-decoder-1.4.0-abi3-win-x64.dll.id"] = "adsb-decoder";
    t.facts["fact.mute.subject"] = "APRS / AX.25 Packet Decoder";
    t.facts["fact.mute.keptRunning"] = "1";
    t.facts["fact.plugin.lastDenied"] = "aprs-decoder-1.0.2-abi3-win-x64.dll";
    t.facts["fact.plugin.dir"] = "C:\\plugins";
    t.facts["fact.store.url"] = "https://example.test/index.json";
    return t;
}

const PluginRow& rowNamed(const KitLists& k, const char* name) {
    static const PluginRow none{};
    for (const PluginRow& r : k.rows) { if (r.name == name) { return r; } }
    return none;
}

}  // namespace

int main() {
    // ---- THE RUNNING PLUGINS (lane E18): what the strip on every page names ----
    {
        const auto plugin = [](const char* name, std::uint32_t caps, int runMode, bool loaded = true, bool asleep = false) {
            PluginRow r;
            r.name = name;
            r.file = std::string(name) + ".dll";
            r.caps = caps;
            r.runMode = runMode;
            r.loaded = loaded;
            r.stopped = runMode == 2;   // PLUGINS STOPPED
            r.asleep = asleep;
            return r;
        };
        const std::vector<PluginRow> rows = {
            plugin("Pinned", CASCADE_CAP_DECODER, 1),                                // started by a preset: runs, and starts next time
            plugin("Open", CASCADE_CAP_PANEL, 0),                                    // running because its page is open: AUTO, not next time
            plugin("Asleep", CASCADE_CAP_DECODER, 0, true, true),                    // fitted, nothing using it
            plugin("Stopped", CASCADE_CAP_DECODER, 2),
            plugin("Refused", CASCADE_CAP_DECODER, 1, false),                        // did not load
            plugin("Basemap", CASCADE_CAP_BASEMAP, 0),                               // nothing to start
        };
        const std::vector<RunningPlugin> running = runningPlugins(rows);
        CHECK(running.size() == 2);
        if (running.size() == 2) {
            CHECK(running[0].name == "Pinned" && running[0].file == "Pinned.dll" && running[0].startsNextTime);
            CHECK(running[1].name == "Open" && !running[1].startsNextTime);
        }
        std::vector<PluginRow> off = rows;
        off[0].switchedOff = true;                                                   // the guard switched it off: no instance anywhere
        CHECK(runningPlugins(off).size() == 1);
        CHECK(anyPluginCanRun(rows));
        CHECK(anyPluginCanRun({plugin("Stopped", CASCADE_CAP_DECODER, 2)}));         // the strip stays when nothing runs
        CHECK(!anyPluginCanRun({}));
        CHECK(!anyPluginCanRun({plugin("Basemap", CASCADE_CAP_BASEMAP, 0), plugin("Refused", CASCADE_CAP_DECODER, 1, false)}));
        CHECK(runningPlugins({}).empty());
    }
    // ---- FIELD FIXES B, FAULT 1: which ground a map page draws. The imagery plugin's Mercator tiles go under every map page EXCEPT a satellites page,
    // which stays on the equirectangular coastline (the classic window's rule); with no imagery plugin running nothing ever draws tiles ----
    {
        CHECK(mapDrawsTiles(true, false));                 // an aircraft / ship / station page with the plugin running: tiles
        CHECK(!mapDrawsTiles(true, true));                 // a satellites page: the coastline, whatever the plugin does
        CHECK(!mapDrawsTiles(false, false) && !mapDrawsTiles(false, true));   // no plugin running: never (nothing is fetched without it)
        CHECK(mapImageryUnused(true, true));               // the plugin runs and this page does not use it: the page says so
        CHECK(!mapImageryUnused(true, false) && !mapImageryUnused(false, true) && !mapImageryUnused(false, false));
    }
    // ---- USER BUG B: the map when the basemap's pictures cannot be fetched. The plugin's text lines are sorted into a CATEGORY (never the address); the note over the map says it in one sentence
    // while the view shows tiles of the basemap, none was painted and some are missing; it is gone when a tile is painted or when nothing is missing; the log line is the category only, once a minute ----
    {
        CHECK(classifyBasemapLine("request failed fetching http://127.0.0.1:9/3/2/2.png").kind == BasemapFault::Unreachable);
        CHECK(classifyBasemapLine("request failed fetching https://tile.example.org/3/2/2.png").kind == BasemapFault::Unreachable);
        CHECK(classifyBasemapLine("HTTP 403").kind == BasemapFault::Refused && classifyBasemapLine("HTTP 403").httpCode == 403);
        CHECK(classifyBasemapLine("tile 3/2/2: HTTP 429 fetching https://tile.example.org/3/2/2.png").httpCode == 429);
        CHECK(classifyBasemapLine("the request timed out").kind == BasemapFault::TimedOut);
        CHECK(classifyBasemapLine("serving tiles from https://tile.openstreetmap.org/0/0/0.png").kind == BasemapFault::None);   // not a failure
        CHECK(classifyBasemapLine("HTTP 200").kind == BasemapFault::None);
        CHECK(classifyBasemapLine("").kind == BasemapFault::None);
        // EVERY failure text the OpenMapTiles plugin can emit (its source, feat/plugins-merged src/openmaptiles/openmaptiles_plugin.cpp and include/http_get.h) lands in a category, never in None
        struct Row { const char* line; BasemapFault kind; int code; };
        const Row rows[] = {
            {"basemap: HTTP 403 fetching https://tile.example.org/3/2/2.png", BasemapFault::Refused, 403},
            {"basemap: HTTP 404 fetching https://tile.example.org/3/2/2.png", BasemapFault::Refused, 404},
            {"basemap: HTTP 500 fetching https://tile.example.org/3/2/2.png", BasemapFault::Refused, 500},
            {"basemap: HTTP 301 fetching https://tile.example.org/3/2/2.png", BasemapFault::Refused, 301},     // a redirect the plugin does not follow
            {"basemap: HTTP 204 fetching https://tile.example.org/3/2/2.png", BasemapFault::NotAPicture, 0},   // an answer with nothing in it
            {"basemap: empty response fetching https://tile.example.org/3/2/2.png", BasemapFault::NotAPicture, 0},
            {"basemap: response larger than the limit fetching https://tile.example.org/3/2/2.png", BasemapFault::NotAPicture, 0},
            {"basemap: a tile did not decode as a 256px image", BasemapFault::NotAPicture, 0},                 // a captive portal's or a proxy's page answering 200
            {"basemap: a tile in D:\\timeout\\refused is not a 256px image", BasemapFault::NotAPicture, 0},      // (a folder name with words in it is not read as a fault)
            {"basemap: overlay: an overlay tile did not decode as a 256px image fetching https://o.example.org/3/2/2.png", BasemapFault::NotAPicture, 0},
            {"basemap: overlay: HTTP 500 fetching https://o.example.org/3/2/2.png", BasemapFault::Refused, 500},
            {"basemap: timed out fetching https://tile.example.org/3/2/2.png", BasemapFault::TimedOut, 0},
            {"basemap: transfer took longer than the budget fetching https://tile.example.org/3/2/2.png", BasemapFault::TimedOut, 0},
            {"basemap: request failed fetching https://tile.example.org/3/2/2.png", BasemapFault::Unreachable, 0},
            {"basemap: request failed: Connection fetching https://tile.example.org/3/2/2.png", BasemapFault::Unreachable, 0},
            {"basemap: connect failed fetching https://tile.example.org/3/2/2.png", BasemapFault::Unreachable, 0},
            {"basemap: read failed fetching https://tile.example.org/3/2/2.png", BasemapFault::Unreachable, 0},
            {"basemap: WinHttpOpen failed fetching https://tile.example.org/3/2/2.png", BasemapFault::Unreachable, 0},
            {"basemap: response ended early (10 of 500 bytes) fetching https://tile.example.org/3/2/2.png", BasemapFault::Unreachable, 0},
            {"basemap: malformed URL fetching nonsense", BasemapFault::Other, 0},
            {"basemap: unsupported URL scheme fetching ftp://tile.example.org/3/2/2.png", BasemapFault::Other, 0},
            {"basemap: URL has no host fetching https:///3/2/2.png", BasemapFault::Other, 0},
            {"basemap: has neither url= nor offline_dir= - using the configured source", BasemapFault::Other, 0},
            {"basemap: imagery is switched off (url= is empty in C:\\x\\basemap.ini)", BasemapFault::Other, 0},
            {"basemap: there is no map source called 'x' - keeping 'default'", BasemapFault::Other, 0},
            {"basemap: something the plugin says that no table here has ever seen", BasemapFault::Other, 0},   // matches no shape: the generic category, not ignored
        };
        for (const Row& r : rows) {
            const BasemapFailure f = classifyBasemapLine(r.line);
            CHECK(f.kind == r.kind && f.httpCode == r.code);
            if (f.kind != r.kind) { std::fprintf(stderr, "  classify: %s -> %d, wanted %d\n", r.line, static_cast<int>(f.kind), static_cast<int>(r.kind)); }
        }
        // the plugin's notices are not failures, even with fault words in a custom address (review B2); a line that is not the plugin's and says nothing known is not a failure either
        CHECK(classifyBasemapLine("basemap: serving tiles from https://tiles.example.org/timeout/refused/{z}/{x}/{y}.png").kind == BasemapFault::None);
        CHECK(classifyBasemapLine("basemap: showing 'default' - (c) OpenStreetMap contributors").kind == BasemapFault::None);
        CHECK(classifyBasemapLine("basemap: map sources: default, resolve").kind == BasemapFault::None);
        CHECK(classifyBasemapLine("basemap: tiles from the folder D:\\unreachable").kind == BasemapFault::None);
        CHECK(classifyBasemapLine("basemap: overlay https://o.example.org/timeout.png at 60%").kind == BasemapFault::None);
        CHECK(classifyBasemapLine("something unrelated that happened").kind == BasemapFault::None);
        // the address after " fetching " is never read: a host named like a fault does not make one
        CHECK(classifyBasemapLine("basemap: HTTP 403 fetching https://timeout.example.org/refused.png").kind == BasemapFault::Refused);
        BasemapFailure refused;
        refused.kind = BasemapFault::Refused;
        refused.httpCode = 403;
        BasemapFailure unreachable;
        unreachable.kind = BasemapFault::Unreachable;
        BasemapFailure notPicture;
        notPicture.kind = BasemapFault::NotAPicture;
        // the sentence, one per category, in plain words and with nothing of an address in it
        CHECK(mapTilesNoteText(unreachable) == "Map pictures could not be loaded: the map server could not be reached. The built-in coastline is shown instead.");
        CHECK(mapTilesNoteText(refused) == "Map pictures could not be loaded: the map server answered with an error (HTTP 403). The built-in coastline is shown instead.");
        CHECK(mapTilesNoteText(BasemapFailure{}) == "Map pictures could not be loaded: the map source gave no picture. The built-in coastline is shown instead.");
        CHECK(mapTilesNoteText(notPicture) == "Map pictures could not be loaded: the map server sent something that is not a map picture. The built-in coastline is shown instead.");
        CHECK(mapTilesNoteText(unreachable).find("http") == std::string::npos && mapTilesNoteText(unreachable).find("127.0.0.1") == std::string::npos);
        CHECK(basemapFailureLogWords(refused) == "HTTP 403" && basemapFailureLogWords(unreachable) == "no connection" && basemapFailureLogWords(BasemapFailure{}) == "no reason given" && basemapFailureLogWords(notPicture) == "not a picture");
        // WHEN THE NOTE SHOWS (TilesNoteWatch). View A, every tile missing, none painted: nothing for 3 s, then the note with the category the plugin gave
        const std::string reached = mapTilesNoteText(unreachable);
        {
            TilesNoteWatch w;
            BasemapFailure seen = unreachable;
            seen.atMs = 100;
            const std::uint64_t viewA = mapViewKey(52.0, 0.0, 10.0, 800, 500);
            CHECK(w.update(true, viewA, 0, 6, 0, seen, 1000).empty());
            CHECK(w.update(true, viewA, 0, 6, 0, seen, 3999).empty());
            CHECK(w.update(true, viewA, 0, 6, 0, seen, 4000) == reached);                         // 3 s after the view began
            CHECK(w.update(true, viewA, 0, 6, 0, seen, 9000) == reached);                         // and it stays while nothing paints
            CHECK(w.update(true, viewA, 3, 3, 0, seen, 9033).empty());                            // the moment a tile paints it goes
            CHECK(w.update(true, viewA, 3, 3, 0, seen, 20000).empty());
        }
        {   // the real plugin keeps a failed tile PENDING: pending counts as awaited too; with nothing pending or missing there is nothing to say
            TilesNoteWatch w;
            BasemapFailure seen = unreachable;
            seen.atMs = 5;
            CHECK(w.update(true, 1, 0, 0, 12, seen, 0).empty() && w.update(true, 1, 0, 0, 12, seen, 3000) == reached);
            TilesNoteWatch none;
            CHECK(none.update(true, 1, 0, 0, 0, seen, 0).empty() && none.update(true, 1, 0, 0, 0, seen, 10000).empty());
            TilesNoteWatch off;
            CHECK(off.update(false, 1, 0, 6, 0, seen, 0).empty() && off.update(false, 1, 0, 6, 0, seen, 10000).empty());   // no basemap on this page: never
        }
        {   // NO FLASHING (review B2): a zoom step with tiles arriving within a second shows no note, however stale an earlier failure is
            TilesNoteWatch w;
            BasemapFailure stale = unreachable;
            stale.atMs = 10;                                                                       // one old failure from early in the session
            const std::uint64_t z1 = mapViewKey(52.0, 0.0, 10.0, 800, 500), z2 = mapViewKey(52.0, 0.0, 5.0, 800, 500);
            CHECK(w.update(true, z1, 4, 0, 0, stale, 1000).empty());                              // painted
            bool any = false;
            for (std::int64_t t = 20000; t < 20990; t += 33) { any = any || !w.update(true, z2, 0, 0, 12, stale, t).empty(); }   // zoom step: the new view's tiles are pending...
            CHECK(!any);
            CHECK(w.update(true, z2, 5, 0, 7, stale, 21000).empty());                             // ...and arrive within a second
            for (std::int64_t t = 21033; t < 40000; t += 1000) { any = any || !w.update(true, z2, 12, 0, 0, stale, t).empty(); }
            CHECK(!any);                                                                           // never a note
            // a pan or a zoom starts the wait again, also after a long quiet time
            CHECK(w.update(true, z1, 0, 0, 12, stale, 50000).empty() && w.update(true, z1, 0, 0, 12, stale, 52999).empty());
            CHECK(!w.update(true, z1, 0, 0, 12, stale, 53000).empty());                           // (3 s with nothing painted: now it is an outage)
        }
        {   // A SECOND OUTAGE AFTER A RECOVERY, with no new failure line from the plugin (it reports three at most): the note, with the generic category
            TilesNoteWatch w;
            BasemapFailure first = unreachable;
            first.atMs = 100;
            const std::uint64_t v1 = mapViewKey(52.0, 0.0, 10.0, 800, 500), v2 = mapViewKey(52.0, 0.0, 5.0, 800, 500);
            CHECK(w.update(true, v1, 0, 6, 0, first, 0).empty());
            CHECK(w.update(true, v1, 0, 6, 0, first, 3000) == reached);                           // the first outage, with its category
            CHECK(w.update(true, v1, 4, 2, 0, first, 5000).empty());                              // recovery: a tile painted at 5000
            CHECK(w.update(true, v2, 0, 0, 12, first, 8000).empty());                             // a new view, nothing painted yet; the old failure line (at 100) is older than the last picture
            CHECK(w.update(true, v2, 0, 0, 12, first, 10999).empty());
            CHECK(w.update(true, v2, 0, 0, 12, first, 11000) == mapTilesNoteText(BasemapFailure{}));   // the generic category: "the map source gave no picture"
            BasemapFailure second = refused;                                                       // a failure line seen AFTER the last picture is used
            second.atMs = 9000;
            CHECK(w.update(true, v2, 0, 0, 12, second, 11033) == mapTilesNoteText(refused));
        }
        {   // the captive portal: its page decodes to nothing, the plugin says so once; its own wording
            TilesNoteWatch w;
            BasemapFailure portal = classifyBasemapLine("basemap: a tile did not decode as a 256px image");
            portal.atMs = 1;
            CHECK(w.update(true, 7, 0, 0, 12, portal, 0).empty());
            CHECK(w.update(true, 7, 0, 0, 12, portal, 3000) == "Map pictures could not be loaded: the map server sent something that is not a map picture. The built-in coastline is shown instead.");
        }
        {   // the view's identity: a zoom step or a pan changes it, the creep of a followed aircraft and the same view do not
            const std::uint64_t k = mapViewKey(52.0, 0.0, 10.0, 800, 500);
            CHECK(k == mapViewKey(52.0, 0.0, 10.0, 800, 500));
            CHECK(k == mapViewKey(52.001, 0.001, 10.0, 800, 500));
            CHECK(k != mapViewKey(52.0, 0.0, 5.0, 800, 500) && k != mapViewKey(52.0, 0.0, 20.0, 800, 500));   // a zoom step
            CHECK(k != mapViewKey(52.0, 3.0, 10.0, 800, 500) && k != mapViewKey(57.0, 0.0, 10.0, 800, 500));  // a pan of a few cells
            CHECK(k != mapViewKey(52.0, 0.0, 10.0, 1000, 500));
        }
        LogGate gate(60000);
        CHECK(gate.allow(1000) && !gate.allow(1001) && !gate.allow(60999) && gate.allow(61000) && !gate.allow(61500));   // once a minute at most
    }
    // ---- the NEW lamp holds four seconds from the first sight of an event (the old window's kInstrumentNewHoldSec), the teleprinter prints the last named column (window gaps 3) ----
    {
        NewHold h;
        CHECK(!h.step(false, 5, 1000));                    // no reading: never lit, and nothing is remembered
        CHECK(h.step(true, 5, 1000));                      // the first sight of event 5: lit
        CHECK(h.step(true, 5, 4999));                      // 3999 ms on: still lit
        CHECK(!h.step(true, 5, 5000));                     // four seconds: out
        CHECK(!h.step(true, 5, 60000));                    // and it stays out while the event is the same one
        CHECK(h.step(true, 6, 60000));                     // a new event lights it again
        CHECK(!h.step(false, 6, 60001));                   // the reading went away
        CHECK(paperColumn(3, 8) == 2 && paperColumn(1, 8) == 0 && paperColumn(0, 8) == 7 && paperColumn(20, 8) == 7 && paperColumn(5, 0) == 0);
    }
    // ---- the reader's joins ----
    {
        StubTable t = sample();
        KitLists k;
        ReadOptions o; o.fittedFacts = true; o.settings = true; o.blocked = true;
        readKitLists(t, k, o);
        CHECK(k.rows.size() == 4);
        const PluginRow& aprs = rowNamed(k, "APRS / AX.25 Packet Decoder");
        CHECK(aprs.loaded && aprs.decoder && aprs.fed && aprs.mutes && aprs.tuneAllowed && aprs.matched);
        CHECK(aprs.runId == "aprs-decoder");
        CHECK(aprs.category == "voice-data");
        CHECK(aprs.hasRecord && aprs.catalogueKey == "aprs-decoder" && aprs.abiVersion == 3 && aprs.fittedAtUnix == 1762128000);
        CHECK(aprs.presets.size() == 3 && aprs.ownPresets == 2);
        CHECK(aprs.presets[0].label == "APRS Europe 144.800" && aprs.presets[0].hz == 144.8e6 && !aprs.presets[0].mine);
        CHECK(aprs.presets[1].label == "APRS / AX.25 Packet Decoder");   // an empty label falls back to the plugin's name
        CHECK(aprs.presets[1].bwHz == 12500 && aprs.presets[1].index == 1);
        CHECK(aprs.presets[2].mine && aprs.presets[2].index == 1000 && aprs.presets[2].label == "145.5000 MHz");
        CHECK(aprs.commands.size() == 2 && aprs.commands[1].id == 9 && aprs.commands[1].label == "SEND BEACON");
        CHECK(aprs.version == "1.0.2" && aprs.author == "FOX & SCHIRMYVER" && aprs.notice == "bad checksum, frame dropped");
        const PluginRow& apt = rowNamed(k, "NOAA Weather Pictures (APT)");
        CHECK(apt.asleep && apt.runMode == 0 && apt.decoder && !apt.fed && apt.idle == "asleep: nothing is using it");
        CHECK(apt.presets.size() == 1 && apt.presets[0].deviceCentre);
        const PluginRow& pocsag = rowNamed(k, "POCSAG");
        CHECK(pocsag.stopped && pocsag.runMode == 2 && pocsag.panelTitle == "Pager memory" && pocsag.instrumentTitle == "POCSAG pager");
        const PluginRow& ft8 = rowNamed(k, "ft8-decoder-1.0.0-abi3-win-x64.dll");
        CHECK(!ft8.loaded && ft8.error == "built for plugin ABI 5; this build is ABI 4");
        CHECK(k.muteCauses.size() == 1 && k.muteCauses[0].key == "aprs-decoder-1.0.2-abi3-win-x64.dll");
        CHECK(k.staleGrants.size() == 1 && k.staleGrants[0].refused);
        CHECK(k.settings.size() == 1 && k.settings[0].file == aprs.file && k.settings[0].fields.size() == 2);
        CHECK(k.settings[0].fields[0].key == "callsign_filter" && k.settings[0].fields[0].placeholder == "e.g. M0ABC" && k.settings[0].fields[0].value == "M0ABC" && k.settings[0].fields[0].maxLength == 16);
        CHECK(k.settings[0].fields[1].kind == 2 && k.settings[0].fields[1].value == "1" && k.settings[0].fields[1].id == 2);
        // screen lane M (row 18): the choices are carried with the field that has them, and only that one
        CHECK(k.settings[0].fields[0].choices == std::string("1") + '' + "PSK" + '' + "2" + '' + "Olivia" && k.settings[0].fields[1].choices.empty());
        {
            const auto ch = parseChoices(k.settings[0].fields[0].choices);
            CHECK(ch.size() == 2 && ch[0].first == "1" && ch[0].second == "PSK" && ch[1].first == "2" && ch[1].second == "Olivia");
            CHECK(parseChoices("").empty());                                                                          // the plain box
            CHECK(parseChoices(std::string("a") + '' + "b").size() == 2 && parseChoices(std::string("a") + '' + "b")[1].second == "b");   // no US: the value is the label
            CHECK(parseChoices(std::string("") + '' + "no value" + '' + "v" + '' + "ok").size() == 1);   // an empty value is skipped
            CHECK(parseChoices(std::string("v") + '' + "").front().second == "v");                                // an empty label shows its value
            std::string many;
            for (int i = 0; i < 40; ++i) { many += std::to_string(i + 1) + '' + "x" + ''; }
            CHECK(parseChoices(many).size() == 32);                                                                   // at most 32 options a field
        }
        CHECK(k.blocked.size() == 1 && k.blocked[0].message == "adsb-decoder 1.4.0 is retired: needs FoxSDR 0.99" && k.blocked[0].id == "adsb-decoder");
        CHECK(k.muteSubject == "APRS / AX.25 Packet Decoder" && k.muteKeptRunning && k.lastDenied == aprs.file && k.pluginDir == "C:\\plugins");
        CHECK(k.catalogueUrl == "https://example.test/index.json");
        CHECK(fileForName(k.rows, "POCSAG") == "pocsag-decoder-1.0.5-abi3-win-x64.dll");
        CHECK(fileForName(k.rows, "ft8-decoder-1.0.0-abi3-win-x64.dll").empty());   // a refused file is never a loaded name
        CHECK(rowByFile(k.rows, "apt-decoder-1.0.0-abi3-win-x64.dll") == &apt);
        CHECK(settingsFor(k.settings, aprs.file) == &k.settings[0] && settingsFor(k.settings, "x") == nullptr);
        // without the fitted facts the facts are not read at all
        StubTable t2 = sample();
        KitLists k2;
        readKitLists(t2, k2, ReadOptions{});
        CHECK(rowNamed(k2, "APRS / AX.25 Packet Decoder").version.empty() && rowNamed(k2, "APRS / AX.25 Packet Decoder").commands.empty());
        CHECK(k2.settings.empty() && k2.blocked.empty());
    }

    // ---- the fitted state's precedence, words and sentences ----
    {
        StubTable t = sample();
        KitLists k;
        ReadOptions o; o.fittedFacts = true;
        readKitLists(t, k, o);
        const PluginRow& aprs = rowNamed(k, "APRS / AX.25 Packet Decoder");
        const PluginRow& apt = rowNamed(k, "NOAA Weather Pictures (APT)");
        const PluginRow& pocsag = rowNamed(k, "POCSAG");
        const PluginRow& ft8 = rowNamed(k, "ft8-decoder-1.0.0-abi3-win-x64.dll");
        CHECK(fittedState(aprs, true) == FittedState::Fed);
        CHECK(fittedState(aprs, false) == FittedState::NotFed);   // the receiver's run state gates FED
        CHECK(fittedState(apt, true) == FittedState::Idle);
        CHECK(fittedState(pocsag, true) == FittedState::Stopped);
        CHECK(fittedState(ft8, true) == FittedState::Refused);
        PluginRow basemap; basemap.loaded = true; basemap.caps = CASCADE_CAP_BASEMAP;
        CHECK(fittedState(basemap, true) == FittedState::NoSignal);
        CHECK(std::string(fittedStateWord(FittedState::NotFed)) == "NOT DECODING");
        CHECK(std::string(fittedStateWord(FittedState::NoSignal)) == "TAKES NO SIGNAL");
        CHECK(fittedStateIndex(FittedState::Fed) == 0 && fittedStateIndex(FittedState::Refused) == 5);
        CHECK(fittedOffersStart(apt) && fittedOffersStart(pocsag) && !fittedOffersStart(aprs));
        CHECK(fittedStateSentence(ft8, true) == "built for plugin ABI 5; this build is ABI 4");
        CHECK(fittedStateSentence(aprs, false).find("starting the receiver is all this needs") != std::string::npos);
        CHECK(fittedStateSentence(apt, true).find("idle") != std::string::npos);
        PluginRow notFed = aprs; notFed.fed = false; notFed.idle = "the receiver is at 2.4 MS/s and it wants 48 kS/s";
        CHECK(fittedStateSentence(notFed, true) == notFed.idle);
        CHECK(fittedVerdictLine(true, "C:\\plugins").find("Read from C:\\plugins.") != std::string::npos);
        CHECK(fittedVerdictLine(false, "").find("No directory has been scanned.") != std::string::npos);
        CHECK(abiText(0, 4) == "not recorded" && abiText(4, 4) == "4, matches this build" && abiText(5, 4) == "5, this build needs 4");
        // drive fixes 3, item 11: a LOADED module with no install record has the build's ABI (the host refuses any other); one that is not loaded and has no record is not recorded
        CHECK(moduleAbiText(0, true, 4) == "4, matches this build" && moduleAbiText(0, false, 4) == "not recorded");
        CHECK(moduleAbiText(3, true, 4) == "3, this build needs 4" && moduleAbiText(4, true, 4) == "4, matches this build");
        CHECK(fittedDateText(0).empty() && fittedDateText(1762128000).compare(0, 7, "fitted ") == 0);
        const auto reach = reachRows(aprs.caps);
        CHECK(reach.size() == 4 && reach[0].key == "TEXT DECODER" && reach[2].key == "PRESETS" && reach[1].outward);
        CHECK(capsOfferKeepRunning(aprs.caps) && !capsOfferKeepRunning(CASCADE_CAP_AUDIO_PROCESSOR) && !capsOfferKeepRunning(CASCADE_CAP_HOST_CLIENT));
        CHECK(txPlateSentence(0, false).empty());
        CHECK(txPlateSentence(2, false) == "It has asked to transmit and is not allowed to.");
        CHECK(txPlateSentence(2 | 32, true).compare(0, 5, "ARMED") == 0);
        CHECK(txPlateSentence(32 | 64, true).compare(0, 6, "ON AIR") == 0);
    }

    // ---- the chip words ----
    {
        cascade::core::HostImage img; img.width = 640; img.height = 480; img.complete = false;
        CHECK(imageChip(nullptr, true) == "IDLE" && imageChip(nullptr, false) == "WAIT" && imageChip(&img, false) == "RX");
        img.complete = true;
        CHECK(imageChip(&img, false) == "IMG");
        cascade::core::HostPanel panel; panel.rows.resize(7);
        CHECK(panelChip(nullptr) == "IDLE" && panelChip(&panel) == "7 ROW");
        cascade::core::HostInstrument pager; pager.kind = CASCADE_INSTRUMENT_PAGER; pager.have = true; pager.state.values[0] = 3;
        CHECK(instrumentChip(nullptr, false) == "IDLE" && instrumentChip(&pager, true) == "NEW" && instrumentChip(&pager, false) == "3 MSG");
        pager.have = false;
        CHECK(instrumentChip(&pager, false) == "WAIT");
        cascade::core::HostInstrument vor; vor.kind = CASCADE_INSTRUMENT_NAV_BEARING; vor.have = true; vor.state.values[0] = 274; vor.state.flags = CASCADE_INSTRUMENT_FLAG_LOCK;
        CHECK(instrumentChip(&vor, false) == "274");
        vor.state.flags = 0;
        CHECK(instrumentChip(&vor, false) == "NAV");
        cascade::core::HostInstrument fax; fax.kind = CASCADE_INSTRUMENT_FAX; fax.have = true; std::snprintf(fax.state.text[0], sizeof(fax.state.text[0]), "PICTURE");
        CHECK(instrumentChip(&fax, false) == "PICTURE");
        cascade::core::HostInstrument meter; meter.kind = CASCADE_INSTRUMENT_METER; meter.have = true; meter.rows.resize(12);
        CHECK(instrumentChip(&meter, false) == "12 MTR");
        cascade::core::HostInstrument printer; printer.kind = CASCADE_INSTRUMENT_TELEPRINTER; printer.have = true; std::snprintf(printer.state.text[0], sizeof(printer.state.text[0]), "G-EZBX");
        CHECK(instrumentChip(&printer, false) == "G-EZBX");
        // the four kinds added in 0.99.121 (OB1): the counter says LOCK while it holds a reading, the Morse decoder its speed, the tuner its mode, the strip chart RX
        cascade::core::HostInstrument counter; counter.kind = CASCADE_INSTRUMENT_COUNTER; counter.have = true;
        CHECK(instrumentChip(&counter, false) == "RX");
        counter.state.flags = CASCADE_INSTRUMENT_FLAG_LOCK;
        CHECK(instrumentChip(&counter, false) == "LOCK");
        cascade::core::HostInstrument morse; morse.kind = CASCADE_INSTRUMENT_MORSE; morse.have = true;
        CHECK(instrumentChip(&morse, false) == "RX");
        morse.state.flags = CASCADE_INSTRUMENT_FLAG_LOCK; morse.state.values[0] = 17.6;
        CHECK(instrumentChip(&morse, false) == "18 WPM");
        morse.state.values[0] = 0;
        CHECK(instrumentChip(&morse, false) == "RX");
        cascade::core::HostInstrument tuner; tuner.kind = CASCADE_INSTRUMENT_RADIO; tuner.have = true;
        CHECK(instrumentChip(&tuner, false) == "RX");
        std::snprintf(tuner.state.text[2], sizeof(tuner.state.text[2]), "DAB+");
        CHECK(instrumentChip(&tuner, false) == "DAB+");
        cascade::core::HostInstrument strip; strip.kind = CASCADE_INSTRUMENT_STRIP_CHART; strip.have = true;
        CHECK(instrumentChip(&strip, false) == "RX" && instrumentChip(&strip, true) == "NEW");
        cascade::core::HostInstrument other; other.kind = 42; other.have = true;
        CHECK(instrumentChip(&other, false) == "RX");
        CHECK(fittedChipWord(3, 28) == "3/28" && decodersChipWord(2) == "2 FED" && targetsChipWord(14) == "14 TGT");
    }

    // ---- the plugin-use table ----
    {
        StubTable t = sample();
        KitLists k;
        readKitLists(t, k, ReadOptions{});
        OpenWindows open;
        CHECK(pluginUseText(k.rows, open).empty());
        open.windows.insert(windowKey("instrument", "POCSAG", "POCSAG pager"));
        open.decoderOutput = true;
        const std::string text = pluginUseText(k.rows, open);
        // DRIVE FIXES 5, ITEM 1: the Decoder output page is a place to READ what is running; it asks for nothing. It used to report bit 8 for
        // every text decoder (aprs "8", pocsag "9"), which woke all 61 to 66 fitted decoders. Only the plugin whose own window is open is in use.
        CHECK(text == "pocsag-decoder-1.0.5-abi3-win-x64.dll\t1\n");
        {
            // Every route to the Decoder output page (Show decoder output, "+ Window", START on one text plugin, a preset) ends in open.decoderOutput:
            // none of them reports a plugin as used.
            OpenWindows outputOnly;
            outputOnly.decoderOutput = true;
            CHECK(pluginUseText(k.rows, outputOnly).empty());
        }
        OpenWindows map; map.mapPages.insert("APRS / AX.25 Packet Decoder");   // not a track source: no bit
        CHECK(pluginUseText(k.rows, map).empty());
        // THE RADAR SCOPE'S BIT (docs 6.57; FOXAPP_PLUGIN_USE_RADAR_SCOPE = 4): while the scope shows, EVERY track source is in use - an AUTO ADS-B plugin sleeps without it and the scope stays empty -
        // and nothing that is not a track source is
        {
            KitLists r;
            PluginRow tracks;
            tracks.loaded = true;
            tracks.file = "adsb-decoder-1.9.1-abi3-win-x64.dll";
            tracks.name = "ADS-B";
            tracks.caps = CASCADE_CAP_TRACK_SOURCE;
            PluginRow audio;
            audio.loaded = true;
            audio.file = "cw-decoder-1.1.0-abi3-win-x64.dll";
            audio.name = "CW";
            audio.caps = CASCADE_CAP_DECODER;
            r.rows.push_back(tracks);
            r.rows.push_back(audio);
            OpenWindows none;
            CHECK(pluginUseText(r.rows, none).empty());
            OpenWindows scope;
            scope.radarScope = true;
            CHECK(pluginUseText(r.rows, scope) == "adsb-decoder-1.9.1-abi3-win-x64.dll\t4\n");
            scope.mapPages.insert("ADS-B");   // the bits add: a map page and the scope together
            CHECK(pluginUseText(r.rows, scope) == "adsb-decoder-1.9.1-abi3-win-x64.dll\t6\n");
        }
        CHECK(windowBelongsTo(windowKey("image", "NOAA Weather Pictures (APT)"), "NOAA Weather Pictures (APT)"));
        CHECK(!windowBelongsTo(windowKey("panel", "POCSAG"), "POCSAG pager"));
        CHECK(windowBelongsTo(windowKey("instrument", "POCSAG", "POCSAG pager"), "POCSAG"));
    }

    // ---- presets: lit, tooltips, the save label ----
    {
        Preset p; p.hz = 144.8e6;
        CHECK(presetLit(p, 144.0e6, 144.8e6) && presetLit(p, 144.0e6, 144.804e6) && !presetLit(p, 144.0e6, 144.81e6));
        p.deviceCentre = true;
        CHECK(presetLit(p, 144.8e6, 100e6) && !presetLit(p, 144.0e6, 144.8e6));
        Preset wide; wide.hz = 1090e6; wide.bwHz = 2.4e6;
        CHECK(presetLit(wide, 0, 1091e6) && !presetLit(wide, 0, 1091.3e6));
        Preset none; none.hz = 0;
        CHECK(!presetLit(none, 0, 0));
        PluginRow text; text.name = "APRS"; text.caps = CASCADE_CAP_DECODER;
        CHECK(presetTooltip(text, p, false) == "Tune to 144.8000 MHz, start this plugin and open the Decoder output window");
        PluginRow pic; pic.name = "APT"; pic.caps = CASCADE_CAP_IMAGE_DECODER;
        CHECK(presetTooltip(pic, p, false) == "Tune to 144.8000 MHz, start this plugin and open its windows");
        PluginRow bare; bare.name = "X"; bare.caps = CASCADE_CAP_HOST_CLIENT;
        CHECK(presetTooltip(bare, p, false) == "Tune to 144.8000 MHz and start this plugin");
        CHECK(presetTooltip(text, p, true) == "Already tuned to this preset of APRS.");
        Preset mine; mine.mine = true; mine.hz = 145.5e6;
        CHECK(presetTooltip(text, mine, false) == "Tune to your preset for APRS. Right-click to forget it.");
        CHECK(presetSaveLabel(145.5e6) == "+ Save 145.5000 MHz as a preset");
    }

    // ---- the settings form's machine ----
    {
        CHECK(verdictFromAnswer(FOXAPI_OK, 0) == Verdict::Accepted && verdictFromAnswer(FOXAPI_NO_CHANGE, 0) == Verdict::Accepted);
        CHECK(verdictFromAnswer(-3, 2) == Verdict::NotANumber && verdictFromAnswer(-3, 4) == Verdict::StoreFull && verdictFromAnswer(FOXAPI_BUSY, 0) == Verdict::StoreError);
        CHECK(std::string(verdictSentence(Verdict::TooLong)) == "Not saved: longer than this field allows.");
        CHECK(std::string(verdictSentence(Verdict::Accepted)).empty());
        SettingsEdits e;
        CHECK(e.shown("f", "k", "old") == "old" && !e.pending("f", "k") && e.error("f", "k").empty());
        e.sent("f", "k", 77, "new");
        CHECK(e.pending("f", "k") && e.shown("f", "k", "old") == "new" && e.error("f", "k").empty());
        CHECK(!e.deliver(78, Verdict::Accepted));   // no box waits for that ticket
        CHECK(e.deliver(77, Verdict::Accepted) && !e.pending("f", "k"));
        CHECK(e.shown("f", "k", "old") == "new");   // held while the table catches up
        for (int i = 0; i < kSettingHoldTicks; ++i) { e.tick(); }
        CHECK(e.shown("f", "k", "old") == "old");
        e.sent("f", "k", 80, "3,x");
        CHECK(e.deliver(80, Verdict::NotANumber));
        CHECK(e.shown("f", "k", "old") == "old" && e.error("f", "k") == "Not saved: that is not a number.");
        e.sent("f", "k", 81, "4");                   // a new edit clears the old refusal while it is pending
        CHECK(e.error("f", "k").empty());
        e.refusedAtOnce("g", "z");
        CHECK(e.error("g", "z") == "Not saved: the store refused it." && e.size() == 2);
    }

    // ---- the decoder lines' tail ----
    {
        StubTable t;
        for (std::uint64_t id = 1; id <= 6; ++id) { t.add(FOXAPI_LIST_DECODER_LINES, id, "aprs", id == 3 ? "WARN  bad checksum" : id == 5 ? "ERROR lost sync" : "M0ABC>APRS"); }
        std::uint64_t lastId = 0;
        std::deque<DecoderLine> ring;
        CHECK(readDecoderLinesTail(t, lastId, ring, 500) == 6 && lastId == 6 && ring.size() == 6 && ring.front().id == 1 && ring.back().id == 6);
        CHECK(ring[2].tone == 1 && ring[4].tone == 2 && ring[0].tone == 0 && ring[0].plugin == "aprs");
        CHECK(readDecoderLinesTail(t, lastId, ring, 500) == 0);   // nothing newer
        t.add(FOXAPI_LIST_DECODER_LINES, 7, "aprs", "newer");
        t.add(FOXAPI_LIST_DECODER_LINES, 8, "aprs", "newest");
        CHECK(readDecoderLinesTail(t, lastId, ring, 4) == 2 && ring.size() == 4 && ring.front().id == 5 && ring.back().text == "newest" && lastId == 8);
        CHECK(lineTone("WARN  x") == 1 && lineTone("ERROR x") == 2 && lineTone("INFO  x") == 0 && lineTone("warning") == 0);
    }

    // ---- the map pages ----
    {
        StubTable t = sample();
        KitLists k;
        readKitLists(t, k, ReadOptions{});
        std::vector<MapPage> pages;
        syncMapPages(pages, {"ADS-B", "AIS"}, k.rows);
        CHECK(pages.size() == 2 && pages[0].plugin == "ADS-B" && !pages[0].open);
        pages[0].open = true; pages[0].spanDeg = 2.5;
        syncMapPages(pages, {"AIS", "ADS-B"}, k.rows);   // the order of the names does not reorder or reset the pages
        CHECK(pages.size() == 2 && pages[0].plugin == "ADS-B" && pages[0].open && pages[0].spanDeg == 2.5);
        syncMapPages(pages, {"AIS"}, k.rows);
        CHECK(pages.size() == 1 && pages[0].plugin == "AIS" && findMapPage(pages, "ADS-B") == nullptr && findMapPage(pages, "AIS") == &pages[0]);
        std::vector<cascade::core::HostTrack> tracks(2);
        tracks[0].t.latDeg = 51.0; tracks[0].t.lonDeg = -1.0;
        tracks[1].t.latDeg = 52.0; tracks[1].t.lonDeg = 1.0;
        double lat = 0, lon = 0, span = 0;
        CHECK(fitView(tracks, lat, lon, span, 1.5));
        CHECK_NEAR(lat, 51.5, 1e-9);
        CHECK_NEAR(lon, 0.0, 1e-9);
        CHECK(span > 2.0 && span < 3.0);
        std::vector<cascade::core::HostTrack> unplaced(1);
        unplaced[0].t.flags = CASCADE_TRACK_FLAG_NO_POSITION; unplaced[0].t.latDeg = 0; unplaced[0].t.lonDeg = 0;
        CHECK(!fitView(unplaced, lat, lon, span, 1.5));
        CHECK(imageTitle("APT") == "APT image" && mapTitle("ADS-B") == "ADS-B map");
        CHECK(countText(14, 14, 0) == "14 targets" && countText(1, 1, 0) == "1 target" && countText(3, 14, 2) == "3 of 14 targets, 2 heard without a position");
    }

    // ---- "Stop following?" (window gaps lane 4, rows 372, 1719 to 1721): a drag while following asks and does not pan ----
    {
        MapPage pg;
        pg.plugin = "ADS-B";
        CHECK(mapDragPans(pg) && !pg.followAsk && !mapFollowAskShown(pg));       // nothing followed: the drag pans, nothing is asked
        pg.followedId = "4CA7B4";
        CHECK(!mapDragPans(pg));                                                  // a followed target: the drag does not pan ...
        CHECK(pg.followAsk && mapFollowAskShown(pg));                            // ... it asks
        mapFollowAnswer(pg, false);                                               // Keep following: the question goes, the target stays
        CHECK(!pg.followAsk && !mapFollowAskShown(pg) && pg.followedId == "4CA7B4");
        CHECK(!mapDragPans(pg) && mapFollowAskShown(pg));                        // the next drag asks again
        mapFollowAnswer(pg, true);                                                // Stop following: the target is let go
        CHECK(!pg.followAsk && pg.followedId.empty() && !mapFollowAskShown(pg));
        CHECK(mapDragPans(pg));                                                   // and the map moves freely again
        pg.followAsk = true;                                                      // a question left over after the target went away is not shown
        CHECK(!mapFollowAskShown(pg));
    }


    // ---- SCREEN STAGE S6: where each decoder runs, and the Runs-on picker's model ----
    {
        StubTable t = sample();
        t.facts["fact.plugin.aprs-decoder-1.0.2-abi3-win-x64.dll.radio"] = "3";
        t.facts["fact.plugin.pocsag-decoder-1.0.5-abi3-win-x64.dll.radio"] = "9";   // out of range reads as radio 1
        KitLists k;
        readKitLists(t, k, ReadOptions{});
        const PluginRow* aprs = rowByFile(k.rows, "aprs-decoder-1.0.2-abi3-win-x64.dll");
        const PluginRow* pocsag = rowByFile(k.rows, "pocsag-decoder-1.0.5-abi3-win-x64.dll");
        const PluginRow* apt = rowByFile(k.rows, "apt-decoder-1.0.0-abi3-win-x64.dll");
        CHECK(aprs != nullptr && pocsag != nullptr && apt != nullptr);
        if (aprs != nullptr && pocsag != nullptr && apt != nullptr) {
            CHECK(aprs->radio == 3 && pocsag->radio == 1 && apt->radio == 1);   // placed on radio 3; out of range and unplaced are radio 1
            // one radio open: no picker, whatever the plugin is
            CHECK(!runsOnFor(*aprs, 0x1u).shown() && !runsOnFor(*aprs, 0u).shown());
            // three radios open (1, 2, 4): one key each, the plugin's own lit; radio 3 is not open, so a plugin placed there reads as radio 1
            RunsOnModel m = runsOnFor(*aprs, 0x1u | 0x2u | 0x8u);
            CHECK(m.shown() && m.keys.size() == 3 && m.current == 1);
            CHECK(m.keys[0].radio == 1 && m.keys[0].on && m.keys[1].radio == 2 && !m.keys[1].on && m.keys[2].radio == 4 && !m.keys[2].on);
            m = runsOnFor(*aprs, 0x1u | 0x4u);   // radios 1 and 3 open: the plugin is on radio 3
            CHECK(m.shown() && m.current == 3 && m.keys.size() == 2 && !m.keys[0].on && m.keys[1].on && m.keys[1].radio == 3);
            // a plugin that transmits stays on radio 1: no picker (the engine would answer UNSUPPORTED)
            PluginRow tx = *aprs;
            tx.caps |= CASCADE_CAP_TX_AUDIO;
            CHECK(!runsOnFor(tx, 0xFFu).shown());
            // eight radios: eight keys
            CHECK(runsOnFor(*aprs, 0xFFu).keys.size() == 8);
            // a module that is not loaded, or is not a decoder, has none
            PluginRow off = *aprs;
            off.loaded = false;
            CHECK(!runsOnFor(off, 0xFFu).shown());
            PluginRow notDec = *aprs;
            notDec.decoder = false;
            CHECK(!runsOnFor(notDec, 0xFFu).shown());
        }
    }

    // ---- THE ONE "OPEN" (lane E34): which page of a fitted plugin it brings to the front: the table page, then the instrument, then the picture, then the map; the module's own page when there is
    // none of those, when the module is stopped or refused (Open starts nothing: START is on that page), or when the only page is the map and the press came from a map that is empty ----
    {
        PluginRow r;
        r.loaded = true;
        r.caps = CASCADE_CAP_DECODER | CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_PANEL;
        CHECK(openTargetOf(r, false) == OpenTarget::Panel && openTargetOf(r, true) == OpenTarget::Panel);
        r.caps = CASCADE_CAP_INSTRUMENT | CASCADE_CAP_IMAGE_DECODER | CASCADE_CAP_TRACK_SOURCE;
        CHECK(openTargetOf(r, false) == OpenTarget::Instrument);
        r.caps = CASCADE_CAP_IMAGE_DECODER | CASCADE_CAP_TRACK_SOURCE;
        CHECK(openTargetOf(r, false) == OpenTarget::Image);
        r.caps = CASCADE_CAP_IQ_DECODER | CASCADE_CAP_TRACK_SOURCE;
        CHECK(openTargetOf(r, false) == OpenTarget::Map);
        CHECK(openTargetOf(r, true) == OpenTarget::Module);
        r.caps = CASCADE_CAP_DECODER;
        CHECK(openTargetOf(r, false) == OpenTarget::Module);
        r.caps = CASCADE_CAP_PANEL;
        r.asleep = true;   // idle: its pages open (opening one is what wakes it)
        CHECK(openTargetOf(r, false) == OpenTarget::Panel);
        r.asleep = false;
        r.stopped = true;
        CHECK(openTargetOf(r, false) == OpenTarget::Module);
        r.stopped = false;
        r.loaded = false;
        CHECK(openTargetOf(r, false) == OpenTarget::Module);
    }
    // ---- what a person can DO with a fitted plugin, as its store page's head says it: nothing for a plugin that is not fitted ----
    {
        CHECK(!pluginActionsOf(nullptr).shown);
        PluginRow r;
        r.loaded = true;
        r.caps = CASCADE_CAP_DECODER;
        PluginActions a = pluginActionsOf(&r);
        CHECK(a.shown && a.can_run && !a.offers_start);
        EQ(a.state, std::string("Fitted, started"));
        r.stopped = true;
        a = pluginActionsOf(&r);
        CHECK(a.shown && a.can_run && a.offers_start);
        EQ(a.state, std::string("Fitted, stopped"));
        r.stopped = false;
        r.stopped = false;
        r.asleep = true;
        a = pluginActionsOf(&r);
        CHECK(a.offers_start);
        EQ(a.state, std::string("Fitted, idle"));
        r.asleep = false;
        r.loaded = false;
        a = pluginActionsOf(&r);
        CHECK(a.shown && !a.can_run);
        EQ(a.state, std::string("Fitted, but the program refused this file"));
    }
    // ---- a plugin's map page with no marker says why, in one line ----
    {
        EQ(mapPageWhy("Pager Probe", true, 312), std::string("Pager Probe has a map output but has given no position (312 lines decoded)."));
        EQ(mapPageWhy("Pager Probe", true, 1), std::string("Pager Probe has a map output but has given no position (1 line decoded)."));
        EQ(mapPageWhy("Pager Probe", true, 0), std::string("Pager Probe has a map output but has given no position (0 lines decoded)."));
        EQ(mapPageWhy("Satellite Tracker", false, 0), std::string("Satellite Tracker has given no position."));
    }

    // STOP, THEN START (0.99.122, UT1 8): a stopped plugin's map page is removed and a new one, on the whole world, is made. The view the person had comes back.
    {
        std::vector<MapPage> pages;
        const std::vector<PluginRow> none;
        syncMapPages(pages, {"ADS-B"}, none);
        HeldMapView held;
        MapPage* pg = findMapPage(pages, "ADS-B");
        holdMapView(held, *pg);                                  // the face has framed it: the person's position, 6 degrees wide
        pg->centreLat = 51.5; pg->centreLon = -0.1; pg->spanDeg = 6.0; pg->viewFitted = true;
        CHECK(keepMapView(held, *pg));                           // remembered
        pg->centreLat = 52.0; pg->spanDeg = 2.0;                 // the person zooms and pans
        CHECK(keepMapView(held, *pg));
        syncMapPages(pages, {}, none);                           // Stop
        syncMapPages(pages, {"ADS-B"}, none);                    // Start
        pg = findMapPage(pages, "ADS-B");
        CHECK(pg->spanDeg == 180.0);
        CHECK(keepMapView(held, *pg));
        CHECK(pg->centreLat == 52.0 && pg->centreLon == -0.1 && pg->spanDeg == 2.0 && pg->viewFitted);
        std::vector<MapPage> other;
        syncMapPages(other, {"AIS"}, none);
        CHECK(!keepMapView(held, other[0]) && other[0].spanDeg == 180.0);   // another plugin's page takes nothing
    }
    // NOTHING HEARD, NO LOCATION (0.99.122, UT1 K16): the view the person zoomed to comes back after Stop and Start too, and the first aircraft does not take it from them.
    {
        std::vector<MapPage> pages;
        const std::vector<PluginRow> none;
        const auto restart = [&] { syncMapPages(pages, {}, none); syncMapPages(pages, {"ADS-B"}, none); return findMapPage(pages, "ADS-B"); };
        const auto nothing = [](MapPage&) { return false; };
        int framed = 0;
        const auto aircraft = [&](MapPage& p) { ++framed; p.centreLat = 48.0; p.centreLon = 2.0; p.spanDeg = 8.0; return true; };
        FaceMapView face;
        MapPage* pg = restart();
        tickFaceMapView(face, *pg, nothing);
        pg->centreLat = 51.0; pg->spanDeg = 4.5;                 // the person zooms
        tickFaceMapView(face, *pg, nothing);
        pg = restart();
        tickFaceMapView(face, *pg, nothing);
        CHECK(pg->centreLat == 51.0 && pg->spanDeg == 4.5);
        CHECK(pg->viewFitted);                                   // the map's own first fit leaves it too
        tickFaceMapView(face, *pg, aircraft);
        CHECK(pg->spanDeg == 4.5 && pg->centreLat == 51.0);      // theirs
        // the page is left and opened again: nothing of the last opening comes back
        face = {};
        pg = restart();
        tickFaceMapView(face, *pg, nothing);
        CHECK(pg->spanDeg == 180.0 && pg->centreLat == 20.0);
        // not touched: the first aircraft frames it, once, and that view is the one kept
        pg = restart();
        tickFaceMapView(face, *pg, nothing);
        framed = 0;
        tickFaceMapView(face, *pg, aircraft);
        tickFaceMapView(face, *pg, aircraft);
        CHECK(framed == 1 && pg->spanDeg == 8.0);
        pg = restart();
        tickFaceMapView(face, *pg, aircraft);
        CHECK(framed == 1 && pg->spanDeg == 8.0);
        // a view left from before this opening is not a move made in it
        face = {};
        pg->spanDeg = 3.0;
        tickFaceMapView(face, *pg, nothing);
        tickFaceMapView(face, *pg, nothing);
        framed = 0;
        tickFaceMapView(face, *pg, aircraft);
        CHECK(framed == 1 && pg->spanDeg == 8.0);
    }
    return testSummary("test_slint_host_kit");
}
