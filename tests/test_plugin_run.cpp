// core/plugin_run.hpp: WHEN A FITTED PLUGIN RUNS (0.99.73).
//
// Everything here is pure: the three run states and their words, the plugin ID a state is kept
// under (and that a stop outlives an update because of it), the WANTED rule over every signal, the
// 30-second clock, and the capability questions that say which modules have a run state at all. The
// real application's use of these is tested in test_plugin_inuse_app.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdint>
#include <string>
#include <vector>

#include "core/plugin_abi.h"
#include "core/plugin_host.hpp"
#include "core/plugin_run.hpp"
#include "test_check.hpp"

using namespace cascade::core;

namespace {

constexpr std::int64_t k30s = kPluginDormantAfterMs;

// Every signal, one at a time, in the order of PluginUse (which is the order the log names them).
struct SignalRow {
    const char* name;
    void (*set)(PluginUse&);
    const char* words;  // what pluginUseSignal says for it alone
};

const SignalRow kSignals[] = {
    {"window", [](PluginUse& u) { u.window = true; }, "window open"},
    {"mapPage", [](PluginUse& u) { u.mapPage = true; }, "map page open"},
    {"radarScope", [](PluginUse& u) { u.radarScope = true; }, "radar scope showing"},
    {"patchNode", [](PluginUse& u) { u.patchNode = true; }, "patch node running"},
    {"playingAudio", [](PluginUse& u) { u.playingAudio = true; }, "playing audio"},
    {"decoderOutput", [](PluginUse& u) { u.decoderOutput = true; }, "decoder output window open"},
    {"browserSession", [](PluginUse& u) { u.browserSession = true; }, "browser connected"},
    {"textSink", [](PluginUse& u) { u.textSink = true; }, "wired to a Text sink"},
    {"standing", [](PluginUse& u) { u.standing = true; }, "standing duty"},
};

}  // namespace

int main() {
    // --- the words ------------------------------------------------------------------------
    {
        CHECK(std::string(pluginRunWord(PluginRun::Auto)) == "auto");
        CHECK(std::string(pluginRunWord(PluginRun::Always)) == "always");
        CHECK(std::string(pluginRunWord(PluginRun::Stopped)) == "stopped");
        for (PluginRun r : {PluginRun::Auto, PluginRun::Always, PluginRun::Stopped}) {
            PluginRun back = PluginRun::Auto;
            CHECK(parsePluginRun(pluginRunWord(r), back));
            CHECK(back == r);
        }
        // Anything else is not a state: refused, and the answer left alone.
        PluginRun keep = PluginRun::Always;
        for (const char* bad : {"", "Auto", "ALWAYS", "stop", "running", " auto", "auto ", "1"}) {
            CHECK(!parsePluginRun(bad, keep));
        }
        CHECK(keep == PluginRun::Always);
    }

    // --- the id a state is kept under -----------------------------------------------------
    {
        CHECK(pluginRunId("pocsag-decoder-1.0.2-abi3-win-x64.dll") == "pocsag-decoder");
        CHECK(pluginRunId("pocsag-decoder-1.0.3-abi3-win-x64.dll") == "pocsag-decoder");
        CHECK(pluginRunId("my-decoder.dll") == "my-decoder");
        CHECK(pluginRunId("probe_a.dll") == "probe_a");
        CHECK(pluginRunId("store-c-1.0.0.dll") == "store-c");
        CHECK(pluginRunId("adsb-1.2.0-abi3-linux-x64.so") == "adsb");
        CHECK(pluginRunId("adsb-1.2.0-abi3-macos-arm64.dylib") == "adsb");
        CHECK(pluginRunId("ADSB-1.2.0.DLL") == "ADSB");  // the extension is matched without case
        CHECK(pluginRunId("C:/plugins/ais-decoder-2.0.0-abi3-win-x64.dll") == "ais-decoder");
        CHECK(pluginRunId("C:\\plugins\\ais-decoder-2.0.0-abi3-win-x64.dll") == "ais-decoder");
        CHECK(pluginRunId("").empty());
        // IDEMPOTENT: an id handed back in is the same id, including one with a dot in it, which a
        // plain "strip the last dot" would shorten.
        CHECK(pluginRunId("pocsag-decoder") == "pocsag-decoder");
        CHECK(pluginRunId("foo.bar") == "foo.bar");
        CHECK(pluginRunId(pluginRunId("foo.bar-1.0.0.dll")) == pluginRunId("foo.bar-1.0.0.dll"));
        CHECK(pluginRunId("foo.bar-1.0.0.dll") == "foo.bar");
        // Two builds of one plugin are one id; two plugins are two.
        CHECK(pluginRunId("a-1.0.0.dll") == pluginRunId("a-9.9.9.dll"));
        CHECK(pluginRunId("a-1.0.0.dll") != pluginRunId("b-1.0.0.dll"));
    }

    // --- the stop set is kept by id: a stop outlives an update ------------------------------
    {
        PluginStopSet s;
        s.set({"pocsag-decoder-1.0.2-abi3-win-x64.dll", "", "pocsag-decoder-1.0.2-abi3-win-x64.dll",
               "ais-decoder"});
        // empties and duplicates dropped; ids held
        CHECK(s.keys().size() == 2u);
        CHECK(s.keys().at(0) == "pocsag-decoder");
        CHECK(s.keys().at(1) == "ais-decoder");
        // THE FILE NAME NO LONGER MATTERS: the 1.0.3 build is the plugin the user stopped.
        CHECK(s.contains("pocsag-decoder-1.0.2-abi3-win-x64.dll"));
        CHECK(s.contains("pocsag-decoder-1.0.3-abi3-win-x64.dll"));
        CHECK(s.contains("pocsag-decoder"));
        CHECK(s.contains("ais-decoder-9.9.9.dll"));
        CHECK(!s.contains("adsb-decoder-1.0.0.dll"));
        // An empty key never matches, and neither does an empty entry.
        CHECK(!s.contains(""));
        PluginStopSet e;
        e.set({""});
        CHECK(e.keys().empty());
        CHECK(!e.contains(""));
        LoadedPlugin p;
        p.path = "C:/plugins/ais-decoder-3.0.0-abi3-win-x64.dll";
        CHECK(s.contains(p));
        LoadedPlugin pathless;
        CHECK(!s.contains(pathless));
    }

    // --- WANTED: every signal alone, none, and all -------------------------------------------
    {
        CHECK(!pluginWanted(PluginUse{}));
        CHECK(std::string(pluginUseSignal(PluginUse{})).empty());
        for (const SignalRow& row : kSignals) {
            PluginUse u;
            row.set(u);
            std::printf("  signal %s\n", row.name);
            CHECK(pluginWanted(u));
            CHECK(std::string(pluginUseSignal(u)) == row.words);
        }
        // The first signal in the struct's order names the want when several are set.
        PluginUse many;
        many.mapPage = true;
        many.browserSession = true;
        many.textSink = true;
        CHECK(std::string(pluginUseSignal(many)) == "map page open");
        PluginUse all;
        for (const SignalRow& row : kSignals) { row.set(all); }
        CHECK(pluginWanted(all));
        CHECK(std::string(pluginUseSignal(all)) == "window open");
        // The nine signals are nine different words.
        for (std::size_t i = 0; i < sizeof kSignals / sizeof kSignals[0]; ++i) {
            for (std::size_t j = i + 1; j < sizeof kSignals / sizeof kSignals[0]; ++j) {
                CHECK(std::string(kSignals[i].words) != kSignals[j].words);
            }
        }
    }

    // --- AUTO: a wake is immediate; a sleep waits the whole 30 seconds ----------------------
    {
        PluginLife life;
        // not wanted, not running: nothing happens, ever
        for (std::int64_t t = 0; t < 3 * k30s; t += 1000) {
            CHECK(stepPluginLife(PluginRun::Auto, false, t, k30s, life) == PluginLifeStep::None);
        }
        CHECK(!life.running);
        // wanted: it wakes on THE VERY FRAME, and says so once
        const std::int64_t t0 = 100000;
        CHECK(stepPluginLife(PluginRun::Auto, true, t0, k30s, life) == PluginLifeStep::Wake);
        CHECK(life.running);
        CHECK(life.lastWantedMs == t0);
        CHECK(stepPluginLife(PluginRun::Auto, true, t0 + 16, k30s, life) == PluginLifeStep::None);
        // the want goes: it keeps running through the whole hysteresis, down to the last
        // millisecond before it
        const std::int64_t lastWanted = t0 + 5000;
        CHECK(stepPluginLife(PluginRun::Auto, true, lastWanted, k30s, life) == PluginLifeStep::None);
        CHECK(stepPluginLife(PluginRun::Auto, false, lastWanted + 1, k30s, life) == PluginLifeStep::None);
        CHECK(stepPluginLife(PluginRun::Auto, false, lastWanted + k30s - 1, k30s, life) ==
              PluginLifeStep::None);
        CHECK(life.running);
        // wanted AGAIN inside the window resets the clock (toggling a window does not thrash)
        CHECK(stepPluginLife(PluginRun::Auto, true, lastWanted + k30s - 1, k30s, life) ==
              PluginLifeStep::None);
        CHECK(life.lastWantedMs == lastWanted + k30s - 1);
        CHECK(stepPluginLife(PluginRun::Auto, false, lastWanted + k30s + 29000, k30s, life) ==
              PluginLifeStep::None);
        CHECK(life.running);
        // ...and at exactly 30 s after the LAST want it goes dormant, once
        CHECK(stepPluginLife(PluginRun::Auto, false, lastWanted + k30s - 1 + k30s, k30s, life) ==
              PluginLifeStep::Sleep);
        CHECK(!life.running);
        CHECK(stepPluginLife(PluginRun::Auto, false, lastWanted + 10 * k30s, k30s, life) ==
              PluginLifeStep::None);
        // and wakes again the frame it is wanted again
        CHECK(stepPluginLife(PluginRun::Auto, true, lastWanted + 11 * k30s, k30s, life) ==
              PluginLifeStep::Wake);
        CHECK(life.running);
    }

    // --- the interval is a parameter: the test seam's whole job -------------------------------
    {
        PluginLife life;
        CHECK(stepPluginLife(PluginRun::Auto, true, 0, 300, life) == PluginLifeStep::Wake);
        CHECK(stepPluginLife(PluginRun::Auto, false, 299, 300, life) == PluginLifeStep::None);
        CHECK(stepPluginLife(PluginRun::Auto, false, 300, 300, life) == PluginLifeStep::Sleep);
    }

    // --- ALWAYS never goes dormant, and un-pinning it starts the clock from the last frame ----
    {
        PluginLife life;
        CHECK(stepPluginLife(PluginRun::Always, false, 1000, k30s, life) == PluginLifeStep::Wake);
        CHECK(life.running);
        for (std::int64_t t = 2000; t < 10 * k30s; t += 7000) {
            CHECK(stepPluginLife(PluginRun::Always, false, t, k30s, life) == PluginLifeStep::None);
            CHECK(life.running);
        }
        // un-pinned to AUTO at t = 400000, with nothing wanting it: it is NOT put out that frame
        // (its clock was kept current while it was pinned), and goes 30 s after the last pinned one
        const std::int64_t lastPinned = life.lastWantedMs;
        CHECK(lastPinned > 0);
        CHECK(stepPluginLife(PluginRun::Auto, false, lastPinned + 1, k30s, life) == PluginLifeStep::None);
        CHECK(life.running);
        CHECK(stepPluginLife(PluginRun::Auto, false, lastPinned + k30s, k30s, life) ==
              PluginLifeStep::Sleep);
        // an ALWAYS plugin that is not running (a restart, a rescan) is woken
        PluginLife fresh;
        CHECK(stepPluginLife(PluginRun::Always, false, 5, k30s, fresh) == PluginLifeStep::Wake);
    }

    // --- STOPPED never runs, whatever wants it ------------------------------------------------
    {
        PluginLife life;
        CHECK(stepPluginLife(PluginRun::Stopped, true, 10, k30s, life) == PluginLifeStep::None);
        CHECK(!life.running);
        CHECK(stepPluginLife(PluginRun::Stopped, true, 20, k30s, life) == PluginLifeStep::None);
        // found running (it was stopped while awake): put down at once, once
        life.running = true;
        CHECK(stepPluginLife(PluginRun::Stopped, true, 30, k30s, life) == PluginLifeStep::Sleep);
        CHECK(!life.running);
        CHECK(stepPluginLife(PluginRun::Stopped, false, 40, k30s, life) == PluginLifeStep::None);
    }

    // --- which modules have a run state at all ------------------------------------------------
    {
        const std::uint32_t wake[] = {CASCADE_CAP_DECODER,   CASCADE_CAP_IQ_DECODER, CASCADE_CAP_IMAGE_DECODER,
                                      CASCADE_CAP_TRACK_SOURCE, CASCADE_CAP_PANEL,      CASCADE_CAP_INSTRUMENT};
        for (std::uint32_t bit : wake) {
            CHECK(pluginCapsHaveLifecycle(bit));
            CHECK(!pluginCapsStandingDuty(bit));
            CHECK(!pluginCapsStandingDuty(bit | CASCADE_CAP_HOST_CLIENT));  // something else can wake it
        }
        // an in-chain processor and a bare host client are in use for as long as they are fitted
        CHECK(pluginCapsHaveLifecycle(CASCADE_CAP_AUDIO_PROCESSOR));
        CHECK(pluginCapsStandingDuty(CASCADE_CAP_AUDIO_PROCESSOR));
        CHECK(pluginCapsStandingDuty(CASCADE_CAP_AUDIO_PROCESSOR | CASCADE_CAP_DECODER));
        CHECK(pluginCapsHaveLifecycle(CASCADE_CAP_HOST_CLIENT));
        CHECK(pluginCapsStandingDuty(CASCADE_CAP_HOST_CLIENT));
        CHECK(pluginCapsStandingDuty(CASCADE_CAP_HOST_CLIENT | CASCADE_CAP_SETTINGS_UI));
        // a module with nothing to start has no run state: neither idle nor running
        for (std::uint32_t bit : {CASCADE_CAP_BASEMAP, CASCADE_CAP_TRACK_INFO, CASCADE_CAP_PRESET,
                                  CASCADE_CAP_SETTINGS_UI, CASCADE_CAP_AUDIO_OUT}) {
            CHECK(!pluginCapsHaveLifecycle(bit));
            CHECK(!pluginCapsStandingDuty(bit));
        }
        CHECK(!pluginCapsHaveLifecycle(0u));
        CHECK(!pluginCapsStandingDuty(0u));
    }

    // --- A HERD WAKES TWO A PASS (0.99.119) -----------------------------------------------------
    // The radar scope wants every track source at once: 26 plugins used to be woken in one pass.
    {
        // WHICH WAKES CAN WAIT: the ones wanted by the radar scope or a map page and by nothing else.
        CHECK(!pluginWakeCanWait(PluginUse{}));
        for (const SignalRow& row : kSignals) {
            const bool herd = std::string(row.name) == "radarScope" || std::string(row.name) == "mapPage";
            PluginUse alone;
            row.set(alone);
            std::printf("  can wait: %s alone\n", row.name);
            CHECK(pluginWakeCanWait(alone) == herd);
            // ...and beside the radar scope, any signal that is not a herd signal makes it immediate
            PluginUse beside;
            beside.radarScope = true;
            row.set(beside);
            CHECK(pluginWakeCanWait(beside) == herd);
        }
        PluginUse both;
        both.radarScope = true;
        both.mapPage = true;
        CHECK(pluginWakeCanWait(both));
        static_assert(kPluginPacedWakesPerPass == 2u, "two a pass");
    }

    // --- A TUNE AND A BROWSER ASK FOR MANY AT ONCE TOO (0.99.119) ---------------------------------
    {
        CHECK(!pluginHerdWakeCanWait(PluginUse{}, false));
        CHECK(!pluginHerdWakeCanWait(PluginUse{}, true));
        for (const SignalRow& row : kSignals) {
            const std::string name = row.name;
            PluginUse alone;
            row.set(alone);
            std::printf("  herd can wait: %s alone\n", row.name);
            // the speakers' holder is woken at once; the same bit as a tune's offer queues
            CHECK(pluginHerdWakeCanWait(alone, false) == (name == "radarScope" || name == "mapPage" || name == "browserSession"));
            CHECK(pluginHerdWakeCanWait(alone, true) ==
                  (name == "radarScope" || name == "mapPage" || name == "browserSession" || name == "playingAudio"));
            // beside a browser, anything that is not a herd signal makes it immediate
            PluginUse beside;
            beside.browserSession = true;
            row.set(beside);
            CHECK(pluginHerdWakeCanWait(beside, false) == (name == "radarScope" || name == "mapPage" || name == "browserSession"));
        }
        PluginUse tuneAndWindow;
        tuneAndWindow.playingAudio = true;
        tuneAndWindow.window = true;
        CHECK(!pluginHerdWakeCanWait(tuneAndWindow, true));
        PluginUse tuneBrowserScope;
        tuneBrowserScope.playingAudio = true;
        tuneBrowserScope.browserSession = true;
        tuneBrowserScope.radarScope = true;
        CHECK(pluginHerdWakeCanWait(tuneBrowserScope, true));
    }

    // One pass over `lives` in load order, as the engine makes it: the plugins that woke in it.
    const auto onePass = [](std::vector<PluginLife>& lives, const std::vector<PluginUse>& uses, std::int64_t nowMs) {
        std::vector<std::size_t> woke;
        std::size_t left = kPluginPacedWakesPerPass;
        for (std::size_t i = 0; i < lives.size(); ++i) {
            if (stepPluginLifePaced(PluginRun::Auto, pluginWanted(uses[i]), pluginWakeCanWait(uses[i]), nowMs, k30s, lives[i], left) ==
                PluginLifeStep::Wake) {
                woke.push_back(i);
            }
        }
        return woke;
    };
    PluginUse scope;
    scope.radarScope = true;
    PluginUse windowAndScope = scope;
    windowAndScope.window = true;

    {
        // 26 track sources and the radar scope: two a pass, in load order, all of them after thirteen passes
        std::vector<PluginLife> lives(26);
        const std::vector<PluginUse> uses(26, scope);
        std::vector<std::size_t> order;
        for (int pass = 0; pass < 13; ++pass) {
            const std::vector<std::size_t> woke = onePass(lives, uses, 1000 + 16 * pass);
            CHECK(woke.size() == 2u);
            order.insert(order.end(), woke.begin(), woke.end());
        }
        CHECK(order.size() == 26u);
        for (std::size_t i = 0; i < order.size(); ++i) { CHECK(order[i] == i); }   // stable
        for (const PluginLife& l : lives) { CHECK(l.running); }
        CHECK(onePass(lives, uses, 2000).empty());   // settled
    }
    {
        // A PLUGIN THE USER OPENED IS NOT BEHIND THE QUEUE: last in load order, its window shown, 26 others waiting
        std::vector<PluginLife> lives(27);
        std::vector<PluginUse> uses(27, scope);
        uses[26] = windowAndScope;
        const std::vector<std::size_t> woke = onePass(lives, uses, 1000);
        CHECK(woke.size() == 3u);   // two from the queue, and the one that does not queue
        CHECK(lives[0].running);
        CHECK(lives[1].running);
        CHECK(!lives[2].running);
        CHECK(lives[26].running);
    }
    {
        // A PLUGIN LEFT WAITING IS UNTOUCHED, and one whose want goes while it waits is never woken
        std::vector<PluginLife> lives(4);
        std::vector<PluginUse> uses(4, scope);
        CHECK(onePass(lives, uses, 1000).size() == 2u);
        CHECK(!lives[2].running);
        CHECK(lives[2].lastWantedMs == 0);
        uses[2] = PluginUse{};
        uses[3] = PluginUse{};
        CHECK(onePass(lives, uses, 1016).empty());
        CHECK(!lives[2].running);
    }
    {
        // NO PLUGIN IS STARVED: it is awake within ceil(N / 2) passes of being wanted, N the plugins fitted, even when the
        // ones ahead of it in load order become wanted a few at a time while it waits.
        constexpr std::size_t kN = 26;
        std::vector<PluginLife> lives(kN);
        std::vector<PluginUse> uses(kN);
        uses[kN - 1] = scope;
        std::size_t passes = 0;
        while (!lives[kN - 1].running && passes < 2 * kN) {
            for (std::size_t i = 0; i < 3 * (passes + 1) && i < kN; ++i) { uses[i] = scope; }
            (void)onePass(lives, uses, 1000 + 16 * static_cast<std::int64_t>(passes));
            ++passes;
        }
        CHECK(passes <= (kN + 1) / 2);
    }
    {
        // The allowance is only for a wake that can wait: ALWAYS, STOPPED and a sleep are as they were with none left
        std::size_t none = 0;
        PluginLife pinned;
        CHECK(stepPluginLifePaced(PluginRun::Always, true, true, 10, k30s, pinned, none) == PluginLifeStep::Wake);
        PluginLife stopped;
        stopped.running = true;
        CHECK(stepPluginLifePaced(PluginRun::Stopped, true, true, 20, k30s, stopped, none) == PluginLifeStep::Sleep);
        PluginLife idle;
        idle.running = true;
        idle.lastWantedMs = 0;
        CHECK(stepPluginLifePaced(PluginRun::Auto, false, false, k30s, k30s, idle, none) == PluginLifeStep::Sleep);
        // a running plugin that is still wanted takes nothing from the allowance
        PluginLife running;
        running.running = true;
        std::size_t two = 2;
        CHECK(stepPluginLifePaced(PluginRun::Auto, true, true, 30, k30s, running, two) == PluginLifeStep::None);
        CHECK(two == 2u);
        CHECK(running.lastWantedMs == 30);
        CHECK(none == 0u);
    }

    return testSummary("test_plugin_run");
}
