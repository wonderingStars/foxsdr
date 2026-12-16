/*
 * THE PATCH PAGE'S INFORMATION PANE, MOVED UP, IN THE REAL APPLICATION
 * (0.99.49 beta feedback). On a small laptop the patch page's information
 * column - "This patch can run", "Nothing selected", the help - took a
 * full-height strip of the canvas's width while the top right of the page,
 * beside the parts bin, sat empty. The rule is pinned in
 * tests/test_patch_page_layout.cpp; this runs cascade itself, at a small
 * laptop's 1366 x 768 and at 1920 x 1080, and checks what it drew (the
 * interface census):
 *
 *   still     nothing selected: the pane is in the top band, at its right,
 *             beside - not under - the parts bin, above the canvas, and of a
 *             fixed height; the canvas has the page's whole width below it;
 *             there is no inspector drawer;
 *   selected  a click on a node's title bar: the drawer with its controls
 *             appears at the canvas's right, the old column's width, and the
 *             canvas gives it exactly that room;
 *   folded    its fold key: the drawer is a narrow strip, the canvas has
 *             nearly the whole width back, and the key is inside the strip.
 *
 * The presses are the application's own input script, aimed from the census.
 * Isolated like every other test that starts the application; the patch's
 * radio is on the signal generator, switched off, and never started.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/config.hpp"
#include "core/patch_io.hpp"
#include "gui/patch_view_math.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
namespace pv = cascade::gui::patch;

namespace {

int pid() {
#if defined(_WIN32)
    return static_cast<int>(::GetCurrentProcessId());
#else
    return static_cast<int>(::getpid());
#endif
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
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

std::string exePath() {
#if defined(_WIN32)
    return std::string(CASCADE_APP_BINDIR) + "/cascade.exe";
#else
    return std::string(CASCADE_APP_BINDIR) + "/cascade";
#endif
}

std::string run(const std::string& cmd) {
    std::string out;
#if defined(_WIN32)
    FILE* p = _popen(("\"" + cmd + "\"").c_str(), "r");
#else
    FILE* p = popen(cmd.c_str(), "r");
#endif
    char buf[512];
    while (p != nullptr && std::fgets(buf, sizeof(buf), p) != nullptr) { out += buf; }
#if defined(_WIN32)
    if (p != nullptr) { _pclose(p); }
#else
    if (p != nullptr) { pclose(p); }
#endif
    return out;
}

struct Rect {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float cx() const { return (x0 + x1) * 0.5f; }
    float cy() const { return (y0 + y1) * 0.5f; }
};

struct Result {
    bool ok = false;
    std::set<std::string> items;
    std::map<std::string, Rect> rects;
    cascade::core::patch::LoadResult patch;  // what the application saved
    std::string view;                        // ...and its "view" line: where the canvas was left
};

constexpr int kFrames = 70;
fs::path g_dir;

// Two nodes, wired: a Radio on the generator, switched OFF so nothing opens,
// and a Channel. The view is as given.
std::string patchText(float panX, float panY) {
    std::ostringstream o;
    o << "foxsdr-patch 6\n"
      << "view " << panX << ' ' << panY << " 1\n"
      << "node 1 0 0 40 40 0 0 100000000 0 - siggen 2000000 1 -50 0 Radio\n"
      << "node 2 1 0 420 250 0 0 100100000 0 - - 0 0 -50 1 Channel\n"
      << "wire 1 0 2 0\n";
    return o.str();
}

Result once(const std::string& tag, const std::string& script, const std::string& size,
            float panX = 0.0f, float panY = 0.0f, const std::string& language = "",
            const std::string& patch = "", const std::string& extra = "") {
    Result r;
    const fs::path cfg = g_dir / (tag + ".json");
    const fs::path census = g_dir / (tag + ".census");
    {
        std::ofstream f(cfg, std::ios::binary | std::ios::trunc);
        f << "{ \"telemetryEnabled\": false, \"updateCheckEnabled\": false, "
             "\"sourceKind\": \"siggen\", \"uiTheme\": \"today\", \"interfaceScale\": \"100\"";
        if (!language.empty()) { f << ", \"language\": \"" << language << "\""; }
        f << extra;
        f << " }\n";
    }
    const fs::path pp = g_dir / (tag + ".patch");
    {
        std::ofstream f(pp, std::ios::binary | std::ios::trunc);
        f << (patch.empty() ? patchText(panX, panY) : patch);
    }
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("FOXSDR_UI_CENSUS", census.string());
    setEnv("FOXSDR_WINDOW_SIZE", size);
    setEnv("FOXSDR_PATCH_FILE", pp.string());
    if (script.empty()) {
        setEnv("FOXSDR_INPUT_SCRIPT", "");
        setEnv("FOXSDR_SCRIPT_TRACE", "");
    } else {
        // A frame-by-frame record of what the scripted clicks did, kept with
        // the rest of a failed run: a click here was lost once in a few
        // hundred runs under ctest -j (2026-09-30), and the census, which only
        // shows how the run ENDED, could not say why.
        setEnv("FOXSDR_SCRIPT_TRACE", (g_dir / (tag + ".trace")).string());
        const fs::path sp = g_dir / (tag + ".script");
        std::ofstream f(sp);
        f << script;
        f.close();
        setEnv("FOXSDR_INPUT_SCRIPT", sp.string());
    }
    const std::string out =
        run("\"" + exePath() + "\" --frames " + std::to_string(kFrames) + " 2>&1");
    const bool rendered =
        out.find("rendered " + std::to_string(kFrames) + " frames") != std::string::npos;
    const bool written = out.find("ui census written") != std::string::npos;
    const bool scripted = script.empty() || out.find("script steps run") != std::string::npos;
    if (!rendered || !written || !scripted) {
        std::printf("  %s: the run did not finish cleanly:\n%s\n", tag.c_str(), out.c_str());
        return r;
    }
    {
        std::ifstream in(census);
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind("item ", 0) == 0) { r.items.insert(line.substr(5)); }
            if (line.rfind("rect ", 0) != 0) { continue; }
            std::istringstream ss(line.substr(5));
            std::string name;
            Rect rc;
            ss >> name >> rc.x0 >> rc.y0 >> rc.x1 >> rc.y1;
            r.rects[name] = rc;
        }
    }
    cascade::core::AppConfig saved;
    std::string err;
    if (!cascade::core::ConfigStore::load(cfg.string(), saved, err)) {
        std::printf("  %s: the saved config did not load: %s\n", tag.c_str(), err.c_str());
        return r;
    }
    r.patch = cascade::core::patch::parse(saved.patch);
    if (const std::size_t at = saved.patch.find("view "); at != std::string::npos) {
        r.view = saved.patch.substr(at, saved.patch.find('\n', at) - at);
    }
    r.ok = r.patch.ok && r.rects.count("patch:canvas") == 1;
    if (!r.ok) { std::printf("  %s: no saved patch or no canvas rectangle\n", tag.c_str()); }
    return r;
}

bool has(const Result& r, const char* rect) { return r.rects.count(rect) == 1; }

void atSize(const std::string& size) {
    std::printf("  at %s\n", size.c_str());
    const std::string tag = size;
    const Result still = once("still-" + tag, "", size);
    CHECK(still.ok);
    CHECK(has(still, "view:patch"));
    if (!still.ok || !has(still, "view:patch")) { return; }
    const Rect canvas = still.rects.at("patch:canvas");
    // THE CANVAS HAS THE PAGE'S WHOLE WIDTH: from the page's left, out to the
    // same edge as the pane - no column beside it.
    const Rect page = still.rects.at("view:patch");
    CHECK(canvas.x0 - page.x0 < 20.0f);
    CHECK(page.x1 - canvas.x1 < 20.0f);
    CHECK(still.items.count("patch:inspector") == 0);
    CHECK(!has(still, "patch:inspector"));
    CHECK(has(still, "patch:info"));
    if (!has(still, "patch:info")) { return; }
    const Rect info = still.rects.at("patch:info");
    std::printf("    info %.0f..%.0f x %.0f..%.0f, canvas %.0f..%.0f x %.0f..%.0f\n", info.x0,
                info.x1, info.y0, info.y1, canvas.x0, canvas.x1, canvas.y0, canvas.y1);

    // THE PANE IS IN THE TOP BAND, AT ITS RIGHT: above the canvas, flush with
    // the canvas's right edge, beside the transport and parts rows.
    CHECK(info.y1 <= canvas.y0);
    CHECK(std::fabs(info.x1 - canvas.x1) <= 2.0f);
    CHECK(info.x0 > canvas.x0 + (canvas.x1 - canvas.x0) * 0.4f);
    // ...of a fixed height, not a full-height column.
    CHECK(info.y1 - info.y0 >= pv::kPatchInfoMinH - 0.5f);
    CHECK(info.y1 - info.y0 < 200.0f);
    // ...and BESIDE the parts bin, never under it: every part key is left of
    // the pane and inside its band.
    for (int i = 0; i < 7; ++i) {
        const std::string key = "patchpart:" + std::to_string(i);
        CHECK(has(still, key.c_str()));
        if (!has(still, key.c_str())) { continue; }
        const Rect k = still.rects.at(key);
        CHECK(k.x1 < info.x0);
        CHECK(k.y1 <= canvas.y0);
    }

    // --- selected: the drawer with the node's controls ------------------------
    char script[160];
    std::snprintf(script, sizeof script, "20 screen %.0f %.0f\n22 down\n24 up\n26 screen %.0f %.0f\n",
                  canvas.x0 + 40.0f + 60.0f, canvas.y0 + 40.0f + pv::kHeaderHeight * 0.5f,
                  canvas.x0 + 30.0f, canvas.y1 - 30.0f);
    const Result sel = once("selected-" + tag, script, size);
    CHECK(sel.ok);
    CHECK(has(sel, "patch:inspector"));
    CHECK(has(sel, "patchinspfold"));
    if (!sel.ok || !has(sel, "patch:inspector") || !has(sel, "patchinspfold")) { return; }
    const Rect drawer = sel.rects.at("patch:inspector");
    const Rect selCanvas = sel.rects.at("patch:canvas");
    std::printf("    selected: drawer %.0f..%.0f, canvas to %.0f\n", drawer.x0, drawer.x1,
                selCanvas.x1);
    CHECK_NEAR(drawer.x1 - drawer.x0, pv::kPatchInspectorW, 1.0);
    CHECK(drawer.x0 > selCanvas.x1);
    CHECK(std::fabs(drawer.x1 - canvas.x1) <= 2.0f);
    CHECK(drawer.y0 >= info.y1);  // below the pane, beside the canvas
    CHECK_NEAR(selCanvas.x1, canvas.x1 - pv::kPatchInspectorW - pv::kPatchPaneGap, 1.0);
    // The pane stays where it was.
    CHECK_NEAR(sel.rects.at("patch:info").y1, info.y1, 0.5);
    const Rect fold = sel.rects.at("patchinspfold");
    CHECK(fold.x0 >= drawer.x0 && fold.x1 <= drawer.x1);

    // --- folded: a strip, and the canvas has its width back -------------------
    std::snprintf(script, sizeof script,
                  "20 screen %.0f %.0f\n22 down\n24 up\n30 screen %.0f %.0f\n32 down\n34 up\n"
                  "36 screen %.0f %.0f\n",
                  canvas.x0 + 40.0f + 60.0f, canvas.y0 + 40.0f + pv::kHeaderHeight * 0.5f,
                  fold.cx(), fold.cy(), canvas.x0 + 30.0f, canvas.y1 - 30.0f);
    const Result folded = once("folded-" + tag, script, size);
    CHECK(folded.ok);
    CHECK(has(folded, "patch:inspector"));
    if (!folded.ok || !has(folded, "patch:inspector")) { return; }
    const Rect strip = folded.rects.at("patch:inspector");
    std::printf("    folded: strip %.0f..%.0f, canvas to %.0f\n", strip.x0, strip.x1,
                folded.rects.at("patch:canvas").x1);
    CHECK_NEAR(strip.x1 - strip.x0, pv::kPatchInspectorFoldedW, 1.0);
    CHECK_NEAR(folded.rects.at("patch:canvas").x1,
               canvas.x1 - pv::kPatchInspectorFoldedW - pv::kPatchPaneGap, 1.0);
    const Rect key = folded.rects.at("patchinspfold");
    CHECK(key.x0 >= strip.x0 && key.x1 <= strip.x1);  // the way back is on the strip
}

bool overlaps(const Rect& a, const Rect& b) {
    return a.x0 < b.x1 - 0.5f && b.x0 < a.x1 - 0.5f && a.y0 < b.y1 - 0.5f && b.y0 < a.y1 - 0.5f;
}

// NOTHING LIES OVER THE TRANSPORT ROW (0.99.122): in a 1024 x 700 window the information pane was drawn over the PRESETS key and over the
// status line beside it. Where the row needs that room the pane goes below it; where there is room it stays at the top of the band.
void clearOfTheRow(const std::string& size, const std::string& language, bool roomBesideTheRow) {
    std::printf("  the row at %s, %s\n", size.c_str(), language.empty() ? "en" : language.c_str());
    const Result r = once("row-" + size + "-" + language, "", size, 0.0f, 0.0f, language);
    CHECK(r.ok);
    const bool drawn = has(r, "patch:info") && has(r, "patch:alloff") && has(r, "patchpresets") &&
                       has(r, "patch:status") && has(r, "view:patch");
    CHECK(drawn);
    if (!r.ok || !drawn) { return; }
    const Rect info = r.rects.at("patch:info");
    const Rect off = r.rects.at("patch:alloff");
    const Rect presets = r.rects.at("patchpresets");
    const Rect status = r.rects.at("patch:status");
    const Rect page = r.rects.at("view:patch");
    const Rect canvas = r.rects.at("patch:canvas");
    std::printf("    info %.0f..%.0f x %.0f..%.0f, presets to %.0f, status %.0f..%.0f x %.0f..%.0f, page to %.0f\n",
                info.x0, info.x1, info.y0, info.y1, presets.x1, status.x0, status.x1, status.y0, status.y1, page.x1);
    CHECK(!overlaps(info, off));
    CHECK(!overlaps(info, presets));
    CHECK(!overlaps(info, status));
    CHECK(status.x1 <= page.x1 + 0.5f);   // the whole line is on the page
    CHECK(info.y1 <= canvas.y0);
    CHECK(info.x1 <= page.x1 + 0.5f);
    CHECK(info.y1 - info.y0 >= pv::kPatchInfoMinH - 0.5f);
    for (int i = 0; i < 7; ++i) {
        const std::string key = "patchpart:" + std::to_string(i);
        if (has(r, key.c_str())) { CHECK(!overlaps(info, r.rects.at(key))); }
    }
    if (roomBesideTheRow) { CHECK(info.y0 <= off.y0); }   // as it was: the top of the band, beside the row
    else { CHECK(info.y0 >= status.y1); }                 // below the row
}

// "THIS PATCH IS EMPTY." is not said over a canvas that holds a node (the starter Radio); the rest of the help is.
void theStarterRadioIsNotAnEmptyPatch() {
    std::printf("  the starter radio alone\n");
    const std::string starter =
        "foxsdr-patch 6\nview 0 0 1\nnode 1 0 0 40 40 0 0 100000000 0 - siggen 2000000 1 -50 0 Radio\n";
    const Result r = once("starter", "", "1600x1000", 0.0f, 0.0f, "", starter);
    CHECK(r.ok);
    CHECK(r.items.count("patch:empty-help") == 1);
    CHECK(r.items.count("patch:empty-sentence") == 0);
    CHECK(r.items.count("patch:cannot-run") == 0);
}

// A PLUGIN'S NAME IS AS LONG AS ITS AUTHOR MADE IT (0.99.122): a decoder key wider than the room beside the help box ran under it, text on
// text. No key lies under the box at any size; a shortened one gives its whole name when pointed at; where there is room nothing changes.
void longNames(const std::string& size, const std::string& language, bool roomy) {
    std::printf("  long plugin names at %s, %s\n", size.c_str(), language.empty() ? "en" : language.c_str());
    const std::string tag = "long-" + size + "-" + language;
    const Result r = once(tag, "", size, 0.0f, 0.0f, language);
    CHECK(r.ok);
    CHECK(has(r, "patch:info"));
    if (!r.ok || !has(r, "patch:info")) { return; }
    const Rect info = r.rects.at("patch:info");
    const Rect page = r.rects.at("view:patch");
    int keys = 0;
    int shortened = 0;
    for (int i = 0; i < 8; ++i) {
        const std::string name = "patchdec:" + std::to_string(i);
        if (!has(r, name.c_str())) { continue; }
        ++keys;
        const Rect k = r.rects.at(name);
        std::printf("    key %d %.0f..%.0f x %.0f..%.0f, box %.0f..%.0f x %.0f..%.0f\n", i, k.x0, k.x1, k.y0, k.y1, info.x0, info.x1,
                    info.y0, info.y1);
        CHECK(!overlaps(info, k));
        CHECK(k.x1 <= page.x1 + 0.5f);
        if (r.items.count("patchdec:elided:" + std::to_string(i)) == 0) { continue; }
        ++shortened;
        char script[96];
        std::snprintf(script, sizeof script, "20 screen %.0f %.0f\n", k.cx(), k.cy());
        const Result hover = once(tag + "-hover" + std::to_string(i), script, size, 0.0f, 0.0f, language);
        CHECK(hover.ok);
        CHECK(hover.items.count("patchdec:tipname:" + std::to_string(i)) == 1);
    }
    CHECK(keys == 2);
    CHECK(!has(r, "patch:decoders"));             // two decoders fit: no room of their own, nothing scrolls
    if (roomy) { CHECK(shortened == 0); }         // both names are set whole
    else { CHECK(shortened >= 1); }               // the longer one cannot be
}

// A HUNDRED DECODERS INSTALLED (0.99.122): the keys took the whole page and no canvas was left, so nothing could be built. The canvas keeps
// about half of the page under the transport row; the keys scroll in their own room, every one of them still to be pressed.
std::size_t decoderNodes(const Result& r) {
    std::size_t n = 0;
    for (const cascade::core::patch::Node& node : r.patch.graph.nodes()) {
        if (node.kind == cascade::core::patch::NodeKind::Decoder) { ++n; }
    }
    return n;
}

void manyDecoders(const std::string& size, const std::string& language) {
    std::printf("  a hundred decoders at %s, %s\n", size.c_str(), language.empty() ? "en" : language.c_str());
    const std::string tag = "many-" + size + "-" + language;
    const Result still = once(tag, "", size, 0.0f, 0.0f, language);
    CHECK(still.ok);
    const bool drawn = has(still, "patch:info") && has(still, "patch:alloff") && has(still, "patchdec:0") && has(still, "patchdec:99");
    CHECK(drawn);
    if (!still.ok || !drawn) { return; }
    const Rect canvas = still.rects.at("patch:canvas");
    const Rect info = still.rects.at("patch:info");
    const float rowBottom = still.rects.at("patch:alloff").y0 + 49.0f;   // the transport row's foot
    const float share = (canvas.y1 - canvas.y0) / (canvas.y1 - rowBottom);
    std::printf("    canvas %.0f..%.0f (%.0f %% of the page under the row), box to %.0f\n", canvas.y0, canvas.y1, share * 100.0f, info.y1);
    CHECK(share >= 0.47f);
    CHECK(info.y1 <= canvas.y0);
    CHECK(has(still, "patchblueprints"));
    if (has(still, "patchblueprints")) { CHECK(still.rects.at("patchblueprints").y1 <= canvas.y0); }
    CHECK(has(still, "patch:decoders"));
    if (!has(still, "patch:decoders")) { return; }
    const Rect well = still.rects.at("patch:decoders");
    CHECK(well.y1 <= canvas.y0);
    CHECK(well.x1 < info.x0);
    CHECK(still.rects.at("patchdec:99").y0 >= well.y1);   // out of sight until scrolled to

    // --- the wheel over the keys scrolls the keys, not the canvas -------------
    char script[256];
    std::snprintf(script, sizeof script, "20 screen %.0f %.0f\n24 wheel -200\n", well.cx(), well.cy());
    const Result scrolled = once(tag + "-scrolled", script, size, 0.0f, 0.0f, language);
    CHECK(scrolled.ok);
    if (!scrolled.ok || !has(scrolled, "patchdec:99")) { return; }
    const Rect last = scrolled.rects.at("patchdec:99");
    std::printf("    room %.0f..%.0f, the last key after scrolling %.0f..%.0f\n", well.y0, well.y1, last.y0, last.y1);
    CHECK(last.y0 >= well.y0 - 0.5f && last.y1 <= well.y1 + 0.5f);
    CHECK(scrolled.view == still.view);
    CHECK(scrolled.rects.at("patch:canvas").y0 == canvas.y0);

    // --- its tip shows, and pressing it places its node on the canvas ---------
    std::snprintf(script, sizeof script, "20 screen %.0f %.0f\n24 wheel -200\n30 screen %.0f %.0f\n", well.cx(), well.cy(), last.cx(), last.cy());
    const Result tip = once(tag + "-tip", script, size, 0.0f, 0.0f, language);
    CHECK(tip.items.count("patchdec:tip:99") == 1);
    std::snprintf(script, sizeof script, "20 screen %.0f %.0f\n24 wheel -200\n30 screen %.0f %.0f\n34 down\n36 up\n", well.cx(), well.cy(),
                  last.cx(), last.cy());
    const Result pressed = once(tag + "-pressed", script, size, 0.0f, 0.0f, language);
    CHECK(pressed.ok);
    if (!pressed.ok) { return; }
    CHECK(decoderNodes(still) == 0);
    CHECK(decoderNodes(pressed) == 1);
    for (const cascade::core::patch::Node& node : pressed.patch.graph.nodes()) {
        if (node.kind != cascade::core::patch::NodeKind::Decoder) { continue; }
        CHECK(node.x >= 0.0f && node.x < canvas.x1 - canvas.x0);
        CHECK(node.y >= 0.0f && node.y < canvas.y1 - canvas.y0);
    }
}

// THE PICTURE ROW FOLDS as a map row does, instead of losing its last letters (German at 1024 cut "-Bild").
void pictureRowIsWhole(const std::string& size, const std::string& language) {
    std::printf("  the picture row at %s, %s\n", size.c_str(), language.empty() ? "en" : language.c_str());
    const Result r = once("rail-" + size + "-" + language, "", size, 0.0f, 0.0f, language, "", ", \"railBank\": 1");
    CHECK(r.ok);
    int cutRows = 0;
    for (const std::string& item : r.items) {
        if (item.rfind("raillabel:cut:", 0) != 0) { continue; }
        std::printf("    %s\n", item.c_str());
        if (item.find("Analogue TV") != std::string::npos || item.find("HF telegraphy") != std::string::npos) { ++cutRows; }
    }
    CHECK(cutRows == 0);
    bool drawn = false;
    for (const auto& [name, rc] : r.rects) { drawn = drawn || name.rfind("switchrow:Analogue", 0) == 0; }
    CHECK(drawn);                                 // the row is there to be judged
}

}  // namespace

int main(int argc, char** argv) {
    std::printf("test_patch_info_pane\n");
    g_dir = fs::temp_directory_path() / ("cascade-info-pane-" + std::to_string(pid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir / "appdata", ec);
    fs::create_directories(g_dir / "local", ec);
    fs::create_directories(g_dir / "diag", ec);
    setEnv("APPDATA", (g_dir / "appdata").string());
    setEnv("LOCALAPPDATA", (g_dir / "local").string());
    setEnv("XDG_CONFIG_HOME", (g_dir / "appdata").string());
    setEnv("XDG_DATA_HOME", (g_dir / "local").string());
    setEnv("XDG_STATE_HOME", (g_dir / "local").string());
    setEnv("FOXSDR_DIAG_DIR", (g_dir / "diag").string());
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL",
                            "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }
    setEnv("FOXSDR_SINGLE_VIEWPORT", "1");
    setEnv("FOXSDR_PATCH_START", "");

    atSize("1366x768");
    atSize("1920x1080");
    clearOfTheRow("1024x700", "", false);
    clearOfTheRow("1024x700", "de", false);
    clearOfTheRow("1600x1000", "", true);
    clearOfTheRow("1920x1080", "", true);
    theStarterRadioIsNotAnEmptyPatch();

    // two installed decoders with long names, from here on
    setEnv("FOXSDR_FAKE_PACKAGE", "FoxSDR.StoreTest_1.0.0.0_x64__test");   // the plugins folder is then the scratch one
    const fs::path plugins = g_dir / "local" / "foxsdr" / "plugins";
    fs::create_directories(plugins, ec);
    CHECK(argc >= 4);   // the two long-named modules and the one named after its file (tests/CMakeLists.txt)
    for (int a = 1; a < 3 && a < argc; ++a) {
        const fs::path dll = argv[a];
        fs::copy_file(dll, plugins / dll.filename(), fs::copy_options::overwrite_existing, ec);
        CHECK(!ec);
    }
    longNames("1024x700", "", false);
    longNames("1024x700", "de", false);
    longNames("1366x768", "", false);
    longNames("1366x768", "de", false);
    longNames("1600x1000", "", true);
    longNames("1600x1000", "de", true);
    pictureRowIsWhole("1024x700", "de");
    pictureRowIsWhole("1024x700", "");

    // a hundred of them
    fs::remove_all(plugins, ec);
    fs::create_directories(plugins, ec);
    for (int i = 0; argc >= 4 && i < 100; ++i) {
        char name[48];
        std::snprintf(name, sizeof name, "Stand-in decoder %03d", i);
        fs::copy_file(argv[3], plugins / (name + fs::path(argv[3]).extension().string()), ec);
        CHECK(!ec);
    }
    for (const char* size : {"1024x700", "1366x768", "1600x1000"}) {
        manyDecoders(size, "");
        manyDecoders(size, "de");
    }

    const int rc = testSummary("test_patch_info_pane");
    if (rc == 0) {
        fs::remove_all(g_dir, ec);
    } else {
        std::printf("  kept for inspection, with each scripted run's .trace: %s\n", g_dir.string().c_str());
    }
    return rc;
}
