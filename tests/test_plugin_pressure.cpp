// core/plugin_pressure.hpp: WHEN THE COMPUTER IS SHORT OF PROCESSOR TIME, THE USER IS OFFERED TO CLOSE THE PLUGINS NOBODY IS USING (lane TB1, 0.99.120).
//
// Owner, 9 Dec 2026: "tell the user you want to close threads to save and offer them to close plugins leave it to the user's decision". So nothing here
// ever acts on a plugin: the advisor is fed decoder states and load readings with an INJECTED CLOCK (a number of milliseconds) and answers with the offer
// to show. Nothing sleeps, spawns a thread or depends on how busy this PC is. The engine's use of it is tested where it is wired in.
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

PressureDecoder awake(const std::string& id, std::uint32_t permille) {
    PressureDecoder d;
    d.id = id;
    d.name = "Plugin " + id;
    d.awake = true;
    d.cpuPermille = permille;
    return d;
}

// THE CANDIDATE: a pin kept from an earlier run (ALWAYS, not pressed this run). An AUTO plugin nothing wants is NOT one: it goes dormant by itself.
PressureDecoder oldPin(const std::string& id, std::uint32_t permille) {
    PressureDecoder d = awake(id, permille);
    d.mode = PluginRun::Always;
    return d;
}

std::vector<std::string> idsOf(const Offer* o) {
    std::vector<std::string> v;
    if (o != nullptr) { for (const OfferItem& i : o->items) { v.push_back(i.id); } }
    return v;
}

// Drives the advisor at a fixed pass interval with a synthetic load.
struct Run {
    PluginPressureAdvisor advisor;
    std::vector<PressureDecoder> decoders;
    std::int64_t now = 0;
    std::uint64_t dropped = 0;
    bool shortLoad = false;
    std::vector<std::pair<std::int64_t, OfferEvent>> events;   // (time, Shown / Withdrawn)

    // The first reading of the counter is only a baseline, so prime it.
    explicit Run(PressureConfig cfg = {}) : advisor(cfg) { (void)advisor.step(-100, PressureLoad{}, {}); }

    PressureDecoder* find(const std::string& id) {
        for (PressureDecoder& d : decoders) { if (d.id == id) { return &d; } }
        return nullptr;
    }
    OfferEvent pass(std::int64_t dt = 100) {
        if (shortLoad) { dropped += 10; }
        PressureLoad load;
        load.droppedTotal = dropped;
        const OfferEvent e = advisor.step(now, load, decoders);
        if (e != OfferEvent::None) { events.emplace_back(now, e); }
        now += dt;
        return e;
    }
    void runTo(std::int64_t until, std::int64_t dt = 100) { while (now < until) { (void)pass(dt); } }
    int count(OfferEvent e) const {
        int n = 0;
        for (const auto& x : events) { if (x.second == e) { ++n; } }
        return n;
    }
    // A missing event reads as time -1, so a test that expected one FAILS instead of reading past the end.
    std::int64_t timeOf(OfferEvent e, int nth = 0) const {
        for (const auto& x : events) { if (x.second == e && nth-- == 0) { return x.first; } }
        return -1;
    }
};

}  // namespace

int main() {
    // === 1. IN USE: every signal the host already has, one at a time; and unused when there is none ===========================================
    {
        PressureDecoder d = awake("x", 1);
        CHECK(classifyUse(d) == UseReason::None);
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
            CHECK(classifyUse(e) == r.want);
            CHECK(std::string(useReasonWord(r.want)) == r.word);
        }
        CHECK(std::string(useReasonWord(UseReason::Pinned)) == "set to keep running");
        CHECK(std::string(useReasonWord(UseReason::None)).empty());
    }

    // === 2. A PIN (START / keep running) ======================================================================================================
    {
        PressureDecoder d = awake("x", 1);
        d.mode = PluginRun::Always;
        d.pinnedThisSession = true;
        CHECK(classifyUse(d) == UseReason::Pinned);          // the user's own act this run always counts
        d.pinnedThisSession = false;                              // read from the settings file at launch
        CHECK(pinnedEarlier(d));
        CHECK(classifyUse(d) == UseReason::None);            // an old pin with nothing else wanting it is unused: it does not protect itself from being offered
        d.use.window = true;
        CHECK(classifyUse(d) == UseReason::OwnWindow);       // any other signal still protects it
        PressureDecoder a = awake("y", 1);
        a.pinnedThisSession = true;
        CHECK(classifyUse(a) == UseReason::None);            // AUTO is never a pin
        CHECK(!pinnedEarlier(a));
    }

    // === 2b. THE BROAD SIGNALS (scope, Decoder output page, browser) ARE USE; the plugin's own window is use whatever else is ===================================
    {
        for (int which = 0; which < 3; ++which) {
            PressureDecoder d = awake("x", 1);
            if (which == 0) { d.use.radarScope = true; }
            if (which == 1) { d.use.decoderOutput = true; }
            if (which == 2) { d.use.browserSession = true; }
            CHECK(classifyUse(d) != UseReason::None);
            d.use.window = true;
            CHECK(classifyUse(d) == UseReason::OwnWindow);
        }
        PressureDecoder m = awake("m", 1);
        m.use.mapPage = true;
        CHECK(classifyUse(m) == UseReason::MapPage);
    }

    // === 3. SHORT: one reading ===================================================================================================================
    {
        PressureLoad l;
        l.droppedTotal = 100;
        CHECK(!loadSampleShort(l, 100));
        CHECK(loadSampleShort(l, 99));
        CHECK(!loadSampleShort(l, 101));       // a counter that went down (a rebuilt runner, a closed plugin) is not a drop
        PressureLoad w;
        w.busyWorkers = 4;
        w.processorsForDecoders = 4;
        CHECK(!loadSampleShort(w, 0));
        w.busyWorkers = 5;
        CHECK(loadSampleShort(w, 0));
        w.processorsForDecoders = 0;           // not known: that rule is not applied
        CHECK(!loadSampleShort(w, 0));
    }

    // === 4. NOT SHORT: no offer, ever ==============================================================================================================
    {
        Run r;
        r.decoders = {oldPin("a", 300), oldPin("b", 200)};
        r.runTo(120000);
        CHECK(r.events.empty());
        CHECK(r.advisor.offer() == nullptr);
        CHECK(!r.advisor.shortNow());
    }

    // === 5. SHORT must last: 3.9 s offers nothing; 4.0 s offers, unused first, costliest first, pre-ticked; the program closes NOTHING ===================
    {
        Run r;
        r.decoders = {oldPin("cheap", 100), oldPin("busy", 900), oldPin("mid", 500), oldPin("used", 700), oldPin("used2", 50)};
        r.find("used")->use.window = true;
        r.find("used2")->use.mapPage = true;
        r.shortLoad = true;
        r.runTo(3900);
        CHECK(r.events.empty());
        CHECK(r.advisor.offer() == nullptr);
        r.runTo(4100);
        CHECK(r.count(OfferEvent::Shown) == 1);
        CHECK(r.timeOf(OfferEvent::Shown) == 4000);
        const Offer* o = r.advisor.offer();
        CHECK(o != nullptr);
        CHECK((idsOf(o) == std::vector<std::string>{"busy", "mid", "cheap", "used", "used2"}));
        if (o != nullptr && o->items.size() == 5) {
            CHECK(o->unusedCount() == 3);
            for (int i = 0; i < 3; ++i) { CHECK(o->items[i].reason == UseReason::None && o->items[i].preTicked); }
            CHECK(o->items[3].reason == UseReason::OwnWindow && !o->items[3].preTicked);
            CHECK(o->items[4].reason == UseReason::MapPage && !o->items[4].preTicked);
            CHECK(o->items[0].name == "Plugin busy" && o->items[0].cpuPermille == 900);
        }
        // Whatever happens next the advisor has no way to touch a plugin: every decoder is still awake.
        r.runTo(60000);
        for (const PressureDecoder& d : r.decoders) { CHECK(d.awake); }
    }

    // === 6. EVERYTHING AWAKE IS IN USE: no offer (the MU1 notice is the user's word), and the advisor says so ====================================
    {
        Run r;
        r.decoders = {oldPin("a", 100), oldPin("b", 200)};
        r.find("a")->use.window = true;
        r.find("b")->use.playingAudio = true;
        r.shortLoad = true;
        r.runTo(300000);
        CHECK(r.events.empty());
        CHECK(r.advisor.offer() == nullptr);
        CHECK(r.advisor.onlyInUseLeft());
        CHECK(r.advisor.shortNow());
    }

    // === 7. ONCE PER SHORTAGE: an unanswered offer stays, is not announced again; the program never answers for the user =======================================
    {
        Run r;
        r.decoders = {oldPin("a", 400), oldPin("b", 300)};
        r.shortLoad = true;
        r.runTo(300000);
        CHECK(r.count(OfferEvent::Shown) == 1);
        CHECK(r.count(OfferEvent::Withdrawn) == 0);
        CHECK(r.advisor.offer() != nullptr);
    }

    // === 8. IT GOES AWAY BY ITSELF when the shortage ends, and a LATER shortage is offered again =====================================================
    {
        Run r;
        r.decoders = {oldPin("a", 400)};
        r.shortLoad = true;
        r.runTo(10000);
        CHECK(r.count(OfferEvent::Shown) == 1);
        const std::int64_t lastShort = r.now - 100;
        r.shortLoad = false;
        r.runTo(lastShort + 14900);
        CHECK(r.advisor.offer() != nullptr);                       // 14.8 s of calm: still there
        r.runTo(lastShort + 15100);
        CHECK(r.advisor.offer() == nullptr);
        CHECK(r.count(OfferEvent::Withdrawn) == 1);
        CHECK(r.timeOf(OfferEvent::Withdrawn) == lastShort + 15000);
        r.runTo(r.now + 60000);
        r.shortLoad = true;                                        // a new shortage, nobody said no: offered again
        r.runTo(r.now + 4200);
        CHECK(r.count(OfferEvent::Shown) == 2);
        CHECK(r.advisor.offer() != nullptr);
    }

    // === 9. "KEEP EVERYTHING RUNNING": gone at once; the same plugins are not offered again this session ================================================
    {
        Run r;
        r.decoders = {oldPin("a", 400), oldPin("b", 300)};
        r.shortLoad = true;
        r.runTo(5000);
        CHECK(r.advisor.offer() != nullptr);
        r.advisor.keepEverything();
        CHECK(r.advisor.offer() == nullptr);
        r.runTo(100000);                                           // still short for 95 s: not again in this shortage
        CHECK(r.count(OfferEvent::Shown) == 1);
        r.shortLoad = false;
        r.runTo(r.now + 30000);                                    // shortage over
        r.shortLoad = true;
        r.runTo(r.now + 6000);                                     // a new shortage, the same plugins: not offered
        CHECK(r.count(OfferEvent::Shown) == 1);
        CHECK(r.advisor.offer() == nullptr);
        // Fewer plugins than the set that was declined: not new either.
        r.find("b")->awake = false;
        r.shortLoad = false;
        r.runTo(r.now + 30000);
        r.shortLoad = true;
        r.runTo(r.now + 6000);
        CHECK(r.count(OfferEvent::Shown) == 1);
        // A plugin that was not in the declined set is news: offered (in the next shortage; this one is over first).
        r.shortLoad = false;
        r.runTo(r.now + 30000);
        r.decoders.push_back(oldPin("c", 200));
        r.find("b")->awake = true;
        r.shortLoad = true;
        r.runTo(r.now + 6000);
        CHECK(r.count(OfferEvent::Shown) == 2);
        const Offer* o = r.advisor.offer();
        CHECK((idsOf(o) == std::vector<std::string>{"a", "b", "c"}));
    }

    // === 10. "CLOSE THESE": gone; no second offer in the same shortage even with other unused ones running; the next shortage is offered ============
    {
        Run r;
        r.decoders = {oldPin("a", 400), oldPin("b", 300), oldPin("c", 200)};
        r.shortLoad = true;
        r.runTo(5000);
        CHECK(r.advisor.offer() != nullptr);
        r.find("a")->awake = false;                                // the engine stopped the ticked one (the user's Stop)
        r.advisor.closedThese();
        CHECK(r.advisor.offer() == nullptr);
        r.runTo(100000);                                           // still short, b and c unused: no new offer in this shortage
        CHECK(r.count(OfferEvent::Shown) == 1);
        r.shortLoad = false;
        r.runTo(r.now + 30000);
        r.shortLoad = true;
        r.runTo(r.now + 6000);
        CHECK(r.count(OfferEvent::Shown) == 2);
        CHECK((idsOf(r.advisor.offer()) == std::vector<std::string>{"b", "c"}));
    }

    // === 11. WHILE SHOWN THE LIST FOLLOWS THE PLUGINS ====================================================================================================
    {
        Run r;
        r.decoders = {oldPin("a", 400), oldPin("b", 300), oldPin("c", 200)};
        r.shortLoad = true;
        r.runTo(5000);
        CHECK((idsOf(r.advisor.offer()) == std::vector<std::string>{"a", "b", "c"}));
        r.find("a")->awake = false;                                // closed by hand, or put to sleep by the 30 s rule
        r.pass();
        CHECK((idsOf(r.advisor.offer()) == std::vector<std::string>{"b", "c"}));
        r.find("b")->use.window = true;                            // opened: moves to the in-use group and is not ticked
        r.pass();
        const Offer* o = r.advisor.offer();
        CHECK((idsOf(o) == std::vector<std::string>{"c", "b"}));
        if (o != nullptr && o->items.size() == 2) {
            CHECK(o->items[0].preTicked);
            CHECK(!o->items[1].preTicked && o->items[1].reason == UseReason::OwnWindow);
        }
        r.find("c")->use.window = true;                            // nothing unused is left: the notice goes
        r.pass();
        CHECK(r.advisor.offer() == nullptr);
        CHECK(r.count(OfferEvent::Withdrawn) == 1);
        r.find("a")->awake = true;                                 // a new unused one in the SAME shortage is not announced
        r.runTo(r.now + 20000);
        CHECK(r.count(OfferEvent::Shown) == 1);
        CHECK(r.advisor.onlyInUseLeft() == false);                 // a is unused, so it is not true that only in-use ones are left
    }

    // === 12. WHAT IS NEVER LISTED: a plugin not running, one the user stopped ===========================================================================
    {
        Run r;
        r.decoders = {oldPin("live", 100), oldPin("dormant", 900), oldPin("stopped", 800)};
        r.find("dormant")->awake = false;
        r.find("stopped")->mode = PluginRun::Stopped;
        r.find("stopped")->use.window = true;      // even with a window up: the user stopped it, so it is not running and not his to close
        r.shortLoad = true;
        r.runTo(5000);
        CHECK((idsOf(r.advisor.offer()) == std::vector<std::string>{"live"}));
    }

    // === 13. THE SETTING: "do not offer" ===============================================================================================================
    {
        PressureConfig off;
        off.enabled = false;
        Run r(off);
        r.decoders = {oldPin("a", 400)};
        r.shortLoad = true;
        r.runTo(100000);
        CHECK(r.events.empty());
        CHECK(r.advisor.offer() == nullptr);
    }

    // === 14. A SHORT RUN SURVIVES A HOLE UNDER A SECOND, NOT ONE OVER ====================================================================================
    {
        Run r;
        r.decoders = {oldPin("a", 400)};
        for (int i = 0; i < 140; ++i) {                            // 5 short passes (500 ms), then 9 not short (900 ms), repeated
            r.shortLoad = (i % 14) < 5;
            (void)r.pass(100);
        }
        CHECK(r.count(OfferEvent::Shown) == 1);
        Run q;
        q.decoders = {oldPin("a", 400)};
        for (int i = 0; i < 400; ++i) {                            // 1.0 s short, 1.5 s not short: 4 s is never reached
            q.shortLoad = (i % 25) < 10;
            (void)q.pass(100);
        }
        CHECK(q.events.empty());
    }

    // === 15. WHO IS OFFERED: a pin from an earlier run; a pin from THIS run is listed as in use; an AUTO plugin nothing wants is not offered at all =======
    {
        Run r;
        r.decoders = {oldPin("old", 300), oldPin("fresh", 400), awake("grace", 900), awake("scope", 200)};
        r.find("fresh")->pinnedThisSession = true;       // START pressed this run: the user's own act
        r.find("scope")->use.radarScope = true;           // an AUTO plugin the scope wants: in use
        r.shortLoad = true;
        r.runTo(5000);
        const Offer* o = r.advisor.offer();
        CHECK((idsOf(o) == std::vector<std::string>{"old", "fresh", "scope"}));   // "grace" (AUTO, nothing wants it) is not there
        if (o != nullptr && o->items.size() == 3) {
            CHECK(o->items[0].pinnedEarlier && o->items[0].preTicked && o->items[0].reason == UseReason::None);
            CHECK(o->items[1].reason == UseReason::Pinned && !o->items[1].preTicked && !o->items[1].pinnedEarlier);
            CHECK(o->items[2].reason == UseReason::RadarScope && !o->items[2].preTicked);
        }
        // Only AUTO plugins nothing wants are running: nothing is offered, however long it is short (they sleep by themselves in 30 s).
        Run g;
        g.decoders = {awake("g1", 500), awake("g2", 400)};
        g.shortLoad = true;
        g.runTo(120000);
        CHECK(g.events.empty());
        CHECK(g.advisor.offer() == nullptr);
        // A pin made this run is listed with a window-less reason of its own, and with nothing else unused there is no offer.
        Run h;
        h.decoders = {oldPin("fresh", 400)};
        h.find("fresh")->pinnedThisSession = true;
        h.shortLoad = true;
        h.runTo(30000);
        CHECK(h.events.empty());
        CHECK(h.advisor.onlyInUseLeft());
    }

    // === 16. DETERMINISM: equal cost by id; unknown cost (0) last in its group ======================================================================
    {
        Run r;
        r.decoders = {oldPin("b", 100), oldPin("a", 100), oldPin("z", 0), oldPin("m", 500)};
        r.shortLoad = true;
        r.runTo(5000);
        CHECK((idsOf(r.advisor.offer()) == std::vector<std::string>{"m", "a", "b", "z"}));
    }

    // === 17. THE WORDS ================================================================================================================================
    {
        CHECK(costWords(0) == "cost not measured");
        CHECK(costWords(4) == "less than 1 % of one processor");
        CHECK(costWords(120) == "about 12 % of one processor");
        CHECK(costWords(996) == "about 100 % of one processor");
        CHECK(costWords(1500) == "about 1.5 processors");
        CHECK(costWords(2000) == "about 2.0 processors");
        CHECK(std::string(offerTitle()) == "This computer is short of processor time.");
        CHECK(std::string(offerBody()) ==
              "Some plugins that nothing is using are running and take processor time. Nothing changes unless you press a key. "
              "A plugin you close is only stopped, not removed: start it again from the plugin list.");
        CHECK(std::string(offerUnusedHead()) == "Running, and nothing is using them");
        CHECK(std::string(offerInUseHead()) == "In use");
        CHECK(std::string(offerCloseKey()) == "Close these");
        CHECK(std::string(offerKeepKey()) == "Keep everything running");
        OfferItem u;
        u.cpuPermille = 120;
        CHECK(offerItemNote(u) == "about 12 % of one processor");
        u.pinnedEarlier = true;
        CHECK(offerItemNote(u) == "about 12 % of one processor, set to keep running");
        OfferItem w;
        w.cpuPermille = 500;
        w.reason = UseReason::OwnWindow;
        CHECK(offerItemNote(w) == "about 50 % of one processor, in use: window open");
    }

    // === 18. THE WIRE (what the engine publishes and both windows read) ===========================================================================
    {
        Offer o;
        OfferItem a;
        a.id = "dab-decoder";
        a.name = "DAB\tDecoder\nplus";   // a tab or a newline in a name must not break the rows
        a.cpuPermille = 480;
        a.reason = UseReason::None;
        a.preTicked = true;
        a.pinnedEarlier = true;
        OfferItem b;
        b.id = "adsb";
        b.name = "ADS-B";
        b.cpuPermille = 0;
        b.reason = UseReason::OwnWindow;
        o.items = {a, b};
        const std::string text = encodeOffer(7, o);
        WireOffer got;
        CHECK(decodeOffer(text, got));
        CHECK(got.serial == 7u);
        CHECK(got.items.size() == 2u);
        if (got.items.size() == 2u) {
            CHECK(got.items[0].id == "dab-decoder" && got.items[0].name == "DAB Decoder plus");
            CHECK(got.items[0].preTicked && got.items[0].pinnedEarlier && got.items[0].cpuPermille == 480u);
            CHECK(got.items[0].reason == UseReason::None);
            CHECK(got.items[1].id == "adsb" && !got.items[1].preTicked && got.items[1].reason == UseReason::OwnWindow);
        }
        // Nothing, a bad serial, a damaged row and a reason from a newer program are all handled without an error.
        CHECK(!decodeOffer("", got) && got.items.empty());
        CHECK(!decodeOffer("0\nadsb\tADS-B\t0\t1\t1\t0", got));
        CHECK(!decodeOffer("x", got));
        CHECK(!decodeOffer("5", got));   // a serial and no rows: no offer
        CHECK(decodeOffer("5\nbroken row\nadsb\tADS-B\t0\t10\t999\t0", got));
        CHECK(got.items.size() == 1u && got.items[0].reason == UseReason::Pinned);   // an unknown reason still reads as in use
    }

    return testSummary("test_plugin_pressure");
}
