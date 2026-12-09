// core/plugin_pressure.hpp: WHEN THE COMPUTER IS SHORT OF PROCESSOR TIME, THE PLUGINS NOBODY IS USING SLEEP FIRST (lane TB1, 0.99.120).
//
// Pure: the policy is fed decoder states and load readings with an INJECTED CLOCK (a number of milliseconds), so nothing here sleeps, spawns a thread
// or depends on how busy this PC is. The real engine's use of it is tested where it is wired in.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "core/plugin_pressure.hpp"
#include "test_check.hpp"

using namespace cascade::core;

namespace {

PressureDecoder awake(const std::string& id, std::uint64_t costNs) {
    PressureDecoder d;
    d.id = id;
    d.awake = true;
    d.costNs = costNs;
    return d;
}

// The outcome of driving the policy for a stretch of time at a fixed pass interval.
struct Run {
    PluginPressurePolicy policy;
    std::vector<PressureDecoder> decoders;
    std::int64_t now = 0;
    std::uint64_t dropped = 0;
    bool shortLoad = false;
    std::vector<std::pair<std::int64_t, PressureAction>> log;   // (time, action)

    // The first reading of the counter is only a baseline (the runner may have dropped before this policy was made), so prime it.
    explicit Run(PressureConfig cfg = {}) : policy(cfg) { (void)policy.step(-100, PressureLoad{}, {}); }

    PressureDecoder* find(const std::string& id) {
        for (PressureDecoder& d : decoders) { if (d.id == id) { return &d; } }
        return nullptr;
    }
    // One pass at the current time, then advance by `dt`.
    std::vector<PressureAction> pass(std::int64_t dt = 100) {
        PressureLoad load;
        if (shortLoad) { dropped += 10; }
        load.droppedTotal = dropped;
        // The engine's side: an action takes effect before the next pass.
        std::vector<PressureAction> acts = policy.step(now, load, decoders);
        for (const PressureAction& a : acts) {
            log.emplace_back(now, a);
            if (PressureDecoder* d = find(a.id)) { d->awake = (a.step == PressureStep::Wake); }
        }
        now += dt;
        return acts;
    }
    // Run until `until` (exclusive of passes at or after it).
    void runTo(std::int64_t until, std::int64_t dt = 100) {
        while (now < until) { (void)pass(dt); }
    }
    // A missing entry reads as time -1 / no id, so a test that expected one FAILS instead of reading past the end.
    std::pair<std::int64_t, PressureAction> at(std::size_t i) const {
        if (i < log.size()) { return log[i]; }
        PressureAction none;
        none.id = "<missing>";
        return {-1, none};
    }
    std::pair<std::int64_t, PressureAction> last() const { return at(log.empty() ? 0 : log.size() - 1); }
    int count(PressureStep s) const {
        int n = 0;
        for (const auto& e : log) { if (e.second.step == s) { ++n; } }
        return n;
    }
    std::vector<std::string> ids(PressureStep s) const {
        std::vector<std::string> v;
        for (const auto& e : log) { if (e.second.step == s) { v.push_back(e.second.id); } }
        return v;
    }
};

}  // namespace

int main() {
    const PressureConfig cfg;   // the defaults are part of what is tested

    // === 1. IN USE: every signal the host already has, one at a time; and unused when there is none ===========================================
    {
        PressureDecoder d = awake("x", 1);
        CHECK(classifyUse(d, cfg) == UseReason::None);

        struct Row { const char* name; void (*set)(PressureDecoder&); UseReason want; const char* word; };
        const Row rows[] = {
            {"window",        [](PressureDecoder& d) { d.use.window = true; },         UseReason::OwnWindow,     "window open"},
            {"mapPage",       [](PressureDecoder& d) { d.use.mapPage = true; },        UseReason::MapPage,       "map page open"},
            {"radarScope",    [](PressureDecoder& d) { d.use.radarScope = true; },     UseReason::RadarScope,    "radar scope showing"},
            {"patchNode",     [](PressureDecoder& d) { d.use.patchNode = true; },      UseReason::PatchNode,     "patch node running"},
            {"speakers",      [](PressureDecoder& d) { d.use.playingAudio = true; },   UseReason::Speakers,      "playing audio"},
            {"decoderOutput", [](PressureDecoder& d) { d.use.decoderOutput = true; },  UseReason::DecoderOutput, "decoder output window open"},
            {"browser",       [](PressureDecoder& d) { d.use.browserSession = true; }, UseReason::Browser,       "browser connected"},
            {"textSink",      [](PressureDecoder& d) { d.use.textSink = true; },       UseReason::TextSink,      "wired to a Text sink"},
            {"standing",      [](PressureDecoder& d) { d.use.standing = true; },       UseReason::Standing,      "standing duty"},
            {"recording",     [](PressureDecoder& d) { d.recording = true; },          UseReason::Recording,     "recording"},
            {"reader",        [](PressureDecoder& d) { d.reader = true; },             UseReason::Reader,        "read by another"},
            {"scheduled",     [](PressureDecoder& d) { d.scheduled = true; },          UseReason::Schedule,      "driven by a schedule"},
            {"keyed",         [](PressureDecoder& d) { d.keyed = true; },              UseReason::Keyed,         "holds a transmit key"},
        };
        for (const Row& r : rows) {
            PressureDecoder e = awake("x", 1);
            r.set(e);
            CHECK(classifyUse(e, cfg) == r.want);
            CHECK(std::string(useReasonWord(r.want)) == r.word);
        }
        CHECK(std::string(useReasonWord(UseReason::None)).empty());
    }

    // === 2. A PIN (START / keep running) ======================================================================================================
    {
        PressureDecoder d = awake("x", 1);
        d.mode = PluginRun::Always;
        // The brief taken literally: a pin is the user saying "run this", old or new.
        CHECK(classifyUse(d, cfg) == UseReason::Pinned);
        d.pinnedThisSession = true;
        CHECK(classifyUse(d, cfg) == UseReason::Pinned);
        // The alternative the owner may choose: only a pin made during this run counts.
        PressureConfig loose;
        loose.pinnedAlwaysCounts = false;
        CHECK(classifyUse(d, loose) == UseReason::Pinned);   // made this run
        d.pinnedThisSession = false;                        // read from the settings file at launch
        CHECK(classifyUse(d, loose) == UseReason::None);
        // ...but any other signal still protects it.
        d.use.window = true;
        CHECK(classifyUse(d, loose) == UseReason::OwnWindow);
        // AUTO never counts as a pin, whatever the flag says.
        PressureDecoder a = awake("y", 1);
        a.pinnedThisSession = true;
        CHECK(classifyUse(a, cfg) == UseReason::None);
    }

    // === 2b. THE BROAD SIGNALS: kept by default; the owner may choose to let them go ====================================================================
    {
        PressureConfig narrow;
        narrow.herdSignalsCount = false;
        for (int which = 0; which < 3; ++which) {
            PressureDecoder d = awake("x", 1);
            if (which == 0) { d.use.radarScope = true; }
            if (which == 1) { d.use.decoderOutput = true; }
            if (which == 2) { d.use.browserSession = true; }
            CHECK(classifyUse(d, cfg) != UseReason::None);        // the default keeps it running
            CHECK(classifyUse(d, narrow) == UseReason::None);     // narrowed: nothing of its own wants it
            d.use.window = true;                                   // its own window protects it either way
            CHECK(classifyUse(d, narrow) == UseReason::OwnWindow);
        }
        // The one-to-one signals are never narrowed away.
        PressureDecoder m = awake("m", 1);
        m.use.mapPage = true;
        CHECK(classifyUse(m, narrow) == UseReason::MapPage);
        // End to end: with the scope open and the narrowed rule, the plugins only the scope wants sleep, costliest first; the one with its window stays.
        Run r(narrow);
        r.decoders = {awake("s1", 100), awake("s2", 300), awake("own", 900)};
        for (PressureDecoder& d : r.decoders) { d.use.radarScope = true; }
        r.find("own")->use.window = true;
        r.shortLoad = true;
        r.runTo(30000);
        CHECK((r.ids(PressureStep::Sleep) == std::vector<std::string>{"s2", "s1"}));
        CHECK(r.find("own")->awake);
    }

    // === 3. SHORT: one reading =================================================================================================================
    {
        PressureLoad l;
        l.droppedTotal = 100;
        CHECK(!loadSampleShort(l, 100));       // nothing new dropped
        CHECK(loadSampleShort(l, 99));         // one more was dropped
        CHECK(!loadSampleShort(l, 101));       // a counter that went down (a rebuilt runner) is not a drop
        PressureLoad w;
        w.busyWorkers = 4;
        w.processorsForDecoders = 4;
        CHECK(!loadSampleShort(w, 0));         // as many busy as there are processors: they fit
        w.busyWorkers = 5;
        CHECK(loadSampleShort(w, 0));          // more busy workers than processors
        w.processorsForDecoders = 0;           // not known: that rule is not applied
        CHECK(!loadSampleShort(w, 0));
    }

    // === 4. NOT SHORT: nothing is ever slept ==================================================================================================
    {
        Run r;
        r.decoders = {awake("a", 300), awake("b", 200), awake("c", 100)};
        r.runTo(120000);
        CHECK(r.log.empty());
        CHECK(!r.policy.shortNow());
        CHECK(r.policy.pausedIds().empty());
    }

    // === 5. SHORT must last: 3.9 s does nothing; 4.0 s puts the dearest UNUSED one to sleep, and no other =============================================
    {
        Run r;
        r.decoders = {awake("cheap", 100), awake("dear", 900), awake("mid", 500)};
        r.find("dear")->use.window = true;            // the dearest is the one in use
        r.shortLoad = true;
        r.runTo(3900);                                // passes at 0 .. 3800
        CHECK(r.log.empty());
        CHECK(!r.policy.shortNow());
        r.runTo(4100);                                // the pass at 4000
        CHECK(r.log.size() == 1);
        CHECK(r.at(0).first == 4000);
        CHECK(r.at(0).second == (PressureAction{PressureStep::Sleep, PressureWhy::Short, "mid"}));   // most costly of the UNUSED two
        CHECK(r.policy.paused("mid"));
        CHECK(!r.policy.paused("dear"));
        CHECK(r.policy.shortNow());
    }

    // === 6. ONE AT A TIME, a settle pause apart, most costly first; the one in use is never touched ===================================================
    {
        Run r;
        r.decoders = {awake("u1", 100), awake("u2", 400), awake("u3", 300), awake("used", 9000), awake("u4", 200)};
        r.find("used")->use.mapPage = true;
        r.shortLoad = true;
        r.runTo(60000);
        const std::vector<std::string> order = r.ids(PressureStep::Sleep);
        CHECK((order == std::vector<std::string>{"u2", "u3", "u4", "u1"}));
        // Times: first at 4000, then 5000 ms apart (the load stays short, so each is confirmed at once).
        CHECK(r.log.size() == 4);
        for (std::size_t i = 1; i < r.log.size(); ++i) {
            CHECK(r.at(i).first - r.at(i - 1).first >= cfg.settleMs);
        }
        CHECK(r.at(0).first == 4000);
        CHECK(r.at(1).first == 9000);
        // Only the one in use is left, and it is still short: nothing more is slept, and the policy says so.
        CHECK(r.find("used")->awake);
        CHECK(r.policy.onlyInUseLeft());
        CHECK(r.count(PressureStep::Wake) == 0);
    }

    // === 7. EVERYTHING AWAKE IS IN USE: never a sleep, however long it is short; onlyInUseLeft says so (the MU1 notice is the user's word) ==============
    {
        Run r;
        r.decoders = {awake("a", 100), awake("b", 200)};
        r.find("a")->use.window = true;
        r.find("b")->use.playingAudio = true;
        r.shortLoad = true;
        r.runTo(300000);
        CHECK(r.log.empty());
        CHECK(r.policy.onlyInUseLeft());
        CHECK(r.policy.shortNow());
        // The in-use set is not "unused" just because it is the cause: a pinned one too, under the literal brief.
        Run p;
        p.decoders = {awake("pin", 100)};
        p.find("pin")->mode = PluginRun::Always;
        p.shortLoad = true;
        p.runTo(60000);
        CHECK(p.log.empty());
    }

    // === 8. SHORT ENDS: the slept one stays slept, no further sleeps; a gap under a second does not end a short run ========================================
    {
        Run r;
        r.decoders = {awake("a", 400), awake("b", 300), awake("c", 200)};
        r.shortLoad = true;
        r.runTo(4100);
        CHECK(r.count(PressureStep::Sleep) == 1);       // "a" at 4000
        r.shortLoad = false;                            // sleeping it was enough
        r.runTo(50000);
        CHECK(r.count(PressureStep::Sleep) == 1);
        CHECK(r.policy.paused("a"));
        CHECK(!r.policy.shortNow());
        CHECK(!r.policy.onlyInUseLeft());
    }
    {
        // Short samples with 900 ms holes: one run (a hole under shortGapMs does not restart the 4 s).
        Run r;
        r.decoders = {awake("a", 400)};
        for (int i = 0; i < 140; ++i) {                 // 14 s of passes: 5 short (500 ms), then 9 not short (900 ms), repeated
            r.shortLoad = (i % 14) < 5;
            (void)r.pass(100);
        }
        CHECK(r.count(PressureStep::Sleep) == 1);
        // Holes of 1.5 s: each run of short is only 1 s long, so 4 s is never reached.
        Run q;
        q.decoders = {awake("a", 400)};
        for (int i = 0; i < 400; ++i) {                 // 40 s: 10 short passes then 15 not short, repeated
            q.shortLoad = (i % 25) < 10;
            (void)q.pass(100);
        }
        CHECK(q.log.empty());
    }

    // === 9. A SLEPT ONE WAKES AT ONCE WHEN IT BECOMES IN USE: during the short, and inside the settle pause ===========================================
    {
        Run r;
        r.decoders = {awake("a", 400), awake("b", 300)};
        r.shortLoad = true;
        r.runTo(4100);
        CHECK(r.policy.paused("a"));
        // The user opens its window one pass later, 100 ms into the settle pause and with the load still short.
        r.find("a")->use.window = true;
        const std::vector<PressureAction> acts = r.pass();
        CHECK(acts.size() == 1);
        CHECK(acts.size() == 1 && acts[0] == (PressureAction{PressureStep::Wake, PressureWhy::NowInUse, "a"}));
        CHECK(!r.policy.paused("a"));
        CHECK(r.find("a")->awake);
        // It is in use now, so it is never chosen again; the other unused one is next, after the settle pause counted from the wake.
        r.runTo(30000);
        CHECK(r.policy.paused("b"));
        CHECK(!r.policy.paused("a"));
        CHECK(r.last().second.id == "b");
        // Pressing START (a pin) is also a use.
        Run s;
        s.decoders = {awake("a", 400)};
        s.shortLoad = true;
        s.runTo(4100);
        CHECK(s.policy.paused("a"));
        s.find("a")->mode = PluginRun::Always;
        s.find("a")->pinnedThisSession = true;
        const std::vector<PressureAction> w = s.pass();
        CHECK(w.size() == 1 && w[0].id == "a" && w[0].step == PressureStep::Wake && w[0].why == PressureWhy::NowInUse);
    }

    // === 10. ROOM: after a calm minute the slept wake, ONE at a time, CHEAPEST first, settle apart ===========================================================
    {
        Run r;
        r.decoders = {awake("a", 400), awake("b", 300), awake("c", 200), awake("d", 100)};
        r.shortLoad = true;
        r.runTo(14100);                                   // a at 4000, b at 9000, c at 14000
        CHECK((r.ids(PressureStep::Sleep) == std::vector<std::string>{"a", "b", "c"}));
        const std::int64_t lastShort = r.now - 100;       // the last pass that read short
        r.shortLoad = false;
        r.runTo(lastShort + cfg.roomAfterMs - 100);       // one pass short of the calm minute
        CHECK(r.count(PressureStep::Wake) == 0);
        r.runTo(lastShort + cfg.roomAfterMs + 20000);
        CHECK((r.ids(PressureStep::Wake) == std::vector<std::string>{"c", "b", "a"}));   // cheapest first
        for (std::size_t i = 3; i + 1 < r.log.size(); ++i) {
            CHECK(r.at(i + 1).first - r.at(i).first >= cfg.settleMs);
        }
        CHECK(r.at(3).first >= lastShort + cfg.roomAfterMs);
        CHECK(r.at(3).second.why == PressureWhy::Room);
        CHECK(r.policy.pausedIds().empty());
        // Nothing more happens afterwards.
        r.runTo(r.now + 300000);
        CHECK(r.log.size() == 6);
    }

    // === 11. HYSTERESIS: one short reading in the calm resets the minute ==============================================================================
    {
        Run r;
        r.decoders = {awake("a", 400), awake("b", 300)};
        r.shortLoad = true;
        r.runTo(4100);
        r.shortLoad = false;
        r.runTo(50000);
        r.shortLoad = true;                               // a blip of 100 ms (not long enough to sleep another: under 4 s)
        (void)r.pass();
        r.shortLoad = false;
        const std::int64_t blip = r.now - 100;
        r.runTo(blip + cfg.roomAfterMs - 100);
        CHECK(r.count(PressureStep::Wake) == 0);
        r.runTo(blip + cfg.roomAfterMs + 1000);
        CHECK(r.count(PressureStep::Wake) == 1);
        CHECK(r.last().second.id == "a");
    }

    // === 12. NO FLAPPING: a room wake that is followed by a sleep doubles the wait; a long calm puts it back ===================================================
    {
        Run r;
        r.decoders = {awake("a", 400)};
        r.shortLoad = true;
        r.runTo(4100);                                    // a sleeps at 4000
        CHECK(r.policy.roomAfterNowMs() == cfg.roomAfterMs);
        r.shortLoad = false;
        r.runTo(70000);                                   // wakes by room (last short read at 4000)
        CHECK(r.count(PressureStep::Wake) == 1);
        // The load comes straight back: within the flap window it sleeps again, and the wait doubles.
        r.shortLoad = true;
        r.runTo(r.now + 4200);
        CHECK(r.count(PressureStep::Sleep) == 2);
        CHECK(r.policy.roomAfterNowMs() == 2 * cfg.roomAfterMs);
        r.shortLoad = false;
        const std::int64_t calmFrom = r.now - 100;
        r.runTo(calmFrom + cfg.roomAfterMs + 5000);       // one base wait is no longer enough
        CHECK(r.count(PressureStep::Wake) == 1);
        r.runTo(calmFrom + 2 * cfg.roomAfterMs + 2000);
        CHECK(r.count(PressureStep::Wake) == 2);
        // It then stays up for the calm period: the wait goes back to the base.
        r.runTo(r.now + cfg.calmAfterMs + 1000);
        CHECK(r.policy.roomAfterNowMs() == cfg.roomAfterMs);
        // The back-off is bounded.
        Run f;
        f.decoders = {awake("a", 400)};
        for (int round = 0; round < 8; ++round) {
            f.shortLoad = true;
            const std::int64_t t = f.now;
            while (f.now < t + 200000 && f.count(PressureStep::Sleep) <= round) { (void)f.pass(); }
            f.shortLoad = false;
            const std::int64_t t2 = f.now;
            while (f.now < t2 + 600000 && f.count(PressureStep::Wake) <= round) { (void)f.pass(1000); }
        }
        CHECK(f.policy.roomAfterNowMs() == (cfg.roomAfterMs << cfg.maxBackoffShift));
    }

    // === 13. WHAT THE POLICY DOES NOT TOUCH ============================================================================================================
    {
        // A plugin the lifecycle already put to sleep (not awake), one the user stopped, and one that went away: never slept, never "woken".
        Run r;
        r.decoders = {awake("live", 100), awake("dormant", 900), awake("stopped", 800)};
        r.find("dormant")->awake = false;
        r.find("stopped")->awake = false;
        r.find("stopped")->mode = PluginRun::Stopped;
        r.shortLoad = true;
        r.runTo(30000);
        CHECK((r.ids(PressureStep::Sleep) == std::vector<std::string>{"live"}));
        CHECK(!r.policy.paused("dormant"));
        CHECK(!r.policy.paused("stopped"));
        CHECK(r.count(PressureStep::Wake) == 0);
        // A slept plugin the user then STOPS, or that is removed, is forgotten: the room wake does not bring it back.
        r.find("live")->mode = PluginRun::Stopped;
        r.shortLoad = false;
        r.runTo(200000);
        CHECK(r.count(PressureStep::Wake) == 0);
        CHECK(r.policy.pausedIds().empty());
        Run g;
        g.decoders = {awake("gone", 100)};
        g.shortLoad = true;
        g.runTo(4100);
        CHECK(g.policy.paused("gone"));
        g.decoders.clear();
        g.shortLoad = false;
        g.runTo(200000);
        CHECK(g.policy.pausedIds().empty());
        CHECK(g.count(PressureStep::Wake) == 0);
    }

    // === 14. DETERMINISM: equal cost sleeps by id; unknown cost (0) sleeps last ======================================================================
    {
        Run r;
        r.decoders = {awake("b", 100), awake("a", 100), awake("z", 0)};
        r.shortLoad = true;
        r.runTo(30000);
        CHECK((r.ids(PressureStep::Sleep) == std::vector<std::string>{"a", "b", "z"}));
    }

    // === 15. THE SENTENCE THE TWO WINDOWS SHOW ==========================================================================================================
    {
        CHECK(pausedPluginSentence("DAB / DAB+ Radio") ==
              "DAB / DAB+ Radio is paused: this computer was short of processor time and nothing was using it. It starts again when you open it.");
    }

    return testSummary("test_plugin_pressure");
}
