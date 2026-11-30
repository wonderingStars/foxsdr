// Tests for core/patch_quickstart.hpp - the patch panel's QUICK START (owner,
// 2026-11-27: "a quick stat menu for the patch panel ... allow muliple and
// allow them to the set them to a specica radio and add muliple workflows") -
// and for the workflows it puts into the one patch graph (core/patch_graph.hpp,
// core/patch_io.hpp, core/patch_draft.hpp).
//
// Every placement is put through the real compile() with the real catalogue, as
// test_patch_blueprints does: a placement that draws a convincing chain and
// plans nothing is the failure the page exists to rule out.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/patch_quickstart.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "core/config.hpp"
#include "core/patch_draft.hpp"
#include "core/patch_graph.hpp"
#include "core/patch_io.hpp"
#include "core/patch_plan.hpp"
#include "source/airspy_protocol.hpp"
#include "source/airspyhf_protocol.hpp"
#include "source/hackrf_protocol.hpp"
#include "source/hydrasdr_protocol.hpp"
#include "source/rx888_protocol.hpp"
#include "source/tuner_msi001.hpp"
#include "test_check.hpp"

namespace pc = cascade::core::patch;
using pc::Blueprint;
using pc::BlueprintTune;
using pc::DecoderInfo;
using pc::FitWhy;
using pc::FlowId;
using pc::Graph;
using pc::kNoFlow;
using pc::kNoNode;
using pc::Node;
using pc::NodeId;
using pc::NodeKind;
using pc::PortType;
using pc::QuickContext;
using pc::QuickPick;
using pc::QuickRefusal;
using pc::QuickResult;
using pc::RadioFit;
using pc::RadioTarget;
using pc::ShareWhy;
using pc::Wire;

namespace {

constexpr double kRate = 2.0e6;

DecoderInfo part(const std::string& key, const std::string& name, PortType feed, double rate = 0.0,
                 bool tracks = false) {
    DecoderInfo d;
    d.key = key;
    d.name = name;
    d.feed = feed;
    d.requiredRateHz = rate;
    d.tracks = tracks;
    return d;
}

std::vector<DecoderInfo> catalogue() {
    return {
        part("adsb.dll", "ADS-B", PortType::Iq, 2.0e6, true),
        part("acars.dll", "ACARS", PortType::Audio, 48000.0),
        part("pocsag.dll", "POCSAG", PortType::Audio, 22050.0),
        part("ais.dll", "AIS", PortType::Audio, 48000.0, true),
        part("rtty.dll", "RTTY", PortType::Audio, 48000.0),
    };
}

Blueprint card(const std::string& key, double freqHz, double rateHz = 0.0, int mode = 0) {
    const auto cat = catalogue();
    Blueprint b;
    for (const DecoderInfo& d : cat) {
        if (d.key == key) { b.decoder = d; }
    }
    b.title = b.decoder.name;
    b.tune.label = b.decoder.name;
    b.tune.freqHz = freqHz;
    b.tune.rateHz = rateHz;
    b.tune.mode = mode;
    return b;
}

Blueprint adsb() { return card("adsb.dll", 1090.0e6, 2.0e6, -1); }
Blueprint acarsA() { return card("acars.dll", 131.550e6, 0.0, 2); }
Blueprint acarsB() { return card("acars.dll", 131.725e6, 0.0, 2); }
Blueprint pager() { return card("pocsag.dll", 153.350e6, 0.0, 0); }
Blueprint ais() { return card("ais.dll", 162.000e6, 0.0, 0); }
Blueprint hfRtty() { return card("rtty.dll", 10.100e6, 0.0, 5); }

QuickPick pick(const Blueprint& b, const RadioTarget& t) {
    QuickPick p;
    p.name = b.title;
    p.fragment = pc::fragmentFor(b, kRate);
    p.target = t;
    return p;
}

const std::string kDongle = "rtlsdr|index=0,serial=00000001";
const std::string kDongle2 = "rtlsdr|index=1,serial=00000002";
const std::string kHack = "hackrf|serial=abc";
const std::string kHfOnly = "airspyhf|serial=hf1";

RadioTarget dev(const std::string& key) { return RadioTarget{RadioTarget::Kind::Device, key}; }
RadioTarget gen() { return RadioTarget{RadioTarget::Kind::Generator, ""}; }
RadioTarget slot() { return RadioTarget{RadioTarget::Kind::NewSlot, ""}; }

QuickContext ctx(std::vector<std::string> keys, int otherOpen = 1) {
    QuickContext c;
    for (const std::string& k : keys) {
        pc::AttachedRadio r;
        r.key = k;
        r.label = k;
        c.radios.push_back(r);
    }
    c.otherOpenRadios = otherOpen;
    c.defaultRateHz = kRate;
    return c;
}

// The patch a new user sees: one Radio on the receiver's own radio, unwired.
Graph starter(const std::string& device = kDongle) {
    Graph g;
    const NodeId r = g.addNode(NodeKind::Radio, "Radio", PortType::Iq, 60.0f, 80.0f);
    g.mutableNode(r)->device = device;
    return g;
}

pc::Plan planOf(const Graph& g) {
    const Graph live = g.effective();   // held: its node list is walked below
    std::vector<pc::RadioInfo> radios;
    for (const Node& n : live.nodes()) {
        if (n.kind == NodeKind::Radio) { radios.push_back({n.id, n.rateHz > 0.0 ? n.rateHz : kRate, n.freqHz}); }
    }
    const auto cat = catalogue();
    return pc::compile(live, radios, &cat);
}

bool blockingProblem(const pc::Plan& p) {
    for (const pc::NodeProblem& n : p.problems) {
        if (!pc::isAdvisory(n.problem)) { std::printf("  blocking on node %u: %s\n", n.node, pc::problemText(n.problem)); }
    }
    return std::any_of(p.problems.begin(), p.problems.end(),
                       [](const pc::NodeProblem& n) { return !pc::isAdvisory(n.problem); });
}

bool overlap(const Node& a, const Node& b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

int overlaps(const Graph& g) {
    int n = 0;
    for (std::size_t i = 0; i < g.nodes().size(); ++i) {
        for (std::size_t j = i + 1; j < g.nodes().size(); ++j) {
            if (overlap(g.nodes()[i], g.nodes()[j])) { ++n; }
        }
    }
    return n;
}

std::size_t decodersOn(const pc::Plan& p, NodeId radio) {
    return static_cast<std::size_t>(std::count_if(p.decoders.begin(), p.decoders.end(),
                                                  [radio](const pc::DecoderPlan& d) { return d.radio == radio; }));
}

NodeId nodeOfKind(const Graph& g, FlowId flow, NodeKind kind) {
    for (const Node& n : g.nodes()) {
        if (n.flow == flow && n.kind == kind) { return n.id; }
    }
    return kNoNode;
}

// --- several picks at once -------------------------------------------------

void severalPicksLayOutWithoutOverlapAndAllRun() {
    const QuickContext c = ctx({kDongle, kDongle2, kHack});
    const QuickResult r = pc::placeQuickStart(
        starter(), {pick(adsb(), dev(kDongle)), pick(acarsA(), dev(kDongle2)), pick(ais(), dev(kHack))}, c);
    CHECK(r.refusal == QuickRefusal::None);
    CHECK(r.placed.size() == 3u);
    CHECK(r.graph.count(NodeKind::Radio) == 3u);
    CHECK(overlaps(r.graph) == 0);
    CHECK(r.graph.flows().size() == 3u);
    const pc::Plan p = planOf(r.graph);
    CHECK(!blockingProblem(p));
    CHECK(p.decoders.size() == 3u);
    if (r.placed.size() == 3u) {
        CHECK(decodersOn(p, r.placed[0].radio) == 1u);
        CHECK(decodersOn(p, r.placed[1].radio) == 1u);
        CHECK(decodersOn(p, r.placed[2].radio) == 1u);
        CHECK(r.graph.find(r.placed[1].radio)->device == kDongle2);
        // every node a placement made is in its own workflow; a radio is in none
        for (const pc::QuickPlaced& q : r.placed) {
            for (const NodeId id : q.added) {
                const Node* n = r.graph.find(id);
                CHECK(n != nullptr);
                if (n == nullptr) { continue; }
                CHECK(n->kind == NodeKind::Radio ? n->flow == kNoFlow : n->flow == q.flow);
            }
        }
    }
}

void picksGoBelowWhatIsAlreadyThere() {
    Graph g = starter();
    const NodeId mine = g.addNode(NodeKind::Map, "Mine", PortType::Track, 400.0f, 600.0f);
    const QuickResult r =
        pc::placeQuickStart(g, {pick(adsb(), dev(kDongle)), pick(ais(), dev(kDongle2))}, ctx({kDongle, kDongle2}));
    CHECK(r.refusal == QuickRefusal::None);
    CHECK(overlaps(r.graph) == 0);
    const Node* m = r.graph.find(mine);
    CHECK(m != nullptr && m->y == 600.0f && m->x == 400.0f);   // the user's own node did not move
}

// --- which radio ------------------------------------------------------------

void radioFitSaysWhy() {
    CHECK(pc::radioFit(kDongle, 1090.0e6, 2.0e6).fit == RadioFit::Yes);
    const pc::FitAnswer high = pc::radioFit(kDongle, 2.4e9, 2.0e6);
    CHECK(high.fit == RadioFit::No && high.why == FitWhy::OutsideRange);
    // below the R820T's floor only a Blog V4 or direct sampling reaches: offered, with the warning
    const pc::FitAnswer hf = pc::radioFit(kDongle, 10.1e6, 2.0e6);
    CHECK(hf.fit == RadioFit::Unsure && hf.why == FitWhy::NeedsHfPath);
    CHECK(pc::radioFit(kDongle, 50.0e3, 2.0e6).fit == RadioFit::No);
    CHECK(pc::radioFit(kDongle, 100.0e6, 8.0e6).why == FitWhy::RateTooHigh);
    CHECK(pc::radioFit(kDongle, 100.0e6, 8.0e6).fit == RadioFit::No);
    CHECK(pc::radioFit(kHack, 100.0e6, 1.0e6).why == FitWhy::RateTooLow);
    CHECK(pc::radioFit(kHfOnly, 10.1e6, 768.0e3).fit == RadioFit::Yes);
    CHECK(pc::radioFit(kHfOnly, 45.0e6, 768.0e3).fit == RadioFit::No);   // the gap between its two bands
    CHECK(pc::radioFit(kHfOnly, 1090.0e6, 768.0e3).fit == RadioFit::No);
    // a SoapySDR radio's range is not known until it opens: offered, and said
    const pc::FitAnswer soapy = pc::radioFit("soapy|driver=uhd", 1090.0e6, 2.0e6);
    CHECK(soapy.fit == RadioFit::Unsure && soapy.why == FitWhy::RangeUnknown);
    CHECK(pc::radioFit("siggen", 1090.0e6, 2.0e6).fit == RadioFit::Yes);
    // a sound card and a recording are not radios the gallery can tune
    CHECK(pc::radioFit("soundcard|name=x", 1090.0e6, 2.0e6).why == FitWhy::SoundCard);
    CHECK(pc::radioFit("iqfile|path=C:/x.wav", 1090.0e6, 2.0e6).why == FitWhy::Recording);
    // no preset frequency: nothing to refuse
    CHECK(pc::radioFit(kDongle, 0.0, 0.0).fit == RadioFit::Yes);
}

// THE RANGES ARE THE DRIVERS' OWN. The table in patch_quickstart.hpp repeats numbers the drivers keep in their headers; if a driver's range moves, this
// fails rather than the gallery quietly offering the old one.
void theRangeTableIsTheDriversOwn() {
    namespace s = cascade::source;
    const auto range = [](const std::string& key, double& lo, double& hi) {
        const pc::FitAnswer a = pc::radioFit(key, 100.0e6, 0.0);
        lo = a.loHz;
        hi = a.hiHz;
    };
    double lo = 0.0, hi = 0.0;
    range(kHack, lo, hi);
    CHECK(lo == s::hackrf::kMinFrequencyHz && hi == s::hackrf::kMaxFrequencyHz);
    range("airspy|serial=1", lo, hi);
    CHECK(lo == s::airspy::kMinFrequencyHz && hi == s::airspy::kMaxFrequencyHz);
    range("hydrasdr|serial=1", lo, hi);
    CHECK(lo == s::hydrasdr::kMinFrequencyHz && hi == s::hydrasdr::kMaxFrequencyHz);
    range("rx888|serial=1", lo, hi);
    CHECK(lo == s::rx888::kMinFrequencyHz && hi == s::rx888::kMaxFrequencyHz);
    range("mirisdr|serial=1", lo, hi);
    CHECK(lo == s::msi001::kMinFrequencyHz && hi == s::msi001::kMaxFrequencyHz);
    CHECK(pc::radioFit(kHfOnly, s::airspyhf::kHfHighHz, 0.0).fit == RadioFit::Yes);
    CHECK(pc::radioFit(kHfOnly, s::airspyhf::kHfHighHz + 1.0e6, 0.0).fit == RadioFit::No);
    CHECK(pc::radioFit(kHfOnly, s::airspyhf::kVhfLowHz, 0.0).fit == RadioFit::Yes);
    CHECK(pc::radioFit(kHfOnly, s::airspyhf::kVhfHighHz + 1.0e6, 0.0).fit == RadioFit::No);
}

void theDefaultIsAFreeRadioThatCanTuneIt() {
    // the HF-only radio is first in the list and cannot tune 1090: it is passed over
    const QuickContext c = ctx({kHfOnly, kDongle});
    const RadioTarget t = pc::defaultTarget(starter(kHfOnly), pc::fragmentFor(adsb(), kRate), c);
    CHECK(t.kind == RadioTarget::Kind::Device && t.key == kDongle);
    // the second pick does not take the radio the first one took
    const QuickResult first = pc::placeQuickStart(starter(), {pick(adsb(), dev(kDongle))}, ctx({kDongle, kDongle2}));
    CHECK(first.refusal == QuickRefusal::None);
    const RadioTarget second = pc::defaultTarget(first.graph, pc::fragmentFor(ais(), kRate), ctx({kDongle, kDongle2}));
    CHECK(second.kind == RadioTarget::Kind::Device && second.key == kDongle2);
    // a FREE radio beats sharing one, even when both would do
    const QuickResult audio = pc::placeQuickStart(starter(), {pick(acarsA(), dev(kDongle))}, ctx({kDongle, kDongle2}));
    CHECK(audio.refusal == QuickRefusal::None);
    CHECK(pc::defaultTarget(audio.graph, pc::fragmentFor(acarsB(), kRate), ctx({kDongle, kDongle2})).key == kDongle2);
    // ...and with no other radio, it shares
    const RadioTarget shared = pc::defaultTarget(audio.graph, pc::fragmentFor(acarsB(), kRate), ctx({kDongle}));
    CHECK(shared.kind == RadioTarget::Kind::Device && shared.key == kDongle);
    // a radio that is sure beats one whose range is not known
    const RadioTarget sure = pc::defaultTarget(Graph{}, pc::fragmentFor(adsb(), kRate), ctx({"soapy|driver=uhd", kDongle}));
    CHECK(sure.key == kDongle);
    // nothing free and it does not fit beside what is there: a new radio slot
    const RadioTarget full = pc::defaultTarget(first.graph, pc::fragmentFor(ais(), kRate), ctx({kDongle}));
    CHECK(full.kind == RadioTarget::Kind::NewSlot);
    // no radios at all: the signal generator, as a blueprint places today
    const RadioTarget none = pc::defaultTarget(Graph{}, pc::fragmentFor(adsb(), kRate), ctx({}));
    CHECK(none.kind == RadioTarget::Kind::Generator);
}

void aRadioHeldByAnotherReceiverIsNotTaken() {
    QuickContext c = ctx({kDongle, kDongle2});
    c.radios[0].heldByReceiver = 2;
    const RadioTarget t = pc::defaultTarget(Graph{}, pc::fragmentFor(adsb(), kRate), c);
    CHECK(t.key == kDongle2);
    const QuickResult r = pc::placeQuickStart(Graph{}, {pick(adsb(), dev(kDongle))}, c);
    CHECK(r.refusal == QuickRefusal::DeviceHeld);
    CHECK(r.graph.nodes().empty());
}

void aRadioThatCannotTuneItIsRefused() {
    const Graph before = starter();
    const QuickResult r = pc::placeQuickStart(before, {pick(ais(), dev(kDongle)), pick(adsb(), dev(kHfOnly))},
                                              ctx({kDongle, kHfOnly}));
    CHECK(r.refusal == QuickRefusal::CannotTune);
    CHECK(r.failedPick == 1);
    CHECK(r.fit.why == FitWhy::OutsideRange);
    // ALL OR NOTHING: the first pick was fine, and nothing at all was placed
    CHECK(pc::graphsEqual(r.graph, before));
    CHECK(r.placed.empty());
}

// --- the caps ----------------------------------------------------------------

void thePatchsOwnRadioCapRefusesCleanly() {
    std::vector<QuickPick> picks;
    for (std::size_t i = 0; i < pc::kMaxRadios; ++i) { picks.push_back(pick(adsb(), gen())); }
    const QuickResult ok = pc::placeQuickStart(Graph{}, picks, ctx({}));
    CHECK(ok.refusal == QuickRefusal::None);
    CHECK(ok.graph.count(NodeKind::Radio) == pc::kMaxRadios);
    picks.push_back(pick(ais(), gen()));
    const QuickResult r = pc::placeQuickStart(Graph{}, picks, ctx({}));
    CHECK(r.refusal == QuickRefusal::PatchRadiosFull);
    CHECK(r.failedPick == static_cast<int>(pc::kMaxRadios));
    CHECK(r.graph.nodes().empty());
}

// The engine opens at most EIGHT radios in total, receivers and patch radios together (engine/device_ledger.hpp).
void theEightRadioCapCountsTheOtherReceivers() {
    static_assert(pc::kMaxOpenRadios == 8u, "the engine opens at most eight radios in total (the owner's rule)");
    std::vector<QuickPick> four;
    for (int i = 0; i < 4; ++i) { four.push_back(pick(adsb(), gen())); }
    // five receivers open + three patch radios = eight; the fourth would be nine
    const QuickResult r = pc::placeQuickStart(Graph{}, four, ctx({}, 5));
    CHECK(r.refusal == QuickRefusal::OpenRadiosFull);
    CHECK(r.failedPick == 3);
    CHECK(r.graph.nodes().empty());
    four.pop_back();
    CHECK(pc::placeQuickStart(Graph{}, four, ctx({}, 5)).refusal == QuickRefusal::None);
    // a card that SHARES a radio opens nothing, so the cap does not stop it
    const QuickResult one = pc::placeQuickStart(Graph{}, {pick(acarsA(), dev(kDongle))}, ctx({kDongle}, 7));
    CHECK(one.refusal == QuickRefusal::None);
    const QuickResult two = pc::placeQuickStart(one.graph, {pick(acarsB(), dev(kDongle))}, ctx({kDongle}, 7));
    CHECK(two.refusal == QuickRefusal::None);
    CHECK(two.graph.count(NodeKind::Radio) == 1u);
}

// --- sharing a radio ----------------------------------------------------------

void twoAudioCardsShareARadioWhenBothFit() {
    const QuickResult r = pc::placeQuickStart(starter(), {pick(acarsA(), dev(kDongle)), pick(acarsB(), dev(kDongle))},
                                              ctx({kDongle}));
    CHECK(r.refusal == QuickRefusal::None);
    CHECK(r.graph.count(NodeKind::Radio) == 1u);
    CHECK(r.graph.flows().size() == 2u);
    CHECK(r.placed.size() == 2u && r.placed[1].sharedRadio && !r.placed[0].sharedRadio);
    CHECK(overlaps(r.graph) == 0);
    const pc::Plan p = planOf(r.graph);
    CHECK(!blockingProblem(p));
    CHECK(p.channels.size() == 2u);
    CHECK(p.decoders.size() == 2u);
    for (const pc::ChannelPlan& cp : p.channels) { CHECK(std::fabs(cp.offsetHz) >= pc::kListenDcClearHz); }
    // one spectrum for the one radio, not one a card
    CHECK(r.graph.count(NodeKind::Display) == 1u);
}

void cardsFarApartDoNotShare() {
    const Graph before = starter();
    const QuickResult r =
        pc::placeQuickStart(before, {pick(acarsA(), dev(kDongle)), pick(pager(), dev(kDongle))}, ctx({kDongle}));
    CHECK(r.refusal == QuickRefusal::DoesNotShare);
    CHECK(r.shareWhy == ShareWhy::OutOfBand);
    CHECK(r.failedPick == 1);
    CHECK(pc::graphsEqual(r.graph, before));
}

void twoDirectDecodersShareOnlyOnOneCentreAndRate() {
    // ADS-B takes the whole capture centred on 1090: another I/Q card elsewhere cannot have the same radio
    const QuickResult one = pc::placeQuickStart(starter(), {pick(adsb(), dev(kDongle))}, ctx({kDongle}));
    CHECK(one.refusal == QuickRefusal::None);
    const QuickResult other = pc::placeQuickStart(
        one.graph, {pick(card("adsb.dll", 978.0e6, 2.0e6, -1), dev(kDongle))}, ctx({kDongle}));
    CHECK(other.refusal == QuickRefusal::DoesNotShare);
    CHECK(other.shareWhy == ShareWhy::TwoCentres);
    const QuickResult rate = pc::placeQuickStart(
        one.graph, {pick(card("adsb.dll", 1090.0e6, 2.4e6, -1), dev(kDongle))}, ctx({kDongle}));
    CHECK(rate.refusal == QuickRefusal::DoesNotShare);
    CHECK(rate.shareWhy == ShareWhy::TwoRates);
    // an audio card inside the band of the ADS-B capture does share; one ON the centre does not
    const QuickResult near = pc::placeQuickStart(
        one.graph, {pick(card("pocsag.dll", 1090.4e6, 0.0, 0), dev(kDongle))}, ctx({kDongle}));
    CHECK(near.refusal == QuickRefusal::None);
    CHECK(!blockingProblem(planOf(near.graph)));
    if (!near.placed.empty()) {
        CHECK(near.graph.find(near.placed[0].radio)->freqHz == 1090.0e6);   // the direct decoder's centre did not move
    }
    const QuickResult onIt = pc::placeQuickStart(
        one.graph, {pick(card("pocsag.dll", 1090.0e6, 0.0, 0), dev(kDongle))}, ctx({kDongle}));
    CHECK(onIt.refusal == QuickRefusal::DoesNotShare);
    CHECK(onIt.shareWhy == ShareWhy::OnCentre);
}

void thePickerShowsWhatIsOfferedAndWhatSharing() {
    const QuickContext c = ctx({kDongle, kDongle2, kHfOnly});
    // 40 MHz sits in the gap between the Airspy HF+'s two bands (31..64 MHz)
    const std::vector<QuickPick> picks = {pick(card("acars.dll", 40.000e6, 0.0, 2), dev(kDongle)),
                                          pick(card("acars.dll", 40.175e6, 0.0, 2), dev(kDongle2))};
    const std::vector<pc::RadioOption> opts = pc::radioOptions(starter(), picks, 1, c);
    // three devices, then the generator, then a new radio slot
    CHECK(opts.size() == 5u);
    if (opts.size() == 5u) {
        CHECK(opts[0].target.key == kDongle && opts[0].offered && opts[0].shares);
        CHECK(opts[0].sharesWith == "ACARS");
        CHECK(opts[1].offered && !opts[1].shares);
        CHECK(!opts[2].offered && opts[2].fit.why == FitWhy::OutsideRange);
        CHECK(opts[3].target.kind == RadioTarget::Kind::Generator && opts[3].offered);
        CHECK(opts[4].target.kind == RadioTarget::Kind::NewSlot && opts[4].offered);
    }
    // a pick that cannot share says why
    const std::vector<pc::RadioOption> far =
        pc::radioOptions(starter(), {pick(acarsA(), dev(kDongle)), pick(pager(), dev(kDongle2))}, 1, c);
    CHECK(!far.empty() && !far[0].offered && far[0].refusal == QuickRefusal::DoesNotShare);
}

void aNewSlotHasNoDeviceAndTheGeneratorIsItsOwnRadioEachTime() {
    const QuickResult r = pc::placeQuickStart(starter(), {pick(adsb(), slot()), pick(ais(), gen()), pick(adsb(), gen())},
                                              ctx({kDongle}));
    CHECK(r.refusal == QuickRefusal::None);
    CHECK(r.placed.size() == 3u);
    if (r.placed.size() == 3u) {
        CHECK(r.graph.find(r.placed[0].radio)->device.empty());
        CHECK(r.graph.find(r.placed[1].radio)->device == "siggen");
        CHECK(r.graph.find(r.placed[2].radio)->device == "siggen");
        CHECK(r.placed[1].radio != r.placed[2].radio);
    }
}

// The starter's own radio is taken over, not left open beside the new ones.
void theUnwiredStarterRadioIsUsed() {
    const Graph before = starter();
    const NodeId first = before.nodes()[0].id;
    const QuickResult same = pc::placeQuickStart(before, {pick(adsb(), dev(kDongle))}, ctx({kDongle}));
    CHECK(same.placed.size() == 1u && same.placed[0].radio == first);
    const QuickResult other = pc::placeQuickStart(before, {pick(adsb(), dev(kDongle2))}, ctx({kDongle, kDongle2}));
    CHECK(other.placed.size() == 1u && other.placed[0].radio == first);
    CHECK(other.graph.find(first)->device == kDongle2);
    // ...but not when a later pick wants the device it names
    const QuickResult both = pc::placeQuickStart(before, {pick(ais(), dev(kDongle2)), pick(adsb(), dev(kDongle))},
                                                 ctx({kDongle, kDongle2}));
    CHECK(both.refusal == QuickRefusal::None);
    CHECK(both.graph.count(NodeKind::Radio) == 2u);
    CHECK(both.placed.size() == 2u && both.placed[1].radio == first);
}

void namesAreKeptApart() {
    const QuickResult r = pc::placeQuickStart(Graph{}, {pick(adsb(), gen()), pick(adsb(), gen())}, ctx({}));
    CHECK(r.graph.flows().size() == 2u);
    if (r.graph.flows().size() == 2u) {
        CHECK(r.graph.flows()[0].name == "ADS-B");
        CHECK(r.graph.flows()[1].name == "ADS-B (2)");
    }
}

// --- workflows: save, load, rename, run, stop, remove ------------------------

QuickResult twoWorkflows() {
    return pc::placeQuickStart(starter(), {pick(adsb(), dev(kDongle)), pick(acarsA(), dev(kDongle2))},
                               ctx({kDongle, kDongle2}));
}

void workflowsSaveAndLoadKeepingTheirRadios() {
    QuickResult r = twoWorkflows();
    CHECK(r.graph.flows().size() == 2u);
    if (r.graph.flows().size() != 2u) { return; }
    CHECK(pc::renameWorkflow(r.graph, r.graph.flows()[0].id, "  Planes over home  "));
    r.graph.mutableFlow(r.graph.flows()[1].id)->on = false;
    const std::string text = pc::serialise(r.graph, 0.0f, 0.0f, 1.0f);
    const pc::LoadResult back = pc::parse(text);
    CHECK(back.ok && back.dropped == 0);
    CHECK(back.graph.flows().size() == 2u);
    if (back.graph.flows().size() != 2u) { return; }
    CHECK(back.graph.flows()[0].name == "Planes over home" && back.graph.flows()[0].on);
    CHECK(back.graph.flows()[1].name == "ACARS" && !back.graph.flows()[1].on);
    const NodeId radio0 = pc::radioOfFlow(back.graph, back.graph.flows()[0].id);
    const NodeId radio1 = pc::radioOfFlow(back.graph, back.graph.flows()[1].id);
    CHECK(radio0 != kNoNode && radio1 != kNoNode && radio0 != radio1);
    CHECK(radio0 != kNoNode && back.graph.find(radio0)->device == kDongle);
    CHECK(radio1 != kNoNode && back.graph.find(radio1)->device == kDongle2);
    // the command text the page sends the engine carries them too, and is read back exactly
    Graph again;
    std::string why;
    CHECK(pc::graphFromCommandText(pc::graphCommandText(r.graph), again, why));
    CHECK(pc::graphsEqual(again, r.graph));
}

// A patch with no workflow is written byte for byte as before, and a build that knows nothing of workflows reads a patch that has them as a whole patch.
void olderBuildsLoseOnlyTheGrouping() {
    const Graph g = starter();
    CHECK(pc::serialise(g, 0.0f, 0.0f, 1.0f).find("flow") == std::string::npos);
    const QuickResult r = twoWorkflows();
    const std::string text = pc::serialise(r.graph, 0.0f, 0.0f, 1.0f);
    CHECK(text.compare(0, 15, "foxsdr-patch 6\n") == 0);
    CHECK(text.find("\nflow ") != std::string::npos);
}

void removingANodeNeverLeavesAnEmptyWorkflow() {
    QuickResult r = twoWorkflows();
    if (r.placed.size() != 2u) { CHECK(false); return; }
    for (const NodeId id : r.placed[1].added) {
        if (r.graph.find(id) != nullptr && r.graph.find(id)->kind != NodeKind::Radio) { r.graph.removeNode(id); }
    }
    CHECK(r.graph.flows().size() == 1u);
}

void theDraftRebaseCarriesWorkflowEdits() {
    const QuickResult r = twoWorkflows();
    if (r.graph.flows().size() != 2u) { CHECK(false); return; }
    const Graph base = r.graph;
    Graph draft = base;
    pc::renameWorkflow(draft, draft.flows()[0].id, "Renamed here");
    Graph now = base;                                   // the engine moved a radio meanwhile
    now.mutableNode(r.placed[1].radio)->freqHz = 131.0e6;
    CHECK(!pc::graphsEqual(base, draft));
    const Graph out = pc::rebaseDraft(base, draft, now);
    CHECK(out.flows().size() == 2u && out.flows()[0].name == "Renamed here");
    CHECK(out.find(r.placed[1].radio)->freqHz == 131.0e6);
    // a workflow added in the draft arrives with its nodes still grouped
    const QuickResult added = pc::placeQuickStart(base, {pick(ais(), gen())}, ctx({kDongle, kDongle2}));
    const Graph merged = pc::rebaseDraft(base, added.graph, now);
    CHECK(merged.flows().size() == 3u);
    CHECK(merged.flows().size() == 3u && nodeOfKind(merged, merged.flows()[2].id, NodeKind::Decoder) != kNoNode);
}

void stoppingOneWorkflowLeavesTheOtherRunning() {
    QuickResult r = twoWorkflows();
    if (r.graph.flows().size() != 2u) { CHECK(false); return; }
    const FlowId a = r.graph.flows()[0].id;
    const FlowId b = r.graph.flows()[1].id;
    const NodeId ra = r.placed[0].radio;
    const NodeId rb = r.placed[1].radio;
    pc::setWorkflowRunning(r.graph, b, false);
    CHECK(!r.graph.findFlow(b)->on);
    CHECK(r.graph.find(rb)->on == false);   // nothing else uses its radio: it closes
    CHECK(r.graph.find(ra)->on);
    const pc::Plan p = planOf(r.graph);
    CHECK(p.decoders.size() == 1u && p.decoders.size() > 0 && p.decoders[0].radio == ra);
    CHECK(p.sinks.empty());
    pc::setWorkflowRunning(r.graph, b, true);
    CHECK(r.graph.find(rb)->on && planOf(r.graph).decoders.size() == 2u);
    (void)a;
}

void stoppingOneOfTwoOnASharedRadioKeepsTheRadioOpen() {
    QuickResult r = pc::placeQuickStart(starter(), {pick(acarsA(), dev(kDongle)), pick(acarsB(), dev(kDongle))},
                                        ctx({kDongle}));
    if (r.graph.flows().size() != 2u) { CHECK(false); return; }
    const NodeId radio = r.placed[0].radio;
    // the FIRST one placed the spectrum; stopping it must not blank the radio's picture
    pc::setWorkflowRunning(r.graph, r.graph.flows()[0].id, false);
    CHECK(r.graph.find(radio)->on);
    const Graph live = r.graph.effective();
    CHECK(live.count(NodeKind::Display) == 1u);
    const pc::Plan p = planOf(r.graph);
    CHECK(p.decoders.size() == 1u);
    CHECK(p.channels.size() == 1u);
    CHECK(!blockingProblem(p));
    pc::setWorkflowRunning(r.graph, r.graph.flows()[1].id, false);
    CHECK(!r.graph.find(radio)->on);
}

// A hand-wired part on the radio is the user's own: stopping a workflow does not close the radio under it.
void aLoosePartKeepsItsRadioOpen() {
    QuickResult r = pc::placeQuickStart(starter(), {pick(acarsA(), dev(kDongle))}, ctx({kDongle}));
    if (r.graph.flows().size() != 1u) { CHECK(false); return; }
    const NodeId radio = r.placed[0].radio;
    const NodeId ch = r.graph.addNode(NodeKind::Channel, "Mine", PortType::Iq, 900.0f, 900.0f);
    r.graph.connect(radio, 0, ch, 0);
    pc::setWorkflowRunning(r.graph, r.graph.flows()[0].id, false);
    CHECK(r.graph.find(radio)->on);
}

void runningOneOnItsOwnStopsTheRest() {
    QuickResult r = twoWorkflows();
    if (r.graph.flows().size() != 2u) { CHECK(false); return; }
    pc::runWorkflowAlone(r.graph, r.graph.flows()[1].id);
    CHECK(!r.graph.flows()[0].on && r.graph.flows()[1].on);
    CHECK(!r.graph.find(r.placed[0].radio)->on);
    CHECK(r.graph.find(r.placed[1].radio)->on);
}

void removingAWorkflowTakesItsPartsAndItsOwnRadio() {
    QuickResult r = twoWorkflows();
    if (r.graph.flows().size() != 2u) { CHECK(false); return; }
    const FlowId b = r.graph.flows()[1].id;
    CHECK(pc::removeWorkflow(r.graph, b));
    CHECK(r.graph.flows().size() == 1u);
    CHECK(r.graph.find(r.placed[1].radio) == nullptr);
    CHECK(r.graph.count(NodeKind::Radio) == 1u);
    CHECK(planOf(r.graph).decoders.size() == 1u);
    // the last workflow goes, the patch keeps one radio to build on
    CHECK(pc::removeWorkflow(r.graph, r.graph.flows()[0].id));
    CHECK(r.graph.nodes().size() == 1u && r.graph.nodes()[0].kind == NodeKind::Radio);
    CHECK(!pc::removeWorkflow(r.graph, 999u));
}

void removingTheSpectrumsOwnerHandsTheSpectrumOn() {
    QuickResult r = pc::placeQuickStart(starter(), {pick(acarsA(), dev(kDongle)), pick(acarsB(), dev(kDongle))},
                                        ctx({kDongle}));
    if (r.graph.flows().size() != 2u) { CHECK(false); return; }
    const FlowId a = r.graph.flows()[0].id;
    const FlowId b = r.graph.flows()[1].id;
    CHECK(pc::removeWorkflow(r.graph, a));
    CHECK(r.graph.count(NodeKind::Display) == 1u);
    CHECK(nodeOfKind(r.graph, b, NodeKind::Display) != kNoNode);
    CHECK(r.graph.count(NodeKind::Radio) == 1u);
    CHECK(planOf(r.graph).decoders.size() == 1u);
}

void aBadRenameIsRefused() {
    QuickResult r = twoWorkflows();
    if (r.graph.flows().size() != 2u) { CHECK(false); return; }
    CHECK(!pc::renameWorkflow(r.graph, r.graph.flows()[0].id, "   \n "));
    CHECK(r.graph.flows()[0].name == "ADS-B");
    CHECK(!pc::renameWorkflow(r.graph, 999u, "x"));
    CHECK(pc::renameWorkflow(r.graph, r.graph.flows()[0].id, "two\nlines"));
    CHECK(r.graph.flows()[0].name.find('\n') == std::string::npos);
}

// --- My templates -------------------------------------------------------------

void oneWorkflowBecomesATemplateThatKeepsItsRadio() {
    QuickResult r = twoWorkflows();
    if (r.graph.flows().size() != 2u) { CHECK(false); return; }
    const std::string text = pc::templateText(r.graph, r.graph.flows()[1].id);
    CHECK(!text.empty());
    Graph frag;
    CHECK(pc::fragmentFromText(text, frag));
    CHECK(frag.count(NodeKind::Radio) == 1u);
    CHECK(frag.count(NodeKind::Decoder) == 1u);
    CHECK(pc::templateDevice(frag) == kDongle2);
    // placed again into a fresh patch it runs, on the radio it was saved with
    QuickPick p;
    p.name = "Mine";
    p.fragment = frag;
    p.target = pc::defaultTarget(starter(), frag, ctx({kDongle, kDongle2}), pc::templateDevice(frag));
    CHECK(p.target.key == kDongle2);
    const QuickResult placed = pc::placeQuickStart(Graph{}, {p}, ctx({kDongle, kDongle2}));
    CHECK(placed.refusal == QuickRefusal::None);
    CHECK(!blockingProblem(planOf(placed.graph)));
    CHECK(planOf(placed.graph).decoders.size() == 1u);
    CHECK(pc::templateText(r.graph, 999u).empty());
    Graph none;
    CHECK(!pc::fragmentFromText("not a patch", none));
    CHECK(!pc::fragmentFromText(pc::serialise(Graph{}, 0, 0, 1), none));   // no radio in it
}

// The second workflow on a SHARED radio has no spectrum of its own: its template still has the radio and runs.
void aTemplateOfASharedWorkflowCarriesTheRadio() {
    const QuickResult r = pc::placeQuickStart(starter(), {pick(acarsA(), dev(kDongle)), pick(acarsB(), dev(kDongle))},
                                              ctx({kDongle}));
    if (r.graph.flows().size() != 2u) { CHECK(false); return; }
    Graph frag;
    CHECK(pc::fragmentFromText(pc::templateText(r.graph, r.graph.flows()[1].id), frag));
    CHECK(frag.count(NodeKind::Radio) == 1u && frag.count(NodeKind::Decoder) == 1u);
    CHECK(frag.count(NodeKind::Channel) == 1u);
}

void myTemplatesSurviveARestart() {
    QuickResult r = twoWorkflows();
    if (r.graph.flows().size() != 2u) { CHECK(false); return; }
    const std::string text = pc::templateText(r.graph, r.graph.flows()[1].id);
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "fox_quickstart_test";
    fs::create_directories(dir);
    const fs::path file = dir / "config.json";
    fs::remove(file);
    {
        cascade::core::AppConfig cfg;
        cfg.patchTemplates.push_back({"My ACARS", text});
        cfg.patchTemplates.push_back({"broken", "not a patch"});
        std::string err;
        CHECK(cascade::core::ConfigStore::save(file.string(), cfg, err));
    }
    {
        cascade::core::AppConfig back;
        std::string err;
        CHECK(cascade::core::ConfigStore::load(file.string(), back, err));
        CHECK(back.patchTemplates.size() == 1u);   // the entry that is no patch is dropped, the rest survive
        if (back.patchTemplates.size() == 1u) {
            CHECK(back.patchTemplates[0].name == "My ACARS");
            CHECK(back.patchTemplates[0].text == text);
            Graph frag;
            CHECK(pc::fragmentFromText(back.patchTemplates[0].text, frag));
            CHECK(pc::templateDevice(frag) == kDongle2);
        }
    }
    fs::remove(file);
}

// TEMPLATES NEVER KEY A TRANSMITTER (lane rule): no card, however it was saved, places a part that sends. A hand-edited template whose speaker names a transmit
// sink is refused whole.
void noTemplateEverPlacesATransmitSink() {
    for (const Blueprint& b : {adsb(), acarsA(), pager(), ais(), hfRtty()}) {
        const Graph f = pc::fragmentFor(b, kRate);
        CHECK(pc::fragmentReceivesOnly(f));
    }
    Graph bad = pc::fragmentFor(acarsA(), kRate);
    const NodeId spk = bad.addNode(NodeKind::Sink, "Out", PortType::Audio, 10.0f, 900.0f);
    bad.mutableNode(spk)->device = "audio:HackRF TX";
    CHECK(!pc::fragmentReceivesOnly(bad));
    bad.mutableNode(spk)->device = "transmit";
    CHECK(!pc::fragmentReceivesOnly(bad));
    QuickPick p;
    p.name = "bad";
    p.fragment = bad;
    p.target = gen();
    const QuickResult r = pc::placeQuickStart(Graph{}, {p}, ctx({}));
    CHECK(r.refusal == QuickRefusal::BadTemplate);
    CHECK(r.graph.nodes().empty());
}

}  // namespace

int main() {
    severalPicksLayOutWithoutOverlapAndAllRun();
    picksGoBelowWhatIsAlreadyThere();
    radioFitSaysWhy();
    theRangeTableIsTheDriversOwn();
    theDefaultIsAFreeRadioThatCanTuneIt();
    aRadioHeldByAnotherReceiverIsNotTaken();
    aRadioThatCannotTuneItIsRefused();
    thePatchsOwnRadioCapRefusesCleanly();
    theEightRadioCapCountsTheOtherReceivers();
    twoAudioCardsShareARadioWhenBothFit();
    cardsFarApartDoNotShare();
    twoDirectDecodersShareOnlyOnOneCentreAndRate();
    thePickerShowsWhatIsOfferedAndWhatSharing();
    aNewSlotHasNoDeviceAndTheGeneratorIsItsOwnRadioEachTime();
    theUnwiredStarterRadioIsUsed();
    namesAreKeptApart();
    workflowsSaveAndLoadKeepingTheirRadios();
    olderBuildsLoseOnlyTheGrouping();
    removingANodeNeverLeavesAnEmptyWorkflow();
    theDraftRebaseCarriesWorkflowEdits();
    stoppingOneWorkflowLeavesTheOtherRunning();
    stoppingOneOfTwoOnASharedRadioKeepsTheRadioOpen();
    aLoosePartKeepsItsRadioOpen();
    runningOneOnItsOwnStopsTheRest();
    removingAWorkflowTakesItsPartsAndItsOwnRadio();
    removingTheSpectrumsOwnerHandsTheSpectrumOn();
    aBadRenameIsRefused();
    oneWorkflowBecomesATemplateThatKeepsItsRadio();
    aTemplateOfASharedWorkflowCarriesTheRadio();
    myTemplatesSurviveARestart();
    noTemplateEverPlacesATransmitSink();
    return testSummary("test_patch_quickstart");
}
