// patch_quickstart.hpp - the patch panel's QUICK START: several ready-made
// templates placed at once, each on a radio of the user's choosing, and the
// named workflows they become.
//
// WHAT IT IS FOR (owner, 2026-11-27: "a quick stat menu for the patch panel
// would be good where it show you all premade templates ... we would go one
// step better and allow muliple and allow them to the set them to a specica
// radio and add muliple workflows"). The patch panel is the host's own, so
// plugin-first does not apply to it: this is core code.
//
// A TEMPLATE IS A FRAGMENT: a patch of ONE Radio and one chain off it. A
// blueprint's fragment is what placeBlueprint builds on an empty patch
// (fragmentFor), so the gallery and the old one-pick list can never build two
// different chains for one plugin; a saved "My template" is the same shape,
// read back from patch_io's own text. Placing is then one rule for both: pick
// the radio, check it can serve, copy the chain below what is already there.
//
// A WORKFLOW IS A NAMED GROUP IN THE ONE GRAPH (patch_graph.hpp Workflow).
// Radios belong to none: two workflows may share one.
//
// WHICH CARDS MAY SHARE A RADIO (tuneFor). A radio has one centre and one
// rate. An audio decoder, or a listen channel, sits on a Channel cut out of
// that capture, so it only needs its frequency inside the usable band and off
// the zero-IF spike at the centre. An I/Q decoder wired straight to the radio
// takes the whole capture with the radio's centre at DC, so the centre IS its
// frequency, and two of them share only on one frequency and one rate.
//
// ALL OR NOTHING. Several picks are placed on a copy of the patch; if one of
// them cannot be, the patch is left as it was and the refusal names which and
// why. A half-placed set is a patch nobody asked for.
//
// RECEIVE ONLY. A fragment with a test generator or a sink that is not one of
// the receive-side destinations is refused whole (fragmentReceivesOnly), so a
// hand-edited template can never place anything that sends.
//
// PURE FUNCTIONS OF THE GRAPH, as patch_blueprints.hpp is: no device list is
// read and no plugin is loaded here - the app hands both in - so
// tests/test_patch_quickstart.cpp pins every rule.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PATCH_QUICKSTART_HPP
#define CASCADE_CORE_PATCH_QUICKSTART_HPP

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "core/freq_converter.hpp"
#include "core/patch_blueprints.hpp"
#include "core/patch_devices.hpp"
#include "core/patch_graph.hpp"
#include "core/patch_io.hpp"
#include "core/patch_plan.hpp"
#include "core/patch_presets.hpp"

namespace cascade::core::patch {

// The engine opens at most this many radios in total, receivers and patch radios together (engine/device_ledger.hpp, the engine's kMaxReceivers; the owner's
// rule). The patch's own cap, kMaxRadios Radio parts, is the graph's and stays as it is: whichever is reached first refuses.
inline constexpr std::size_t kMaxOpenRadios = 8;

// --- can this radio do it ----------------------------------------------------
//
// THE RANGES ARE THE DRIVERS' OWN NUMBERS (each source's frequencyRangeHz and the constants behind it), repeated here because the question is asked before
// a radio is open and core does not include the drivers; test_patch_quickstart holds the table to their headers. A radio this table does not know - every
// SoapySDR radio, a network one - is "Unsure": offered, and said to be unknown until it opens. Rates are judged only where the driver's limits are fixed.
enum class RadioFit : std::uint8_t { Yes, Unsure, No };
enum class FitWhy : std::uint8_t { Ok, OutsideRange, RateTooHigh, RateTooLow, RangeUnknown, NeedsHfPath, SoundCard, Recording };
struct FitAnswer {
    RadioFit fit = RadioFit::Yes;
    FitWhy why = FitWhy::Ok;
    double loHz = 0.0, hiHz = 0.0;   // the range that was judged against (0, 0: none is known)
};

// `radioHz` is the RADIO's own frequency (after any converter) and `rateHz` the sample rate asked of it; 0 means "none asked" and is not judged.
inline FitAnswer radioFit(const std::string& deviceKey, double radioHz, double rateHz) {
    FitAnswer a;
    if (deviceKey.empty() || isGeneratorKey(deviceKey)) { return a; }
    const auto no = [&a](FitWhy why) {
        a.fit = RadioFit::No;
        a.why = why;
        return a;
    };
    if (isIqFileKey(deviceKey)) { return no(FitWhy::Recording); }
    const std::string driver = deviceDriver(deviceKey);
    // A sound card is tuned by whatever is wired into it; the gallery cannot know what that is.
    if (driver == "soundcard") { return no(FitWhy::SoundCard); }

    const auto outside = [radioHz](double lo, double hi) { return radioHz > 0.0 && (radioHz < lo || radioHz > hi); };
    if (driver == "rtlsdr") {
        a.loHz = 24.0e6;
        a.hiHz = 1766.0e6;
        // The two windows the RTL2832U's resampler can make (Rtl2832u::rateSupported).
        if (rateHz > 3.2e6) { return no(FitWhy::RateTooHigh); }
        if (rateHz > 0.0 && (rateHz <= 225000.0 || (rateHz > 300000.0 && rateHz <= 900000.0))) { return no(FitWhy::RateTooLow); }
        if (radioHz > 0.0 && radioHz < a.loHz) {
            // Below the tuner: only a Blog V4, or direct sampling (from 100 kHz), reaches it. Which one this is, is not known before it opens.
            if (radioHz < 100.0e3) { return no(FitWhy::OutsideRange); }
            a.fit = RadioFit::Unsure;
            a.why = FitWhy::NeedsHfPath;
            return a;
        }
        if (radioHz > a.hiHz) { return no(FitWhy::OutsideRange); }
        return a;
    }
    if (driver == "airspyhf") {
        a.loHz = 9.0e3;
        a.hiHz = 260.0e6;
        // Two bands with a real gap between them (airspyhf_protocol.hpp).
        if (radioHz > 0.0 && !((radioHz >= 9.0e3 && radioHz <= 31.0e6) || (radioHz >= 64.0e6 && radioHz <= 260.0e6))) {
            return no(FitWhy::OutsideRange);
        }
        return a;
    }
    struct Range {
        const char* driver;
        double lo, hi, minRate, maxRate;   // 0 rate: not judged
    };
    static constexpr Range kRanges[] = {
        {"hackrf", 1.0e6, 6.0e9, 2.0e6, 20.0e6}, {"airspy", 24.0e6, 1.75e9, 0.0, 0.0},   {"hydrasdr", 24.0e6, 1.8e9, 0.0, 0.0},
        {"sdrplay", 1.0e3, 2.0e9, 0.0, 0.0},     {"mirisdr", 150.0e3, 2.0e9, 0.0, 0.0}, {"rx888", 10.0e3, 1750.0e6, 0.0, 0.0},
    };
    for (const Range& r : kRanges) {
        if (driver != r.driver) { continue; }
        a.loHz = r.lo;
        a.hiHz = r.hi;
        if (r.maxRate > 0.0 && rateHz > r.maxRate) { return no(FitWhy::RateTooHigh); }
        if (r.minRate > 0.0 && rateHz > 0.0 && rateHz < r.minRate) { return no(FitWhy::RateTooLow); }
        if (outside(r.lo, r.hi)) { return no(FitWhy::OutsideRange); }
        return a;
    }
    a.fit = RadioFit::Unsure;
    a.why = FitWhy::RangeUnknown;
    return a;
}

// --- what a chain asks of its radio ------------------------------------------
struct Demand {
    bool direct = false;   // an I/Q decoder straight off the radio: the radio's centre IS this frequency
    double airHz = 0.0;    // 0: none set yet
};

// What is wired to `radio` now asks of it. An IF filter is looked through; a view asks nothing.
inline std::vector<Demand> demandsOf(const Graph& g, NodeId radio) {
    std::vector<Demand> out;
    const Node* r = g.find(radio);
    if (r == nullptr) { return out; }
    std::vector<NodeId> from{radio};
    for (std::size_t i = 0; i < from.size() && i <= g.nodes().size(); ++i) {
        for (const Wire& w : g.wires()) {
            if (w.from != from[i]) { continue; }
            const Node* n = g.find(w.to);
            if (n == nullptr) { continue; }
            if (n->kind == NodeKind::IfFilter) {
                from.push_back(n->id);
            } else if (n->kind == NodeKind::Channel) {
                out.push_back({false, n->freqHz});
            } else if (n->kind == NodeKind::Decoder) {
                out.push_back({true, radioCentreSet(*r) ? r->freqHz : 0.0});
            }
        }
    }
    return out;
}

enum class ShareWhy : std::uint8_t { Ok, TwoCentres, TwoRates, OutOfBand, OnCentre };

struct SharedTune {
    ShareWhy why = ShareWhy::Ok;
    bool centreSet = false;
    double centreHz = 0.0;
    double rateHz = 0.0;   // 0: no rate asked, the radio keeps its default
};

// One centre and one rate for everything already on a radio (`have`) and what is arriving (`add`). `haveCentre`/`haveRate` are the radio's own settings,
// `addCentre`/`addRate` the fragment's.
inline SharedTune tuneFor(const std::vector<Demand>& have, bool haveCentreSet, double haveCentre, double haveRate,
                          const std::vector<Demand>& add, bool addCentreSet, double addCentre, double addRate, double defaultRate) {
    SharedTune t;
    const bool shared = !have.empty();
    const auto anyDirect = [](const std::vector<Demand>& v) {
        return std::any_of(v.begin(), v.end(), [](const Demand& d) { return d.direct; });
    };
    const bool haveDirect = anyDirect(have);
    const bool addDirect = anyDirect(add);
    const auto effective = [defaultRate](double r) { return r > 0.0 ? r : defaultRate; };

    // --- the rate --------------------------------------------------------------
    if (haveDirect) {
        t.rateHz = haveRate;
        if (addDirect && addRate > 0.0 && std::fabs(addRate - effective(haveRate)) > 0.5) {
            t.why = ShareWhy::TwoRates;
            return t;
        }
    } else if (addDirect && addRate > 0.0) {
        t.rateHz = addRate;
    } else if (shared) {
        t.rateHz = haveRate > 0.0 ? haveRate : addRate;
    } else {
        t.rateHz = addRate > 0.0 ? addRate : haveRate;
    }
    const double rate = effective(t.rateHz);

    // --- the centre -------------------------------------------------------------
    bool fixed = false;
    double fixedAt = 0.0;
    std::vector<ListenChannel> channels;
    for (const std::vector<Demand>* list : {&have, &add}) {
        for (const Demand& d : *list) {
            if (!(d.airHz > 0.0)) { continue; }
            if (!d.direct) {
                channels.push_back({d.airHz, std::string()});
            } else if (!fixed) {
                fixed = true;
                fixedAt = d.airHz;
            } else if (std::fabs(d.airHz - fixedAt) > 0.5) {
                t.why = ShareWhy::TwoCentres;
                return t;
            }
        }
    }
    // Why a centre does not serve the channels: Ok when it does.
    const auto judge = [&channels, rate](double centre) {
        for (const ListenChannel& c : channels) {
            if (!listenInBand(c.hz, centre, rate)) { return ShareWhy::OutOfBand; }
        }
        for (const ListenChannel& c : channels) {
            if (std::fabs(c.hz - centre) < kListenDcClearHz) { return ShareWhy::OnCentre; }
        }
        return ShareWhy::Ok;
    };

    if (fixed) {
        t.centreSet = true;
        t.centreHz = fixedAt;
        t.why = judge(fixedAt);
        return t;
    }
    if (channels.empty()) {
        // Nothing with a frequency: the radio keeps its own, else takes the fragment's (an I/Q card with no preset has none either).
        t.centreSet = haveCentreSet || addCentreSet;
        t.centreHz = haveCentreSet ? haveCentre : addCentre;
        return t;
    }
    // A radio that is already hearing what it has stays where it is.
    if (shared && haveCentreSet && judge(haveCentre) == ShareWhy::Ok) {
        t.centreSet = true;
        t.centreHz = haveCentre;
        return t;
    }
    // On its own, the chain's own centre (a quarter of the rate off its channel) as long as it still serves at this rate.
    if (!shared && addCentreSet && judge(addCentre) == ShareWhy::Ok &&
        (channels.size() > 1 || std::fabs(std::fabs(channels[0].hz - addCentre) - 0.25 * rate) < 1.0)) {
        t.centreSet = true;
        t.centreHz = addCentre;
        return t;
    }
    double centre = 0.0;
    if (channels.size() == 1) {
        centre = channels[0].hz - 0.25 * rate > 0.0 ? channels[0].hz - 0.25 * rate : channels[0].hz + 0.25 * rate;
    } else {
        centre = listenCentre(channels, rate);
    }
    t.why = judge(centre);
    t.centreSet = true;
    t.centreHz = centre;
    return t;
}

// --- fragments -----------------------------------------------------------------
inline const Node* fragmentRadio(const Graph& f) {
    for (const Node& n : f.nodes()) {
        if (n.kind == NodeKind::Radio) { return &n; }
    }
    return nullptr;
}

// What placeBlueprint builds on an empty patch: the Radio (no device yet) and the chain.
inline Graph fragmentFor(const Blueprint& bp, double defaultRateHz) {
    Graph g;
    (void)placeBlueprint(g, bp, std::string(), defaultRateHz);
    return g;
}

// TEMPLATES NEVER KEY A TRANSMITTER: no test generator, and every sink one of the receive-side destinations (patch_graph.hpp's own allow list).
inline bool fragmentReceivesOnly(const Graph& f) {
    if (f.nodes().empty()) { return false; }
    return std::all_of(f.nodes().begin(), f.nodes().end(), [](const Node& n) {
        if (n.kind == NodeKind::Generator) { return false; }
        return n.kind != NodeKind::Sink || generatorMaySink(n.device);
    });
}

// A saved template's text as a fragment: a whole patch (nothing repaired), exactly one Radio and something on it.
inline bool fragmentFromText(const std::string& text, Graph& out) {
    LoadResult r = parse(text);
    if (!r.ok || r.dropped != 0 || r.graph.count(NodeKind::Radio) != 1u || r.graph.nodes().size() < 2u) { return false; }
    out = std::move(r.graph);
    return true;
}

inline std::string templateDevice(const Graph& fragment) {
    const Node* r = fragmentRadio(fragment);
    return r != nullptr ? r->device : std::string();
}

// The radio a workflow's parts hang off.
inline NodeId radioOfFlow(const Graph& g, FlowId flow) {
    if (flow == kNoFlow) { return kNoNode; }
    for (const Node& n : g.nodes()) {
        if (n.flow != flow) { continue; }
        const NodeId r = radioOf(g, n.id);
        if (r != kNoNode) { return r; }
    }
    return kNoNode;
}

namespace detail {

inline PortType nodeFeed(const Node& n) {
    if (!n.inputs.empty()) { return n.inputs[0]; }
    if (!n.outputs.empty()) { return n.outputs[0]; }
    return PortType::Iq;
}

// Adds a copy of `n` (every setting, no workflow) at (x, y); kNoNode when the graph refuses it.
inline NodeId copyNode(Graph& to, const Node& n, float x, float y) {
    const NodeId id = to.addNode(n.kind, n.name, nodeFeed(n), x, y);
    if (Node* c = to.mutableNode(id)) {
        const NodeId keep = c->id;
        *c = n;
        c->id = keep;
        c->x = x;
        c->y = y;
        c->flow = kNoFlow;
    }
    return id;
}

}  // namespace detail

// ONE WORKFLOW ON ITS OWN, as a patch: its radio, its parts and the wires among them. Empty when there is no such workflow.
inline std::string templateText(const Graph& g, FlowId flow) {
    const Workflow* f = g.findFlow(flow);
    const Node* radio = g.find(radioOfFlow(g, flow));
    if (f == nullptr || radio == nullptr) { return {}; }
    Graph t;
    std::map<NodeId, NodeId> map;
    map[radio->id] = detail::copyNode(t, *radio, radio->x, radio->y);
    if (Node* r = t.mutableNode(map[radio->id])) { r->on = true; }
    for (const Node& n : g.nodes()) {
        if (n.flow == flow) { map[n.id] = detail::copyNode(t, n, n.x, n.y); }
    }
    for (const Wire& w : g.wires()) {
        const auto a = map.find(w.from);
        const auto b = map.find(w.to);
        if (a != map.end() && b != map.end()) { (void)t.connect(a->second, w.fromPort, b->second, w.toPort); }
    }
    const FlowId made = t.addFlow(f->name, true);
    for (const auto& [was, now] : map) {
        if (was != radio->id) { t.setFlow(now, made); }
    }
    return serialise(t, 0.0f, 0.0f, 1.0f);
}

// A workflow name nothing in the patch has yet: "ADS-B", then "ADS-B (2)".
inline std::string uniqueFlowName(const Graph& g, const std::string& base) {
    std::string stem = cleanPatchPresetName(base);
    if (stem.empty()) { stem = "Workflow"; }
    const auto taken = [&g](const std::string& name) {
        return std::any_of(g.flows().begin(), g.flows().end(), [&name](const Workflow& f) { return patchPresetNamesMatch(f.name, name); });
    };
    if (!taken(stem)) { return stem; }
    for (std::size_t k = 2;; ++k) {
        const std::string tail = " (" + std::to_string(k) + ")";
        std::string head = stem;
        // Room for the number inside the name's byte limit, cut on a whole character.
        while (!head.empty() && head.size() + tail.size() > kMaxPatchPresetNameBytes) {
            do { head.pop_back(); } while (!head.empty() && (static_cast<unsigned char>(head.back()) & 0xC0u) == 0x80u);
            if (!head.empty() && static_cast<unsigned char>(head.back()) >= 0xC0u) { head.pop_back(); }
        }
        if (!taken(head + tail)) { return head + tail; }
    }
}

// --- placing -------------------------------------------------------------------
struct AttachedRadio {
    std::string key;
    std::string label;
    int heldByReceiver = 0;   // 2..8: another receiver has it open, so the patch cannot; 0: free to the patch
    ConverterSetting conv;    // the up/down converter remembered for it
};

struct RadioTarget {
    enum class Kind : std::uint8_t { Device, Generator, NewSlot };
    Kind kind = Kind::NewSlot;
    std::string key;   // Device only
};

struct QuickPick {
    std::string name;   // the workflow's name (made unique)
    Graph fragment;
    RadioTarget target;
};

enum class QuickRefusal : std::uint8_t {
    None,
    PatchRadiosFull,   // the patch already has kMaxRadios Radio parts
    OpenRadiosFull,    // with the other receivers, one more would pass kMaxOpenRadios
    CannotTune,        // QuickResult::fit says why
    DeviceHeld,        // another receiver has that radio
    DoesNotShare,      // QuickResult::shareWhy says why
    BadTemplate,       // not one radio and its chain, or something that is not receive-only
};

struct QuickContext {
    std::vector<AttachedRadio> radios;   // in the order the picker lists them
    int otherOpenRadios = 1;             // the receivers (radio 1 stays open while the patch has its device)
    double defaultRateHz = 2.0e6;
};

struct QuickPlaced {
    NodeId radio = kNoNode;
    FlowId flow = kNoFlow;
    bool sharedRadio = false;
    std::string sharedWith;      // the first workflow already on that radio
    FitAnswer fit;
    std::vector<NodeId> added;   // every node this pick created
};

struct QuickResult {
    QuickRefusal refusal = QuickRefusal::None;
    int failedPick = -1;
    FitAnswer fit;
    ShareWhy shareWhy = ShareWhy::Ok;
    std::string sharedWith;      // DoesNotShare: the workflow it does not fit beside
    Graph graph;                 // the patch with everything placed; the patch AS IT WAS on a refusal
    std::vector<QuickPlaced> placed;
};

namespace detail {

inline bool wiredOut(const Graph& g, NodeId id) {
    return std::any_of(g.wires().begin(), g.wires().end(), [id](const Wire& w) { return w.from == id; });
}

inline const AttachedRadio* attached(const QuickContext& ctx, const std::string& key) {
    for (const AttachedRadio& r : ctx.radios) {
        if (r.key == key || sameDevice(r.key, key)) { return &r; }
    }
    return nullptr;
}

inline std::string firstFlowOn(const Graph& g, NodeId radio) {
    for (const Workflow& f : g.flows()) {
        if (radioOfFlow(g, f.id) == radio) { return f.name; }
    }
    return {};
}

}  // namespace detail

// Places every pick, in order, or none of them.
inline QuickResult placeQuickStart(const Graph& start, const std::vector<QuickPick>& picks, const QuickContext& ctx) {
    QuickResult out;
    Graph g = start;
    const auto refuse = [&out, &start](QuickRefusal why, std::size_t pick) {
        out.refusal = why;
        out.failedPick = static_cast<int>(pick);
        out.graph = start;
        out.placed.clear();
        return out;
    };

    for (std::size_t i = 0; i < picks.size(); ++i) {
        const QuickPick& p = picks[i];
        const Node* fr = fragmentRadio(p.fragment);
        if (fr == nullptr || p.fragment.count(NodeKind::Radio) != 1u || !fragmentReceivesOnly(p.fragment)) {
            return refuse(QuickRefusal::BadTemplate, i);
        }
        const bool device = p.target.kind == RadioTarget::Kind::Device;
        const std::string wanted = device ? p.target.key
                                          : (p.target.kind == RadioTarget::Kind::Generator ? std::string(kGeneratorKey) : std::string());
        const AttachedRadio* at = device ? detail::attached(ctx, wanted) : nullptr;
        if (at != nullptr && at->heldByReceiver > 0) { return refuse(QuickRefusal::DeviceHeld, i); }

        // --- which Radio part -------------------------------------------------
        // One that names the device (one device, one radio); else, for the generator and a new slot, an unwired one already set to just that.
        NodeId radio = kNoNode;
        for (const Node& n : g.nodes()) {
            if (n.kind != NodeKind::Radio) { continue; }
            if (device && sameDevice(n.device, wanted)) {
                radio = n.id;
                break;
            }
            if (!device && n.device == wanted && !detail::wiredOut(g, n.id)) {
                radio = n.id;
                break;
            }
        }
        // Else an unwired Radio is taken over - the one the page opens with - unless a later pick wants the device it names. A new slot takes only one with no
        // device: it must not quietly strip the starter radio of its own.
        if (radio == kNoNode && p.target.kind != RadioTarget::Kind::NewSlot) {
            for (const Node& n : g.nodes()) {
                if (n.kind != NodeKind::Radio || detail::wiredOut(g, n.id)) { continue; }
                bool reserved = false;
                for (std::size_t j = i + 1; j < picks.size(); ++j) {
                    reserved = reserved || (picks[j].target.kind == RadioTarget::Kind::Device && sameDevice(n.device, picks[j].target.key));
                }
                if (!reserved) {
                    radio = n.id;
                    break;
                }
            }
        }
        const bool created = radio == kNoNode;
        if (created) {
            if (g.count(NodeKind::Radio) >= kMaxRadios) { return refuse(QuickRefusal::PatchRadiosFull, i); }
            if (g.count(NodeKind::Radio) + static_cast<std::size_t>(std::max(0, ctx.otherOpenRadios)) + 1u > kMaxOpenRadios) {
                return refuse(QuickRefusal::OpenRadiosFull, i);
            }
        }
        const bool shared = !created && detail::wiredOut(g, radio);

        // --- its centre and rate ------------------------------------------------
        const Node* have = created ? nullptr : g.find(radio);
        const std::vector<Demand> haveDemands = created ? std::vector<Demand>{} : demandsOf(g, radio);
        // An unwired radio's own settings are not a demand: it is retuned to the chain. Its rate stands when the chain asks none.
        const SharedTune tune =
            tuneFor(haveDemands, have != nullptr && radioCentreSet(*have), have != nullptr ? have->freqHz : 0.0,
                    have != nullptr && (shared || sameDevice(have->device, wanted)) ? have->rateHz : 0.0, demandsOf(p.fragment, fr->id),
                    radioCentreSet(*fr), fr->freqHz, fr->rateHz, ctx.defaultRateHz);
        out.sharedWith = shared ? detail::firstFlowOn(g, radio) : std::string();
        if (tune.why != ShareWhy::Ok) {
            out.shareWhy = tune.why;
            if (shared) { return refuse(QuickRefusal::DoesNotShare, i); }
            out.fit = FitAnswer{RadioFit::No, FitWhy::RateTooLow, 0.0, 0.0};
            return refuse(QuickRefusal::CannotTune, i);
        }
        FitAnswer fit;
        if (device) {
            const ConverterSetting conv = at != nullptr ? at->conv : ConverterSetting{};
            if (tune.centreSet && !airReachable(conv, tune.centreHz)) {
                fit = FitAnswer{RadioFit::No, FitWhy::OutsideRange, 0.0, 0.0};
            } else {
                fit = radioFit(wanted, tune.centreSet && tune.centreHz > 0.0 ? radioFromAir(conv, tune.centreHz) : 0.0, tune.rateHz);
            }
            if (fit.fit == RadioFit::No) {
                out.fit = fit;
                return refuse(QuickRefusal::CannotTune, i);
            }
        }

        // --- where it goes: below everything already there ----------------------
        QuickPlaced placed;
        placed.sharedRadio = shared;
        placed.sharedWith = out.sharedWith;
        placed.fit = fit;
        bool any = false;
        float minX = 0.0f, maxY = 0.0f;
        for (const Node& n : g.nodes()) {
            if (!shared && !created && n.id == radio) { continue; }   // it is about to move to the workflow's corner
            minX = any ? std::min(minX, n.x) : n.x;
            maxY = any ? std::max(maxY, n.y + n.h) : n.y + n.h;
            any = true;
        }
        const float originX = any ? minX : kBlueprintHomeX;
        const float originY = any ? maxY + kBlueprintBelowGap : kBlueprintHomeY;
        // A radio that has a spectrum already is not given a second one.
        const bool hasView = !created && std::any_of(g.wires().begin(), g.wires().end(), [&g, radio](const Wire& w) {
            const Node* n = g.find(w.to);
            return w.from == radio && n != nullptr && n->kind == NodeKind::Display;
        });
        std::vector<NodeId> skip;
        if (shared && hasView) {
            for (const Wire& w : p.fragment.wires()) {
                const Node* n = p.fragment.find(w.to);
                if (w.from == fr->id && n != nullptr && n->kind == NodeKind::Display) { skip.push_back(n->id); }
            }
        }
        float fragX = fr->x, fragY = fr->y;
        for (const Node& n : p.fragment.nodes()) {
            if (std::find(skip.begin(), skip.end(), n.id) != skip.end()) { continue; }
            fragX = std::min(fragX, n.x);
            fragY = std::min(fragY, n.y);
        }
        const float dx = originX - fragX;
        const float dy = originY - fragY;

        // --- the radio ---------------------------------------------------------
        if (created) {
            // Not translated: a node's name is data saved with the patch.
            radio = g.addNode(NodeKind::Radio, "Radio", PortType::Iq, fr->x + dx, fr->y + dy);
            placed.added.push_back(radio);
        }
        if (Node* r = g.mutableNode(radio)) {
            if (!shared) {
                r->x = fr->x + dx;
                r->y = fr->y + dy;
                // A Radio that names this device already keeps its own key (the same dongle can be listed twice).
                if (created || !(device && sameDevice(r->device, wanted))) {
                    r->device = wanted;
                    r->rateHz = 0.0;
                }
            }
            r->on = true;
            if (tune.rateHz > 0.0) { r->rateHz = tune.rateHz; }
            if (tune.centreSet) {
                r->freqHz = tune.centreHz;
                r->centreChosen = true;
            }
        }
        placed.radio = radio;

        // --- the chain -------------------------------------------------------------
        std::map<NodeId, NodeId> map;
        map[fr->id] = radio;
        const std::string flowName = uniqueFlowName(g, p.name);
        const FlowId flow = g.addFlow(flowName, true);
        for (const Node& n : p.fragment.nodes()) {
            if (n.id == fr->id || std::find(skip.begin(), skip.end(), n.id) != skip.end()) { continue; }
            const NodeId id = detail::copyNode(g, n, n.x + dx, n.y + dy);
            if (id == kNoNode) { return refuse(QuickRefusal::BadTemplate, i); }
            map[n.id] = id;
            g.setFlow(id, flow);
            placed.added.push_back(id);
        }
        for (const Wire& w : p.fragment.wires()) {
            const auto a = map.find(w.from);
            const auto b = map.find(w.to);
            if (a != map.end() && b != map.end()) { (void)g.connect(a->second, w.fromPort, b->second, w.toPort); }
        }
        g.pruneFlows();
        placed.flow = flow;
        out.placed.push_back(std::move(placed));
    }
    out.sharedWith.clear();
    out.graph = std::move(g);
    return out;
}

// --- the picker ------------------------------------------------------------------
struct RadioOption {
    RadioTarget target;
    std::string label;           // the attached radio's own label; empty for the generator and the new slot (the page words those)
    int heldByReceiver = 0;
    bool offered = false;
    bool shares = false;         // placing here puts it on a radio another workflow is using
    std::string sharesWith;
    QuickRefusal refusal = QuickRefusal::None;
    FitAnswer fit;
    ShareWhy shareWhy = ShareWhy::Ok;
};

// The patch with the picks before `index` placed where they are set to go; one that cannot be placed is left out.
inline Graph patchBefore(const Graph& g, const std::vector<QuickPick>& picks, std::size_t index, const QuickContext& ctx) {
    std::vector<QuickPick> sofar;
    Graph last = g;
    for (std::size_t i = 0; i < index && i < picks.size(); ++i) {
        sofar.push_back(picks[i]);
        QuickResult r = placeQuickStart(g, sofar, ctx);
        if (r.refusal == QuickRefusal::None) {
            last = std::move(r.graph);
        } else {
            sofar.pop_back();
        }
    }
    return last;
}

inline RadioOption judgeTarget(const Graph& before, const Graph& fragment, const RadioTarget& target, const QuickContext& ctx) {
    RadioOption o;
    o.target = target;
    QuickPick p;
    p.name = "pick";
    p.fragment = fragment;
    p.target = target;
    const QuickResult r = placeQuickStart(before, {p}, ctx);
    o.refusal = r.refusal;
    o.offered = r.refusal == QuickRefusal::None;
    if (o.offered && !r.placed.empty()) {
        o.shares = r.placed[0].sharedRadio;
        o.sharesWith = r.placed[0].sharedWith;
        o.fit = r.placed[0].fit;
    } else {
        o.fit = r.fit;
        o.shareWhy = r.shareWhy;
        o.sharesWith = r.sharedWith;
    }
    return o;
}

// Every radio the pick at `index` could go on: the attached ones in the list's order, then the signal generator, then a new radio slot.
inline std::vector<RadioOption> radioOptions(const Graph& g, const std::vector<QuickPick>& picks, std::size_t index, const QuickContext& ctx) {
    std::vector<RadioOption> out;
    if (index >= picks.size()) { return out; }
    const Graph before = patchBefore(g, picks, index, ctx);
    for (const AttachedRadio& r : ctx.radios) {
        RadioOption o = judgeTarget(before, picks[index].fragment, {RadioTarget::Kind::Device, r.key}, ctx);
        o.label = r.label;
        o.heldByReceiver = r.heldByReceiver;
        out.push_back(std::move(o));
    }
    out.push_back(judgeTarget(before, picks[index].fragment, {RadioTarget::Kind::Generator, ""}, ctx));
    out.push_back(judgeTarget(before, picks[index].fragment, {RadioTarget::Kind::NewSlot, ""}, ctx));
    return out;
}

// THE BEST FIT: the device the template was saved with when it is free; else a free radio that can certainly tune it, then a free one whose range is not
// known; else one it can share, in the same order; else a new radio slot - or, on a machine with no radio at all, the signal generator (what a blueprint
// does today). `before` is the patch with the earlier picks already on it.
inline RadioTarget defaultTarget(const Graph& before, const Graph& fragment, const QuickContext& ctx, const std::string& preferred = std::string()) {
    std::vector<RadioOption> options;
    bool anyRadio = false;
    for (const AttachedRadio& r : ctx.radios) {
        options.push_back(judgeTarget(before, fragment, {RadioTarget::Kind::Device, r.key}, ctx));
        anyRadio = anyRadio || (deviceDriver(r.key) != "soundcard" && !isIqFileKey(r.key));
    }
    if (!preferred.empty()) {
        if (isGeneratorKey(preferred)) { return {RadioTarget::Kind::Generator, ""}; }
        for (const RadioOption& o : options) {
            if (o.offered && !o.shares && sameDevice(o.target.key, preferred)) { return o.target; }
        }
    }
    for (const bool sharing : {false, true}) {
        for (const RadioFit want : {RadioFit::Yes, RadioFit::Unsure}) {
            for (const RadioOption& o : options) {
                if (o.offered && o.shares == sharing && o.fit.fit == want) { return o.target; }
            }
        }
    }
    if (!anyRadio) { return {RadioTarget::Kind::Generator, ""}; }
    return {RadioTarget::Kind::NewSlot, ""};
}

// --- a workflow's own controls -----------------------------------------------
inline bool renameWorkflow(Graph& g, FlowId flow, std::string_view name) {
    Workflow* f = g.mutableFlow(flow);
    const std::string clean = cleanPatchPresetName(name);
    if (f == nullptr || clean.empty()) { return false; }
    f->name = clean;
    return true;
}

namespace detail {

// Whether anything on this radio still wants it open: a part wired to it that is not a spectrum, in a running workflow or in none.
inline bool radioWanted(const Graph& g, NodeId radio) {
    return std::any_of(g.wires().begin(), g.wires().end(), [&g, radio](const Wire& w) {
        if (w.from != radio) { return false; }
        const Node* n = g.find(w.to);
        if (n == nullptr || n->kind == NodeKind::Display) { return false; }
        const Workflow* f = g.findFlow(n->flow);
        return f == nullptr || f->on;
    });
}

}  // namespace detail

// RUN or STOP one workflow. Running switches its radio on; stopping switches the radio off only when nothing else on it wants it.
inline void setWorkflowRunning(Graph& g, FlowId flow, bool on) {
    Workflow* f = g.mutableFlow(flow);
    if (f == nullptr) { return; }
    f->on = on;
    const NodeId radio = radioOfFlow(g, flow);
    if (Node* r = g.mutableNode(radio)) {
        if (on) {
            r->on = true;
        } else if (!detail::radioWanted(g, radio)) {
            r->on = false;
        }
    }
}

// RUN on one workflow while the patch is stopped: it runs ON ITS OWN. Every other workflow and radio is switched off, so what the switches show is what
// starts.
inline void runWorkflowAlone(Graph& g, FlowId flow) {
    if (g.findFlow(flow) == nullptr) { return; }
    std::vector<FlowId> ids;
    for (const Workflow& f : g.flows()) { ids.push_back(f.id); }
    for (const FlowId id : ids) { g.mutableFlow(id)->on = id == flow; }
    const NodeId mine = radioOfFlow(g, flow);
    std::vector<NodeId> radios;
    for (const Node& n : g.nodes()) {
        if (n.kind == NodeKind::Radio) { radios.push_back(n.id); }
    }
    for (const NodeId id : radios) { g.mutableNode(id)->on = id == mine; }
}

// REMOVE a workflow's parts. A view another workflow also uses (the spectrum of a shared radio, a Map two of them feed) is handed to that one. Its radio
// goes too when nothing is left on it - except the patch's last radio, which stays to build on.
inline bool removeWorkflow(Graph& g, FlowId flow) {
    if (g.findFlow(flow) == nullptr) { return false; }
    const NodeId radio = radioOfFlow(g, flow);
    FlowId neighbour = kNoFlow;   // another workflow on the same radio
    for (const Workflow& f : g.flows()) {
        if (f.id != flow && radio != kNoNode && radioOfFlow(g, f.id) == radio) {
            neighbour = f.id;
            break;
        }
    }
    std::vector<NodeId> members;
    for (const Node& n : g.nodes()) {
        if (n.flow == flow) { members.push_back(n.id); }
    }
    std::vector<std::pair<NodeId, FlowId>> keep;
    for (const NodeId id : members) {
        const Node* n = g.find(id);
        if (n->kind != NodeKind::Display && n->kind != NodeKind::Map && n->kind != NodeKind::Table) { continue; }
        for (const Wire& w : g.wires()) {
            if (w.to != id) { continue; }
            const Node* from = g.find(w.from);
            if (w.from == radio && neighbour != kNoFlow) {
                keep.push_back({id, neighbour});
                break;
            }
            if (from != nullptr && from->flow != kNoFlow && from->flow != flow) {
                keep.push_back({id, from->flow});
                break;
            }
        }
    }
    for (const auto& [id, to] : keep) { g.setFlow(id, to); }
    for (const NodeId id : members) {
        if (std::none_of(keep.begin(), keep.end(), [id](const auto& k) { return k.first == id; })) { g.removeNode(id); }
    }
    g.dropFlow(flow);
    if (g.find(radio) != nullptr && !detail::wiredOut(g, radio)) {
        if (g.count(NodeKind::Radio) > 1u) {
            g.removeNode(radio);
        } else if (Node* r = g.mutableNode(radio)) {
            r->on = true;
        }
    }
    return true;
}

}  // namespace cascade::core::patch

#endif  // CASCADE_CORE_PATCH_QUICKSTART_HPP
