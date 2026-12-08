/*
 * THE CLASSIC WINDOW'S "Channels" CONTROL, PRESSED IN THE REAL APPLICATION (lane CH1).
 *
 * The rules have their own tests (test_channel_ui, test_engine_api_channel_enter); this proves the drawing code reaches them. cascade.exe is run
 * bounded on the signal generator, pressed through its own input script (FOXSDR_INPUT_SCRIPT), tuned through FOXSDR_TUNE_HZ, and read back from
 * the interface census: "deck:channels.offer.<plan>.<n>" on any frame the offer is drawn, "deck:channels.plan.<plan>.<n>" on any frame the
 * control says it is on that channel, and the rectangle of every key.
 *
 * Isolated like every test that starts the application: its own config at volume 0, APPDATA / LOCALAPPDATA / XDG dirs in a scratch folder, the
 * null sound output, every report URL at a dead port.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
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

#include "test_check.hpp"

namespace fs = std::filesystem;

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
    ::SetEnvironmentVariableA(name, value.c_str());
    _putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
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

struct Census {
    bool ok = false;
    std::set<std::string> items;
    std::map<std::string, Rect> rects;
    bool has(const char* name) const { return items.count(name) == 1; }
    // any item that starts with `prefix`
    bool any(const std::string& prefix) const {
        const auto it = items.lower_bound(prefix);
        return it != items.end() && it->compare(0, prefix.size(), prefix) == 0;
    }
};

constexpr int kFrames = 150;
fs::path g_dir;

Census once(const std::string& tag, const std::string& tuneHz, const std::string& script, const std::string& look = "\"uiTheme\": \"today\"") {
    Census c;
    const fs::path cfg = g_dir / (tag + ".json");
    const fs::path outFile = g_dir / (tag + ".census");
    {
        std::ofstream f(cfg);
        f << "{ \"telemetryEnabled\": false, \"updateCheckEnabled\": false, \"sourceKind\": \"siggen\", \"volume\": 0, " << look << " }\n";
    }
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("FOXSDR_UI_CENSUS", outFile.string());
    setEnv("FOXSDR_TUNE_HZ", tuneHz);
    if (script.empty()) {
        setEnv("FOXSDR_INPUT_SCRIPT", "");
    } else {
        const fs::path sp = g_dir / (tag + ".script");
        std::ofstream f(sp);
        f << script;
        f.close();
        setEnv("FOXSDR_INPUT_SCRIPT", sp.string());
    }
    const std::string exe = std::string(CASCADE_APP_BINDIR) +
#if defined(_WIN32)
                            "/cascade.exe";
#else
                            "/cascade";
#endif
    const std::string out = run("\"" + exe + "\" --frames " + std::to_string(kFrames) + " 2>&1");
    const bool rendered = out.find("rendered " + std::to_string(kFrames) + " frames") != std::string::npos;
    const bool written = out.find("ui census written") != std::string::npos;
    const bool scripted = script.empty() || out.find("script steps run") != std::string::npos;
    if (!rendered || !written || !scripted) {
        std::printf("  %s: the run did not finish cleanly:\n%s\n", tag.c_str(), out.c_str());
        return c;
    }
    std::ifstream in(outFile);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }
        if (line.rfind("item ", 0) == 0) {
            c.items.insert(line.substr(5));
        } else if (line.rfind("rect ", 0) == 0) {
            std::istringstream ss(line.substr(5));
            std::string name;
            Rect r;
            ss >> name >> r.x0 >> r.y0 >> r.x1 >> r.y1;
            c.rects[name] = r;
        }
    }
    c.ok = !c.items.empty();
    return c;
}

std::string at(int frame, float x, float y) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "%d screen %.0f %.0f\n", frame, x, y);
    return buf;
}
std::string click(int frame, const Rect& r) {
    return at(frame, r.cx(), r.cy()) + std::to_string(frame + 2) + " down\n" + std::to_string(frame + 4) + " up\n";
}

// the control is on the deck and stands on none of the parts beside it
void checkStandsClear(const Census& c, const char* where) {
    CHECK(c.rects.count("deck:channels") == 1);
    CHECK(c.rects.count("deck:channels.key") == 1);
    if (c.rects.count("deck:channels") != 1) { return; }
    const Rect a = c.rects.at("deck:channels");
    for (const char* part : {"deck:stop", "deck:lamp0", "deck:lamp1", "deck:lamp2", "deck:lamp3", "deck:counter", "deck:bias", "deck:mute", "deck:mute.key"}) {
        if (c.rects.count(part) != 1) { continue; }
        const Rect b = c.rects.at(part);
        const bool over = a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
        if (over) { std::printf("  %s: the channels control lies on %s\n", where, part); }
        CHECK(!over);
    }
}

// the key is wholly inside a window of this size
void checkKeyInside(const Census& c, int w, int h, const char* where) {
    if (c.rects.count("deck:channels.key") != 1) { return; }
    const Rect k = c.rects.at("deck:channels.key");
    const bool inside = k.x0 >= 0 && k.y0 >= 0 && k.x1 <= static_cast<float>(w) && k.y1 <= static_cast<float>(h) && k.x1 > k.x0 && k.y1 > k.y0;
    if (!inside) { std::printf("  %s: the channels key is not inside the window: %.0f %.0f %.0f %.0f\n", where, k.x0, k.y0, k.x1, k.y1); }
    CHECK(inside);
}

// THE MUTE BANNER AS IT STANDS WHILE A PLUGIN'S OWN SOUND IS PLAYING ("Playing sound from <plugin>"), reached the way a user reaches it: the
// programme-audio fixture runs from the start on its preset, the radio is tuned away, the question is answered "Keep it running". The control then
// has to be clear of the banner and still answer a press, at the smallest window the program allows and at an ordinary one.
void withPlayingBanner() {
    const std::string run = ", \"centerHz\": 225648000, \"pluginRun\": { \"programme-audio\": \"always\" }";
    const std::string today = "\"uiTheme\": \"today\"" + run;
    const std::string xl = "\"uiTheme\": \"classic-xl\", \"counterScale\": 2, \"counterSwitches\": false, \"readingsScale\": 1.4" + run;
    struct Size { const char* name; int w; int h; };
    for (const Size size : {Size{"624x400", 624, 400}, Size{"1280x720", 1280, 720}}) {
        setEnv("FOXSDR_WINDOW_SIZE", size.name);
        for (const bool big : {false, true}) {
            const std::string& look = big ? xl : today;
            const std::string where = std::string("playing ") + size.name + (big ? " classic-xl" : " today");
            const std::string tag = std::string("play-") + size.name + (big ? "-xl" : "-today");

            // A bounded run opens with the receiver stopped, and nothing plays while it is: every run here presses START first.
            const Census idle = once(tag + "-idle", "27185000", "", look);
            if (idle.rects.count("deck:stop") != 1) { CHECK(!"the START key was drawn"); continue; }
            const std::string start = click(12, idle.rects.at("deck:stop"));

            const Census asked = once(tag + "-asked", "27185000", start, look);
            CHECK(asked.ok);
            CHECK(asked.has("deck:mute.playing"));
            checkStandsClear(asked, where.c_str());
            checkKeyInside(asked, size.w, size.h, where.c_str());
            if (asked.rects.count("mute.popup.keep") != 1 || asked.rects.count("deck:channels.key") != 1) {
                std::printf("  %s: no question to answer, or no key\n", where.c_str());
                CHECK(!"the question and the key were drawn");
                continue;
            }
            const std::string keep = start + click(60, asked.rects.at("mute.popup.keep"));

            // inside CB: one press on the offer enters channel 19, and next goes to 20, with the banner still up
            const Census on = once(tag + "-enter", "27185000", keep + click(85, asked.rects.at("deck:channels.key")), look);
            CHECK(on.has("deck:mute.playing"));
            CHECK(on.has("deck:channels.plan.cb-cept-40.19"));
            checkStandsClear(on, (where + ", on a channel").c_str());
            if (on.rects.count("deck:channels.up") != 1) { CHECK(!"the up key was drawn"); continue; }
            const Census next = once(tag + "-next", "27185000", keep + click(85, asked.rects.at("deck:channels.key")) + click(105, on.rects.at("deck:channels.up")), look);
            CHECK(next.has("deck:channels.plan.cb-cept-40.20"));

            // outside every plan: the key opens the plans and CB's first channel is chosen
            const Census off = once(tag + "-off", "100300000", start, look);
            CHECK(off.has("deck:mute.playing"));
            checkStandsClear(off, (where + ", off plan").c_str());
            if (off.rects.count("mute.popup.keep") != 1 || off.rects.count("deck:channels.key") != 1) { CHECK(!"the question and the key were drawn"); continue; }
            const std::string offKeep = start + click(60, off.rects.at("mute.popup.keep")) + click(85, off.rects.at("deck:channels.key"));
            const Census menu = once(tag + "-menu", "100300000", offKeep, look);
            CHECK(menu.rects.count("deck:channels.menu.cb-cept-40") == 1);
            if (menu.rects.count("deck:channels.menu.cb-cept-40") != 1) { continue; }
            const Census chosen = once(tag + "-choose", "100300000", offKeep + click(105, menu.rects.at("deck:channels.menu.cb-cept-40")), look);
            CHECK(chosen.has("deck:channels.plan.cb-cept-40.1"));
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    g_dir = fs::temp_directory_path() / ("cascade-channels-run-" + std::to_string(pid()));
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
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL", "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }
    setEnv("FOXSDR_CI_NULL_AUDIO", "1");
    setEnv("FOXSDR_FIRST_SOUND", "0");
    setEnv("FOXSDR_SINGLE_VIEWPORT", "1");
    setEnv("FOXSDR_WINDOW_SIZE", "1280x720");
    setEnv("FOXSDR_LANGUAGE", "en");

    // Tuned outside every plan: the key, and neither an offer nor a channel.
    const Census none = once("none", "100300000", "");
    CHECK(none.ok);
    CHECK(none.rects.count("deck:channels.key") == 1);
    CHECK(!none.any("deck:channels.offer."));
    CHECK(!none.any("deck:channels.plan."));

    // Tuned inside CB by hand: the offer names channel 19 and nothing is entered by itself.
    const Census offer = once("offer", "27185000", "");
    CHECK(offer.ok);
    CHECK(offer.has("deck:channels.offer.cb-cept-40.19"));
    CHECK(!offer.any("deck:channels.plan."));
    if (offer.rects.count("deck:channels.key") != 1) { return testSummary("test_channels_classic_run"); }
    const Rect offerKey = offer.rects.at("deck:channels.key");

    // One press on the offer: on CB 19.
    const Census on = once("enter", "27185000", click(60, offerKey));
    CHECK(on.ok);
    CHECK(on.has("deck:channels.plan.cb-cept-40.19"));
    CHECK(!on.has("deck:channels.plan.cb-cept-40.20"));
    if (on.rects.count("deck:channels.up") != 1 || on.rects.count("deck:channels.down") != 1 || on.rects.count("deck:channels.number") != 1 ||
        on.rects.count("deck:channels.leave") != 1) {
        CHECK(!"the on-plan keys were drawn");
        return testSummary("test_channels_classic_run");
    }
    const Rect up = on.rects.at("deck:channels.up");
    const Rect down = on.rects.at("deck:channels.down");
    const Rect number = on.rects.at("deck:channels.number");
    const Rect leave = on.rects.at("deck:channels.leave");

    // Next and previous.
    const Census next = once("next", "27185000", click(60, offerKey) + click(85, up));
    CHECK(next.has("deck:channels.plan.cb-cept-40.20"));
    CHECK(!next.has("deck:channels.plan.cb-cept-40.18"));
    const Census prev = once("prev", "27185000", click(60, offerKey) + click(85, down));
    CHECK(prev.has("deck:channels.plan.cb-cept-40.18"));
    CHECK(!prev.has("deck:channels.plan.cb-cept-40.20"));

    // The wheel over the number: away from you is the next channel, towards you the previous.
    const Census wheelUp = once("wheelup", "27185000", click(60, offerKey) + at(85, number.cx(), number.cy()) + "95 wheel 1\n");
    CHECK(wheelUp.has("deck:channels.plan.cb-cept-40.20"));
    CHECK(!wheelUp.has("deck:channels.plan.cb-cept-40.18"));
    const Census wheelDown = once("wheeldown", "27185000", click(60, offerKey) + at(85, number.cx(), number.cy()) + "95 wheel -1\n");
    CHECK(wheelDown.has("deck:channels.plan.cb-cept-40.18"));
    CHECK(!wheelDown.has("deck:channels.plan.cb-cept-40.20"));

    // Leave: the wheel afterwards steps nothing, because the control is no longer on a plan.
    const Census left = once("leave", "27185000", click(60, offerKey) + click(85, leave) + at(110, number.cx(), number.cy()) + "120 wheel 1\n");
    CHECK(left.has("deck:channels.plan.cb-cept-40.19"));
    CHECK(!left.has("deck:channels.plan.cb-cept-40.20"));

    // Type a channel: 40 is there, 41 is refused and says so.
    const Census typed = once("goto", "27185000", click(60, offerKey) + click(85, number) + "105 text 40\n115 key enter\n");
    CHECK(typed.has("deck:channels.plan.cb-cept-40.40"));
    CHECK(!typed.has("deck:channels.refused"));
    const Census refused = once("refused", "27185000", click(60, offerKey) + click(85, number) + "105 text 41\n115 key enter\n");
    CHECK(refused.has("deck:channels.refused"));
    CHECK(!refused.has("deck:channels.plan.cb-cept-40.41"));

    // From outside every plan: the key opens the plans, and choosing CB tunes its first channel.
    const Rect openKey = none.rects.at("deck:channels.key");
    const Census menu = once("menu", "100300000", click(60, openKey));
    CHECK(menu.rects.count("deck:channels.menu.cb-cept-40") == 1);
    CHECK(menu.rects.count("deck:channels.menu.marine-vhf-itu") == 1);
    CHECK(!menu.any("deck:channels.plan."));
    if (menu.rects.count("deck:channels.menu.cb-cept-40") == 1) {
        const Census chosen = once("choose", "100300000", click(60, openKey) + click(85, menu.rects.at("deck:channels.menu.cb-cept-40")));
        CHECK(chosen.has("deck:channels.plan.cb-cept-40.1"));
    }

    // The mute warning forced up, in the two layouts where it goes to different places: the control is still there, and clear of everything.
    setEnv("FOXSDR_FORCE_MUTE_BANNER", "ADS-B Decoder, AIS Decoder, APRS Decoder and Nearby Signal Catch");
    setEnv("FOXSDR_FORCE_BIAS_KEY", "accept");
    const std::string xl = "\"uiTheme\": \"classic-xl\", \"counterScale\": 2, \"counterSwitches\": false, \"readingsScale\": 1.4";
    for (const char* size : {"1600x1000", "1280x720"}) {
        setEnv("FOXSDR_WINDOW_SIZE", size);
        const std::string tag = std::string("muted-") + size;
        checkStandsClear(once(tag + "-xl", "27185000", "", xl), (tag + " classic-xl").c_str());
        checkStandsClear(once(tag + "-today", "27185000", ""), (tag + " today").c_str());
    }
    // ... and at the smallest window the program allows
    setEnv("FOXSDR_WINDOW_SIZE", "624x400");
    for (const bool big : {false, true}) {
        const std::string tag = std::string("muted-624x400") + (big ? "-xl" : "-today");
        const Census c = big ? once(tag, "27185000", "", xl) : once(tag, "27185000", "");
        checkStandsClear(c, tag.c_str());
        checkKeyInside(c, 624, 400, tag.c_str());
    }
    setEnv("FOXSDR_FORCE_MUTE_BANNER", "");
    setEnv("FOXSDR_FORCE_BIAS_KEY", "");

    // The real banner, with a plugin fitted that plays its own sound (the module is the argument).
    CHECK(argc >= 2);
    if (argc >= 2) {
        const fs::path plugins = g_dir / "local" / "foxsdr" / "plugins";
        fs::create_directories(plugins, ec);
#if defined(_WIN32)
        const char* file = "programme-audio-1.0.0-abi3-win-x64.dll";
#elif defined(__aarch64__)
        const char* file = "programme-audio-1.0.0-abi3-linux-arm64.so";
#else
        const char* file = "programme-audio-1.0.0-abi3-linux-x64.so";
#endif
        fs::copy_file(argv[1], plugins / file, fs::copy_options::overwrite_existing, ec);
        CHECK(!ec);
        setEnv("CASCADE_PLUGIN_DIR_TEST", plugins.string());   // that folder, whatever this build tree holds beside the exe
        withPlayingBanner();
    }

    const int rc = testSummary("test_channels_classic_run");
    if (rc == 0) { fs::remove_all(g_dir, ec); }
    return rc;
}
