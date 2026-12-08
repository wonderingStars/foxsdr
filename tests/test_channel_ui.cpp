// THE CHANNEL CONTROL'S RULES (core/channel_ui.hpp), which both windows, the command palette and the frequency box read: which plan covers a frequency and the
// channel nearest it, what the control says (no plan, offered, on a plan), the typed channel, the typed query ("cb 19", "pmr 8", "marine 16", "ch 16") and the
// band-plan label that leads to a plan. No plan, frequency or mode is added here: the tables are core/channel_plans.hpp's.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

#include "core/channel_ui.hpp"
#include "test_check.hpp"

namespace cu = cascade::core::channelui;
namespace ct = cascade::core::tuning;

namespace {

#define CHECK_EQ(a, b)                                                                                    \
    do {                                                                                                  \
        const auto eq_a = (a);                                                                            \
        const auto eq_b = (b);                                                                            \
        CHECK(eq_a == eq_b);                                                                              \
        if (!(eq_a == eq_b)) { std::cout << "  got [" << eq_a << "] want [" << eq_b << "]\n"; }           \
    } while (0)

std::string offered(double hz) {
    const cu::Offer o = cu::offerFor(hz);
    return o.planId.empty() ? std::string("-") : o.planId + "/" + o.label;
}

std::string rows(const std::string& query, const std::string& active = "", double tunedHz = 100.3e6) {
    std::string out;
    for (const cu::Row& r : cu::searchRows(query, active, tunedHz)) {
        if (!out.empty()) { out += ", "; }
        out += r.planId + "/" + r.label;
    }
    return out;
}

void testFamilies() {
    // the six plain names, in the order the list shows them; PMR446's three variants, analogue first; every plan of the table is in exactly one family
    const std::vector<cu::Family>& f = cu::families();
    CHECK_EQ(f.size(), std::size_t(6));
    const char* names[6] = {"CB 27 MHz", "PMR446", "Marine VHF", "FRS", "GMRS", "MURS"};
    for (std::size_t i = 0; i < 6 && i < f.size(); ++i) { CHECK_EQ(std::string(f[i].name), std::string(names[i])); }
    CHECK_EQ(f[1].plans.size(), std::size_t(3));
    CHECK_EQ(std::string(f[1].plans[0].id), std::string("pmr446-analogue"));
    std::size_t listed = 0;
    for (const cu::Family& fam : f) {
        for (const cu::Variant& v : fam.plans) {
            ++listed;
            CHECK(ct::findPlan(v.id) != nullptr);
            CHECK(cu::familyOfPlan(v.id) == &fam);
        }
    }
    CHECK_EQ(listed, ct::channelPlans().size());
    CHECK(cu::familyOfPlan("no-such-plan") == nullptr);
    CHECK(cu::familyOfPlan("") == nullptr);
    // the region comes from the data
    CHECK_EQ(cu::regionOf(f[0]), ct::findPlan("cb-cept-40")->region);
    CHECK_EQ(cu::regionOf(f[2]), ct::findPlan("marine-vhf-itu")->region);
}

void testShortText() {
    CHECK_EQ(cu::shortText("cb-cept-40", "19"), std::string("CB 19"));
    CHECK_EQ(cu::shortText("pmr446-analogue", "8"), std::string("PMR 8"));
    CHECK_EQ(cu::shortText("pmr446-digital-6k25", "30"), std::string("PMR 30"));
    CHECK_EQ(cu::shortText("marine-vhf-itu", "16"), std::string("Marine 16"));
    CHECK_EQ(cu::shortText("frs-us", "3"), std::string("FRS 3"));
    CHECK_EQ(cu::shortText("gmrs-us", "G7"), std::string("GMRS G7"));
    CHECK_EQ(cu::shortText("murs-us", "M3"), std::string("MURS M3"));
    CHECK_EQ(cu::shortText("no-such-plan", "1"), std::string());
}

void testOffer() {
    CHECK_EQ(offered(27.185e6), std::string("cb-cept-40/19"));
    // the edges of a plan's range: half a channel beyond the outer channels, no further
    CHECK_EQ(offered(26.960e6), std::string("cb-cept-40/1"));
    CHECK_EQ(offered(27.410e6), std::string("cb-cept-40/40"));
    CHECK_EQ(offered(26.959e6), std::string("-"));
    CHECK_EQ(offered(27.411e6), std::string("-"));
    // exactly between two channels: the lower-numbered one (CB 1 26.965 and 2 26.975; PMR 8 446.09375 and 9 446.10625)
    CHECK_EQ(offered(26.970e6), std::string("cb-cept-40/1"));
    CHECK_EQ(offered(446.100e6), std::string("pmr446-analogue/8"));
    // CB's own order at 23-25: 27.250 MHz is between 25 (27.245) and 23 (27.255)
    CHECK_EQ(offered(27.250e6), std::string("cb-cept-40/23"));
    // the 20 kHz gap in the CB table (3 to 4) is still CB
    CHECK_EQ(offered(26.995e6), std::string("cb-cept-40/3"));
    // PMR446 analogue and digital cover the same band: analogue is offered, even on a digital channel's own frequency
    CHECK_EQ(offered(446.003125e6), std::string("pmr446-analogue/1"));
    CHECK_EQ(offered(446.000e6), std::string("pmr446-analogue/1"));
    CHECK_EQ(offered(446.200e6), std::string("pmr446-analogue/16"));
    CHECK_EQ(offered(446.2001e6), std::string("-"));
    // marine: the ship frequencies (what the plan tunes) and AIS
    CHECK_EQ(offered(156.800e6), std::string("marine-vhf-itu/16"));
    CHECK_EQ(offered(161.975e6), std::string("marine-vhf-itu/AIS 1"));
    // the coast side of a two-frequency channel is not offered: a press would tune 4.6 MHz away from where the user is
    CHECK_EQ(offered(160.650e6), std::string("-"));
    // FRS and GMRS share frequencies: FRS first; GMRS alone where FRS has nothing
    CHECK_EQ(offered(462.5625e6), std::string("frs-us/1"));
    CHECK_EQ(offered(467.550e6), std::string("gmrs-us/G16"));
    // MURS: five separate frequencies, not the 2.8 MHz between them
    CHECK_EQ(offered(151.820e6), std::string("murs-us/M1"));
    CHECK_EQ(offered(154.600e6), std::string("murs-us/M5"));
    CHECK_EQ(offered(151.850e6), std::string("-"));
    CHECK_EQ(offered(153.000e6), std::string("-"));
    // outside every plan, and nonsense
    CHECK_EQ(offered(100.3e6), std::string("-"));
    CHECK_EQ(offered(0.0), std::string("-"));
    CHECK_EQ(offered(-5.0), std::string("-"));
    CHECK_EQ(offered(std::nan("")), std::string("-"));
    CHECK(std::fabs(cu::offerFor(27.185e6).channelHz - 27.185e6) < 0.5);
}

void testControl() {
    // no plan, a frequency outside every plan
    cu::Control c = cu::control("", "", 0.0, 100.3e6);
    CHECK(c.mode == cu::Mode::None);
    CHECK_EQ(c.text, std::string("Channels"));
    // offered
    c = cu::control("", "", 0.0, 27.185e6);
    CHECK(c.mode == cu::Mode::Offer);
    CHECK_EQ(c.text, std::string("CB: channel 19 is 27.185 MHz"));
    CHECK_EQ(c.planId, std::string("cb-cept-40"));
    CHECK_EQ(c.label, std::string("19"));
    c = cu::control("", "", 0.0, 446.1e6);
    CHECK_EQ(c.text, std::string("PMR: channel 8 is 446.09375 MHz"));
    // on a plan: the plan and the channel, whatever else covers the frequency
    c = cu::control("cb-cept-40", "19", 27.185e6, 27.185e6);
    CHECK(c.mode == cu::Mode::On);
    CHECK_EQ(c.text, std::string("CB 19"));
    CHECK(!c.away);
    // on a plan but tuned away by hand: it still says the channel, and says the radio is elsewhere
    c = cu::control("cb-cept-40", "19", 27.185e6, 100.3e6);
    CHECK(c.mode == cu::Mode::On);
    CHECK_EQ(c.text, std::string("CB 19"));
    CHECK(c.away);
    // a plan id the table does not know reads as no plan
    c = cu::control("gone", "1", 0.0, 100.3e6);
    CHECK(c.mode == cu::Mode::None);
}

void testResolve() {
    const auto r = [](const char* plan, const std::string& typed) { return cu::resolveChannel(plan, typed); };
    CHECK_EQ(r("cb-cept-40", "19"), std::string("19"));
    CHECK_EQ(r("cb-cept-40", " 19 "), std::string("19"));
    CHECK_EQ(r("cb-cept-40", "019"), std::string("19"));
    CHECK_EQ(r("cb-cept-40", "41"), std::string());
    CHECK_EQ(r("cb-cept-40", "0"), std::string());
    CHECK_EQ(r("cb-cept-40", ""), std::string());
    CHECK_EQ(r("cb-cept-40", "-1"), std::string());
    CHECK_EQ(r("cb-cept-40", "1.5"), std::string());
    CHECK_EQ(r("cb-cept-40", "999999999999999999999"), std::string());
    CHECK_EQ(r("marine-vhf-itu", "1"), std::string("01"));
    CHECK_EQ(r("marine-vhf-itu", "01"), std::string("01"));
    CHECK_EQ(r("marine-vhf-itu", "ais1"), std::string("AIS 1"));
    CHECK_EQ(r("marine-vhf-itu", "AIS 2"), std::string("AIS 2"));
    CHECK_EQ(r("marine-vhf-itu", "29"), std::string());   // the table has no channel 29
    CHECK_EQ(r("gmrs-us", "g7"), std::string("G7"));
    CHECK_EQ(r("gmrs-us", "7"), std::string("G7"));
    CHECK_EQ(r("murs-us", "3"), std::string("M3"));
    CHECK_EQ(r("murs-us", "g3"), std::string());
    CHECK_EQ(r("no-such-plan", "1"), std::string());
}

void testSearch() {
    CHECK_EQ(rows("cb 19"), std::string("cb-cept-40/19"));
    CHECK_EQ(rows("CB19"), std::string("cb-cept-40/19"));
    CHECK_EQ(rows("cb"), std::string("cb-cept-40/"));
    CHECK_EQ(rows("pmr 8"), std::string("pmr446-analogue/8, pmr446-digital-12k5/8, pmr446-digital-6k25/8"));
    CHECK_EQ(rows("pmr"), std::string("pmr446-analogue/, pmr446-digital-12k5/, pmr446-digital-6k25/"));
    CHECK_EQ(rows("pmr446"), std::string("pmr446-analogue/, pmr446-digital-12k5/, pmr446-digital-6k25/"));
    CHECK_EQ(rows("pmr 30"), std::string("pmr446-digital-6k25/30"));   // only the 6.25 kHz raster has a channel 30
    CHECK_EQ(rows("marine 16"), std::string("marine-vhf-itu/16"));
    CHECK_EQ(rows("marine vhf 16"), std::string("marine-vhf-itu/16"));
    CHECK_EQ(rows("frs 3"), std::string("frs-us/3"));
    CHECK_EQ(rows("gmrs 7"), std::string("gmrs-us/G7"));
    CHECK_EQ(rows("murs m3"), std::string("murs-us/M3"));
    // "channel 16" / "ch 16": every plan that has a channel 16, the plan in force first, then the one that covers the tuned frequency
    CHECK_EQ(rows("channel 16"), std::string("cb-cept-40/16, pmr446-analogue/16, marine-vhf-itu/16, frs-us/16, gmrs-us/G16"));
    CHECK_EQ(rows("ch 16", "marine-vhf-itu"), std::string("marine-vhf-itu/16, cb-cept-40/16, pmr446-analogue/16, frs-us/16, gmrs-us/G16"));
    CHECK_EQ(rows("ch16", "", 446.1e6), std::string("pmr446-analogue/16, cb-cept-40/16, marine-vhf-itu/16, frs-us/16, gmrs-us/G16"));
    // "channels": every plan by name
    CHECK_EQ(rows("channels"), std::string("cb-cept-40/, pmr446-analogue/, marine-vhf-itu/, frs-us/, gmrs-us/, murs-us/"));
    // not a channel query: numbers, other words, a channel no plan has
    CHECK_EQ(rows(""), std::string());
    CHECK_EQ(rows("19"), std::string());
    CHECK_EQ(rows("145.5"), std::string());
    CHECK_EQ(rows("chirp"), std::string());
    CHECK_EQ(rows("cba"), std::string());
    CHECK_EQ(rows("ch"), std::string());
    CHECK_EQ(rows("cb 41"), std::string());
    CHECK_EQ(rows("cb 19 x"), std::string());
}

void testTypedFrequencyBox() {
    // the frequency box takes ONE answer: a plan word and a channel; "ch 16" only where there is a plan to mean
    cu::Row r = cu::typedChannel("cb19", "", 100.3e6);
    CHECK_EQ(r.planId + "/" + r.label, std::string("cb-cept-40/19"));
    r = cu::typedChannel("pmr 8", "", 100.3e6);
    CHECK_EQ(r.planId + "/" + r.label, std::string("pmr446-analogue/8"));
    r = cu::typedChannel("pmr 8", "pmr446-digital-12k5", 100.3e6);   // the variant in force is kept
    CHECK_EQ(r.planId + "/" + r.label, std::string("pmr446-digital-12k5/8"));
    r = cu::typedChannel("ch 16", "marine-vhf-itu", 100.3e6);
    CHECK_EQ(r.planId + "/" + r.label, std::string("marine-vhf-itu/16"));
    r = cu::typedChannel("ch 16", "", 27.185e6);
    CHECK_EQ(r.planId + "/" + r.label, std::string("cb-cept-40/16"));
    CHECK(cu::typedChannel("ch 16", "", 100.3e6).planId.empty());
    CHECK(cu::typedChannel("cb", "", 27.185e6).planId.empty());   // no channel number: nothing to tune
    CHECK(cu::typedChannel("101.1", "cb-cept-40", 100.3e6).planId.empty());
    CHECK(cu::typedChannel("cb 41", "", 100.3e6).planId.empty());
}

void testBandLabel() {
    // a band of the band-plan strip leads to a plan when its name says so AND it lies on the plan's channels
    const auto plan = [](const char* name, double lo, double hi) { return cu::planForBand(name, lo, hi); };
    CHECK_EQ(cu::bandActionLabel("PMR446"), std::string("PMR446: tune by channel"));
    CHECK_EQ(plan("PMR446", 446.0e6, 446.2e6), std::string("pmr446-analogue"));
    CHECK_EQ(plan("27 MHz CB", 26.965e6, 27.405e6), std::string("cb-cept-40"));
    CHECK_EQ(plan("CB Radio", 26.965e6, 27.405e6), std::string("cb-cept-40"));
    CHECK_EQ(plan("Marine Ch 16 Distress", 156.7875e6, 156.8125e6), std::string("marine-vhf-itu"));
    CHECK_EQ(plan("FRS / GMRS 462 MHz", 462.55e6, 462.725e6), std::string("frs-us"));
    CHECK_EQ(plan("MURS 154 MHz", 154.56e6, 154.61e6), std::string("murs-us"));
    CHECK_EQ(plan("27 MHz Marine", 27.0e6, 27.5e6), std::string());   // marine by name, not on the VHF channels
    CHECK_EQ(plan("ISM 27 MHz", 26.957e6, 27.283e6), std::string());  // on the channels, but the name does not say CB
    CHECK_EQ(plan("CBS", 26.965e6, 27.405e6), std::string());         // "CB" is a word, not a part of one
    CHECK_EQ(plan("", 446.0e6, 446.2e6), std::string());
    CHECK_EQ(plan("PMR446", 446.2e6, 446.0e6), std::string());
}

void testRowsInWords() {
    CHECK_EQ(cu::rowTitle({"cb-cept-40", "19"}), std::string("CB channel 19"));
    CHECK_EQ(cu::rowTitle({"pmr446-analogue", "8"}), std::string("PMR446 channel 8"));
    CHECK_EQ(cu::rowTitle({"pmr446-digital-6k25", "8"}), std::string("PMR446 channel 8 (Digital 6.25 kHz, 32 channels)"));
    CHECK_EQ(cu::rowTitle({"marine-vhf-itu", "16"}), std::string("Marine VHF channel 16"));
    CHECK_EQ(cu::rowTitle({"cb-cept-40", ""}), std::string("CB 27 MHz"));
    CHECK(cu::rowTitle({"no-such-plan", "1"}).empty());
    CHECK_EQ(cu::rowDetail({"cb-cept-40", "19"}), std::string("27.185 MHz, Europe (CEPT)"));
    CHECK_EQ(cu::rowDetail({"frs-us", ""}), std::string("USA"));
    // the frequency box says why a channel it cannot tune is refused, and says nothing for anything else
    CHECK_EQ(cu::typedRefusal("cb 41", "", 100.3e6), std::string("CB has no channel 41"));
    CHECK_EQ(cu::typedRefusal("ch 99", "marine-vhf-itu", 100.3e6), std::string("Marine has no channel 99"));
    CHECK_EQ(cu::typedRefusal("ch 16", "", 100.3e6), std::string("Say which plan the channel is in, for example: cb 19"));
    CHECK(cu::typedRefusal("cb 19", "", 100.3e6).empty());
    CHECK(cu::typedRefusal("cb", "", 100.3e6).empty());
    CHECK(cu::typedRefusal("101.1", "", 100.3e6).empty());
    CHECK(cu::typedRefusal("chicago", "", 100.3e6).empty());
}

}  // namespace

int main() {
    testRowsInWords();
    testFamilies();
    testShortText();
    testOffer();
    testControl();
    testResolve();
    testSearch();
    testTypedFrequencyBox();
    testBandLabel();
    return testSummary("test_channel_ui");
}
