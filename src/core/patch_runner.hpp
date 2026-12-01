// patch_runner.hpp - the strips a patch is currently running, and the hand-off
// that lets them be replaced while audio is playing.
//
// THIS FILE IS ABOUT ONE PROBLEM AND IT IS NOT DSP. patch_strip.hpp already
// demodulates a channel correctly. What is left is that the user rewires the
// patch on the GUI thread while the DSP thread is halfway through a block, and
// the set of strips has to change without the DSP thread ever seeing a
// half-built one, taking a lock, or allocating.
//
// THE RULE, and everything here follows from it:
//
//   THE GUI THREAD BUILDS. THE DSP THREAD ADOPTS AND OWNS.
//
// publish() is called from the GUI thread with a set that is already complete -
// every vector sized, every filter designed, every allocation done. It stores
// the pointer and returns. The DSP thread calls adopt() at the top of its
// block; if something was published it takes it, and from that instant it is
// the only thread that touches it. The GUI thread never reads or writes a set
// it has published, so there is no sharing to synchronise beyond the pointer
// itself.
//
// WHY NOT A MUTEX. A lock held on the audio thread is a lock the GUI thread can
// make it wait on, and a GUI thread that is swapping a patch is doing
// allocation and file I/O. This product has already shipped one hang whose
// stack was the GUI thread blocked in a write; the audio thread must never be
// able to join that queue.
//
// WHY NOT REBUILD ON THE DSP THREAD. It is simpler to pass the plan across and
// build the strips where they are used - and it puts a filter design and half
// a dozen allocations inside the audio callback, which is the definition of a
// dropout. The build belongs where a pause is invisible.
//
// EVERY SET DIES ON THE GUI THREAD. A set the DSP thread stops running -
// because a newer one was adopted, or because clear() asked it to stop - is
// not destroyed there. It is handed back through a retired list, and reap(),
// called by the GUI thread every frame, destroys it. A set that was published
// and superseded before it was ever adopted is released inside publish() or
// clear(), which are GUI-thread calls anyway. So no set's destructor ever runs
// on the audio thread, which is what lets a set own things that must be closed
// on the control thread - a plugin's decoder handle, whose destroy() the ABI
// requires there and after the last process().
//
// clear() IS A REQUEST. Before 0.99.15 it reset the running set directly, and
// it is called from the GUI thread when the patch page closes - so closing the
// page with a patch playing freed the strips the DSP thread was inside. The
// runner test reproduced that as a segfault on every run.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PATCH_RUNNER_HPP
#define CASCADE_CORE_PATCH_RUNNER_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/patch_graph.hpp"
#include "core/plugin_abi.h"
#include "core/plugin_calls.hpp"
#include "core/host_image.hpp"
#include "core/patch_nodes.hpp"   // wire-a second pass
#include "core/patch_plan.hpp"
#include "core/patch_audio.hpp"
#include "core/patch_strip.hpp"
#include "dsp/resampler.hpp"
#include "dsp/squelch.hpp"

namespace cascade::core::patch {

// One running channel: the strip, what it is demodulating, and where its audio
// goes. `audio` is preallocated so process() never grows it on the DSP thread.
// wire-a second pass begin: A CHANNEL'S OWN GATE. The airband monitor's per-channel settings (core/airband_gate.hpp) replace the shared level squelch of one channel with that channel's own: a filter chain, a level or
// SNR squelch, optional outputs. process() works in place on the channel's copy of the audio and says whether the gate is open; levelDb() / isOpen() are what the squelch meters read. Audio thread only.
class ChannelGate {
public:
    virtual ~ChannelGate() = default;
    virtual bool process(const std::complex<float>* baseband, float* audio, std::size_t n) = 0;
    virtual float levelDb() const = 0;
    virtual bool isOpen() const = 0;
};
// wire-a second pass end

struct RunningChannel {
    NodeId node = kNoNode;
    // wire-a second pass: the IF filter parts between the radio and this channel, nearest the radio first (core/patch_nodes.hpp). Each runs on a copy of the radio's block before the strip sees it.
    std::vector<std::unique_ptr<cascade::dsp::IfFilter>> pre;
    std::vector<std::complex<float>> preIq;
    Strip strip;
    Demod mode = Demod::Am;
    std::vector<float> audio;
    std::size_t produced = 0;   // samples written into `audio` this block
    // The channel itself, tuned and decimated, for an I/Q decoder hung off
    // it. Filled only when one is (`wantIq`), because copying baseband nobody
    // reads is work on the audio thread for nothing.
    bool wantIq = false;
    std::vector<std::complex<float>> iq;
    // THE SQUELCH (0.99.18), for a channel that feeds a demodulator. It gates
    // a COPY of the audio - `gated` - which is what the speakers and files
    // are given; a decoder behind the demodulator still gets every sample,
    // because a squelch that opens a few milliseconds late clips the start of
    // exactly the burst a decoder is waiting for. Always present when there is
    // a demodulator: "off" is a threshold nothing falls below, so turning it
    // on and off never rebuilds the set (which would restart its decoders).
    std::unique_ptr<cascade::dsp::Squelch> squelch;
    std::unique_ptr<ChannelGate> gate;   // wire-a second pass: when set, it does the squelch's work for this channel (the squelch above stays, unused, so every reader of `squelch` keeps its meaning)
    float squelchDb = 0.0f;       // the threshold the squelch is set to now
    std::vector<float> gated;
    // THIS CHANNEL'S SHARE OF THE MIX (0.99.66), times StripSet::mixGain, in
    // a mixAll set (the airband monitor); no other path reads it. An FM
    // strip's audio is radians per sample and an AM strip's a normalised
    // envelope, so the monitor levels them against each other here.
    float mixLevel = 1.0f;
};

// The threshold that means "squelch off": far below any channel's noise.
inline constexpr float kSquelchOffDb = -200.0f;

// --- plugin decoders -----------------------------------------------------------
//
// What the builder needs to call one catalogue entry: its API table, exactly
// one of the two set. Parallel to the DecoderInfo list compile() was given -
// index i here is index i there. Pointers into a loaded module, so they are
// valid only until the plugin host unloads it, and Runner::flushNow() must run
// before it does.
struct PluginApis {
    const CascadeDecoderApi* audio = nullptr;
    const CascadeIqDecoderApi* iq = nullptr;
    const CascadeImageDecoderApi* image = nullptr;
};

// The largest block a decoder is handed in one call. A radio-fed decoder sees
// whole device blocks, which can be large; slicing them keeps every scratch
// buffer a fixed size allocated at build time.
inline constexpr std::size_t kDecoderSlice = 16384;

// One running plugin instance.
//
// ITS HANDLE IS DESTROYED IN ITS DESTRUCTOR, and that is safe only because of
// where the destructor runs: a RunningDecoder lives inside a StripSet, and a
// StripSet only ever dies on the GUI thread, after the DSP thread has stopped
// running it (see the note at the top of this file). That is precisely the
// ABI's rule - destroy() on the control thread, after the last process() and
// poll_text() - so the lifetime rules of the set ARE the plugin's lifetime
// rules, and nothing here has to remember to call destroy().
struct RunningDecoder {
    NodeId node = kNoNode;
    NodeId channel = kNoNode;
    DecoderSource source = DecoderSource::Radio;
    std::string name;                     // the node's name, which tags its text
    bool privateData = false;             // the plugin's CASCADE_FLAG_PRIVATE_DATA, which tags its text too (the node's name says nothing about the plugin)
    const CascadeDecoderApi* audioApi = nullptr;
    const CascadeIqDecoderApi* iqApi = nullptr;
    const CascadeImageDecoderApi* imageApi = nullptr;
    void* handle = nullptr;
    // The containment's slot for this decoder's plugin (core/plugin_fault.hpp): the calls below are made through it, and a plugin that
    // was switched off is neither fed nor polled nor destroyed.
    cascade::core::fault::Slot* slot = nullptr;
    // PICTURES: polled on the DSP thread (poll_image must be serialised with
    // process() on the same instance, and this path takes no lock), no more
    // often than every kImagePollFrames of input, copied out and released at
    // once. `rateHz` sizes that interval; `lastImagePoll` is when it last ran.
    double rateHz = 0.0;
    std::uint64_t lastImagePoll = 0;
    std::uint64_t imageRevision = 0;
    bool failed = false;                  // poll_text said "permanently failed"

    // Resampling from the source's rate to the plugin's. Absent when they
    // match. An I/Q stream needs two - I and Q through identical filters, so
    // they stay in phase - and an audio stream one.
    std::unique_ptr<cascade::dsp::RationalResampler> rsI;
    std::unique_ptr<cascade::dsp::RationalResampler> rsQ;
    std::vector<float> inI, inQ, outI, outQ;   // one slice each, preallocated
    std::vector<float> interleaved;            // I,Q,I,Q for process()

    std::string partial;                  // a line poll_text split across polls
    std::uint64_t framesFed = 0;          // what process() has been handed
    // Index into StripSet::channels of the channel this is fed from, fixed at
    // build time so the audio thread does not search for it every block.
    std::size_t chanIndex = static_cast<std::size_t>(-1);

    RunningDecoder() = default;
    RunningDecoder(const RunningDecoder&) = delete;
    RunningDecoder& operator=(const RunningDecoder&) = delete;
    ~RunningDecoder() {
        if (handle == nullptr) { return; }
        if (iqApi != nullptr) {
            cascade::core::calls::destroy(slot, iqApi, handle);
        } else if (audioApi != nullptr) {
            cascade::core::calls::destroy(slot, audioApi, handle);
        } else if (imageApi != nullptr) {
            // No borrow can be outstanding: every successful poll_image is
            // released before pollImage() returns, as the ABI requires before
            // destroy().
            cascade::core::calls::destroy(slot, imageApi, handle);
        }
    }
};

// A decoded line on its way to the GUI, tagged with the node that said it.
struct PatchLine {
    NodeId node = kNoNode;
    std::string source;
    std::string text;
    bool privateData = false;   // see DecoderInfo::privateData
};

// Everything the DSP thread needs to run a patch. Built complete on the GUI
// thread; touched by exactly one thread at a time thereafter.
struct StripSet {
    std::vector<RunningChannel> channels;
    // Behind unique_ptr because a RunningDecoder owns a plugin handle and
    // must never be copied or moved-from in a way that could destroy it twice.
    std::vector<std::unique_ptr<RunningDecoder>> decoders;
    // Decoder nodes whose plugin was asked to create() an instance and
    // returned NULL. Kept so the canvas can say "the plugin refused to start"
    // rather than showing a node that looks ready and does nothing.
    std::vector<NodeId> refused;

    // THE LISTENING CHANNEL'S CONVERSION TO THE SINK'S RATE. A strip runs
    // at whatever whole division of the device rate lands nearest 48 kHz -
    // 62500 on a 2 MS/s generator, 47628 on an RTL-SDR at 2.048 - and the
    // sink wants exactly 48000, so this is not optional and it is not a
    // rounding. Built here, on the GUI thread, with everything else.
    std::unique_ptr<cascade::dsp::RationalResampler> toAudio;
    std::vector<float> resampled;   // preallocated scratch for one block
    // Which channel's audio reaches the speaker. Exactly one, because mixing
    // two demodulated channels is not defined here - the graph refuses
    // fan-in on samples for the same reason.
    NodeId listening = kNoNode;

    // ...EXCEPT FOR THE AIRBAND MONITOR (2026-10, core/airband_monitor.hpp),
    // which is not a graph and is defined as a mix: every channel's SQUELCHED
    // audio, times mixGain (and its own RunningChannel::mixLevel), summed and
    // played. A closed squelch contributes silence, so what is heard is
    // whoever is talking. Every channel of such a set runs at the same rate
    // (one decimation), so the sum is taken at the strips' rate and
    // resampled once. `listening` is ignored while this is set.
    bool mixAll = false;
    float mixGain = 1.0f;
    std::vector<float> mix;   // preallocated, kMaxBlockAudio

    // EVERY SPEAKER, EACH TO ITS OWN OUTPUT (0.99.17). One tap per audio Sink
    // on this radio: its channel's audio converted to 48 kHz and written to
    // the sink's destination - a WAV or MP3 file, the speakers, or another
    // sound device (patch_audio.hpp). The destination is SHARED with the GUI's
    // table of outputs, so a rebuild that keeps a speaker keeps its file open
    // rather than starting a new one; the set owning it is what guarantees it
    // outlives every write.
    struct AudioTap {
        NodeId sink = kNoNode;
        std::size_t chanIndex = 0;
        std::unique_ptr<cascade::dsp::RationalResampler> rs;
        std::vector<float> out;
        std::shared_ptr<AudioDest> dest;
        // wire-a second pass: a tap fed through a Mixer sums these channels (indices into `channels`, each times its gain) at the strips' common rate, then resamples the sum once
        std::vector<std::size_t> mixIdx;
        std::vector<float> mixGain;
        std::vector<float> mixBuf;
    };
    std::vector<AudioTap> taps;
};

// The most audio one block can produce per channel. process() writes no more
// than this and reports what it wrote, so a caller that hands over an
// unexpectedly large block loses samples rather than the DSP thread growing a
// vector inside the callback.
inline constexpr std::size_t kMaxBlockAudio = 65536;

// Builds the set a plan describes. GUI THREAD ONLY - it allocates.
// A plugin's text lines are capped at this length. A decoder that never sends a
// newline would otherwise grow `partial` without bound on the audio thread.
inline constexpr std::size_t kMaxLineBytes = 4096;

// Builds the decoder instances a plan describes into `set`. GUI THREAD ONLY:
// it calls create(), which the ABI requires on the control thread, and it
// allocates every buffer the DSP thread will use.
// `radio` limits it to the decoders on that radio; kNoNode builds them all.
inline void buildDecoders(StripSet& set, const Plan& plan, const Graph& g,
                          const std::vector<DecoderInfo>& catalogue,
                          const std::vector<PluginApis>& apis, NodeId radio = kNoNode) {
    for (const DecoderPlan& dp : plan.decoders) {
        if (radio != kNoNode && dp.radio != radio) { continue; }
        if (dp.plugin >= apis.size() || dp.plugin >= catalogue.size()) { continue; }
        const PluginApis& a = apis[dp.plugin];
        const bool iqFeed = dp.source != DecoderSource::Audio;
        // The plugin's slot, by its module file: a patch node's decoder is a plugin's instance like any other, and a plugin that was switched
        // off this session builds none.
        cascade::core::fault::Slot* const slot = cascade::core::fault::slotFor(catalogue[dp.plugin].key);
        if (cascade::core::fault::isQuarantined(slot)) {
            set.refused.push_back(dp.node);
            continue;
        }

        auto d = std::make_unique<RunningDecoder>();
        d->node = dp.node;
        d->channel = dp.channel;
        d->source = dp.source;
        const Node* n = g.find(dp.node);
        d->name = (n != nullptr && !n->name.empty()) ? n->name : catalogue[dp.plugin].name;
        d->privateData = catalogue[dp.plugin].privateData;
        d->slot = slot;

        if (dp.source != DecoderSource::Radio) {
            for (std::size_t i = 0; i < set.channels.size(); ++i) {
                if (set.channels[i].node == dp.channel) {
                    d->chanIndex = i;
                    break;
                }
            }
            if (d->chanIndex >= set.channels.size()) { continue; }
        }

        const bool resample = std::fabs(dp.rateHz - dp.inRateHz) > 1e-6 * dp.rateHz;
        const unsigned inR = resample ? resampleInputRate(dp.inRateHz, dp.rateHz) : 0u;
        if (resample && inR == 0u) {
            // The plan refuses these, so this is a guard for a caller that
            // built a plan by hand - never a resampler with a zero rate.
            set.refused.push_back(dp.node);
            continue;
        }

        // create() last among the things that can fail, so a node skipped
        // for any other reason never leaves a live handle behind.
        d->rateHz = dp.rateHz;
        if (catalogue[dp.plugin].image) {
            // A picture decoder takes either input through one table; an
            // audio-input one is told centre 0, as the ABI specifies.
            if (a.image == nullptr) {
                set.refused.push_back(dp.node);
                continue;
            }
            d->imageApi = a.image;
            d->handle = cascade::core::calls::create(slot, a.image, dp.rateHz, iqFeed ? dp.centreHz : 0.0);
        } else if (iqFeed) {
            if (a.iq == nullptr) {
                set.refused.push_back(dp.node);
                continue;
            }
            d->iqApi = a.iq;
            d->handle = cascade::core::calls::create(slot, a.iq, dp.rateHz, dp.centreHz);
        } else {
            if (a.audio == nullptr) {
                set.refused.push_back(dp.node);
                continue;
            }
            d->audioApi = a.audio;
            d->handle = cascade::core::calls::create(slot, a.audio, static_cast<std::uint32_t>(dp.rateHz + 0.5));
        }
        if (d->handle == nullptr) {
            // The ABI's "the plugin is unusable": nothing else may be called
            // on it, and with a null handle the destructor calls nothing.
            set.refused.push_back(dp.node);
            continue;
        }

        std::size_t outCap = kDecoderSlice;
        if (resample) {
            const auto outR = static_cast<unsigned>(dp.rateHz + 0.5);
            d->rsI = std::make_unique<cascade::dsp::RationalResampler>(outR, inR);
            if (iqFeed) { d->rsQ = std::make_unique<cascade::dsp::RationalResampler>(outR, inR); }
            outCap = d->rsI->maxOut(kDecoderSlice) + 8;
            d->outI.assign(outCap, 0.0f);
            if (iqFeed) { d->outQ.assign(outCap, 0.0f); }
        }
        d->inI.assign(kDecoderSlice, 0.0f);
        if (iqFeed) {
            d->inQ.assign(kDecoderSlice, 0.0f);
            d->interleaved.assign(2 * outCap, 0.0f);
        }
        d->partial.reserve(kMaxLineBytes);

        if (dp.source == DecoderSource::Channel) {
            RunningChannel& rc = set.channels[d->chanIndex];
            if (!rc.wantIq) {
                rc.wantIq = true;
                rc.iq.assign(kMaxBlockAudio, std::complex<float>(0.0f, 0.0f));
            }
        }
        set.decoders.push_back(std::move(d));
    }
}

// EVERYTHING buildStripSet() READS, AND NOTHING ELSE, as one comparable string.
//
// The GUI republishes a patch when this changes, and only then. Before plugin
// decoders it republished on any edit - including every frame of a node being
// dragged - which merely rebuilt some filters. With decoders in the set, every
// republish destroys and re-creates every plugin instance, so a drag across the
// canvas would restart every decoder sixty times a second and lose whatever
// each was half-way through decoding. Position, size, zoom and pan are not in
// here because the DSP does not read them.
//
// The decoder's NAME is, because it tags every line the decoder produces; the
// API pointers are, because a rescan can reload a module at a new address
// under the same key, and a set still holding the old pointers would call
// into an unmapped image.
inline std::string dspSignature(const Plan& plan, const Graph& g, double deviceRateHz,
                                NodeId listening, double audioRateHz,
                                const std::vector<DecoderInfo>* catalogue,
                                const std::vector<PluginApis>* apis) {
    std::string s;
    char buf[160];
    std::snprintf(buf, sizeof(buf), "r%.17g l%u a%.17g|", deviceRateHz,
                  static_cast<unsigned>(listening), audioRateHz);
    s += buf;
    for (const ChannelPlan& c : plan.channels) {
        // The mode each channel is demodulated with, exactly as the builder
        // derives it: from the Demod node it feeds.
        int mode = -1;
        for (const Wire& w : g.wires()) {
            if (w.from != c.node) { continue; }
            const Node* dst = g.find(w.to);
            if (dst != nullptr && dst->kind == NodeKind::Demod) {
                mode = dst->mode;
                break;
            }
        }
        std::snprintf(buf, sizeof(buf), "c%u o%.17g d%u m%d|", static_cast<unsigned>(c.node),
                      c.offsetHz, c.decimation, mode);
        s += buf;
    }
    for (const Node& n : g.nodes()) {   // wire-a second pass: an IF filter's settings are part of what the set is built from
        if (n.kind == NodeKind::IfFilter) { s += "if" + std::to_string(n.id) + ":" + n.settings + "|"; }
    }
    for (const DecoderPlan& d : plan.decoders) {
        std::snprintf(buf, sizeof(buf), "d%u s%u ch%u i%.17g o%.17g f%.17g|",
                      static_cast<unsigned>(d.node), static_cast<unsigned>(d.source),
                      static_cast<unsigned>(d.channel), d.inRateHz, d.rateHz, d.centreHz);
        s += buf;
        if (catalogue != nullptr && d.plugin < catalogue->size()) {
            s += (*catalogue)[d.plugin].key;
            s += '|';
        }
        if (apis != nullptr && d.plugin < apis->size()) {
            std::snprintf(buf, sizeof(buf), "%p %p %p|",
                          static_cast<const void*>((*apis)[d.plugin].iq),
                          static_cast<const void*>((*apis)[d.plugin].audio),
                          static_cast<const void*>((*apis)[d.plugin].image));
            s += buf;
        }
        if (const Node* n = g.find(d.node); n != nullptr) {
            s += n->name;
            s += '|';
        }
    }
    return s;
}

// wire-a second pass: the IF filters wired between the radio and `channel` (a part with nothing switched on in it is left out: it would pass the samples untouched). `centreHz` is the radio's centre.
inline void attachIfFilters(RunningChannel& rc, const Graph& g, NodeId channel, double deviceRateHz, double centreHz) {
    std::vector<const Node*> chain;
    NodeId at = channel;
    for (std::size_t guard = 0; guard <= g.nodes().size(); ++guard) {
        NodeId feeder = kNoNode;
        for (const Wire& w : g.wires()) {
            if (w.to == at && w.toPort == 0) { feeder = w.from; break; }
        }
        const Node* n = feeder == kNoNode ? nullptr : g.find(feeder);
        if (n == nullptr || n->kind != NodeKind::IfFilter) { break; }
        chain.push_back(n);
        at = feeder;
    }
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        IfSettings s;
        std::string why;
        if (!parseIfSettings((*it)->settings, s, why) || (!s.band && s.notches.empty())) { continue; }
        auto f = std::make_unique<cascade::dsp::IfFilter>(deviceRateHz);
        applyIfSettings(*f, s, centreHz);
        rc.pre.push_back(std::move(f));
    }
}

inline std::shared_ptr<StripSet> buildStripSet(const Plan& plan, const Graph& g,
                                               double deviceRateHz, NodeId listening,
                                               double audioRateHz = 48000.0,
                                               const std::vector<DecoderInfo>* catalogue = nullptr,
                                               const std::vector<PluginApis>* apis = nullptr) {
    auto set = std::make_shared<StripSet>();
    set->listening = listening;
    set->channels.reserve(plan.channels.size());

    for (const ChannelPlan& cp : plan.channels) {
        RunningChannel rc;
        rc.node = cp.node;
        rc.strip.configure(cp.offsetHz, deviceRateHz, cp.decimation);
        if (const Node* cn = g.find(cp.node); cn != nullptr) { attachIfFilters(rc, g, cp.node, deviceRateHz, cn->freqHz - cp.offsetHz); }   // wire-a second pass

        // What this channel is demodulated as comes from the Demod node it
        // feeds, if it feeds one. A channel wired straight to a display has
        // no demodulator and no opinion, so it takes AM - an envelope is the
        // more useful of the two to look at.
        rc.mode = Demod::Am;
        for (const Wire& w : g.wires()) {
            if (w.from != cp.node) { continue; }
            const Node* dst = g.find(w.to);
            if (dst != nullptr && dst->kind == NodeKind::Demod) {
                // Mode indices are the host's (kModeNames), every one of them
                // (2026-10-26: DSB, USB, CW, LSB and RAW used to be built as
                // AM, so a USB node fed an SSB decoder an envelope). Anything
                // unrecognised stays AM - see demodForModeIndex.
                rc.mode = demodForModeIndex(dst->mode);
                // Its squelch, at the demodulator's own setting from the start;
                // later changes arrive live through Runner::setSquelchDb.
                if (rc.strip.outRateHz() > 0.0) {
                    rc.squelch = std::make_unique<cascade::dsp::Squelch>(rc.strip.outRateHz());
                    rc.squelchDb = dst->squelch ? dst->squelchDb : kSquelchOffDb;
                    rc.squelch->setThresholdDb(rc.squelchDb);
                    rc.gated.assign(kMaxBlockAudio, 0.0f);
                }
                break;
            }
        }

        rc.audio.assign(kMaxBlockAudio, 0.0f);
        set->channels.push_back(std::move(rc));
    }

    // Only the channel being listened to needs converting - the others are
    // measured and decoded, not played, and a resampler each would be work
    // nobody hears.
    for (const RunningChannel& rc : set->channels) {
        if (rc.node != listening) { continue; }
        const double inRate = rc.strip.outRateHz();
        if (inRate > 0.0 && audioRateHz > 0.0) {
            set->toAudio = std::make_unique<cascade::dsp::RationalResampler>(
                static_cast<unsigned>(audioRateHz + 0.5),
                static_cast<unsigned>(inRate + 0.5));
            set->resampled.assign(set->toAudio->maxOut(kMaxBlockAudio) + 8, 0.0f);
        }
        break;
    }

    if (catalogue != nullptr && apis != nullptr) {
        buildDecoders(*set, plan, g, *catalogue, *apis);
    }
    return set;
}

// A speaker's output, by sink node, as the GUI keeps them.
using DestTable = std::vector<std::pair<NodeId, std::shared_ptr<AudioDest>>>;

inline std::shared_ptr<AudioDest> destFor(const DestTable& dests, NodeId sink) {
    for (const auto& d : dests) {
        if (d.first == sink) { return d.second; }
    }
    return nullptr;
}

// ONE RADIO'S SET (0.99.17): its channels, its decoders, and a tap for every
// speaker on it that has an output. GUI THREAD ONLY. Nothing belonging to
// another radio is built, so each radio's reader thread runs only its own
// strips.
inline std::shared_ptr<StripSet> buildRadioSet(const Plan& plan, const Graph& g, NodeId radio,
                                               double deviceRateHz,
                                               const std::vector<DecoderInfo>* catalogue,
                                               const std::vector<PluginApis>* apis,
                                               const DestTable& dests) {
    Plan mine;
    for (const ChannelPlan& cp : plan.channels) {
        if (cp.radio == radio) { mine.channels.push_back(cp); }
    }
    for (const DecoderPlan& dp : plan.decoders) {
        if (dp.radio == radio) { mine.decoders.push_back(dp); }
    }
    std::shared_ptr<StripSet> set =
        buildStripSet(mine, g, deviceRateHz, kNoNode, kOutRateHz, catalogue, apis);
    for (const AudioSinkPlan& sp : plan.sinks) {
        if (sp.radio != radio) { continue; }
        std::shared_ptr<AudioDest> dest = destFor(dests, sp.sink);
        if (!dest) { continue; }
        for (std::size_t i = 0; i < set->channels.size(); ++i) {
            if (set->channels[i].node != sp.channel) { continue; }
            const double inRate = set->channels[i].strip.outRateHz();
            if (!(inRate > 0.0)) { break; }
            StripSet::AudioTap t;
            t.sink = sp.sink;
            t.chanIndex = i;
            // wire-a second pass: a mixer in front of the sink: the channels of this radio on its inputs that run at the same rate as the first
            if (sp.mixChannels.size() > 1) {
                for (std::size_t k = 0; k < sp.mixChannels.size(); ++k) {
                    for (std::size_t j = 0; j < set->channels.size(); ++j) {
                        if (set->channels[j].node == sp.mixChannels[k] && std::fabs(set->channels[j].strip.outRateHz() - inRate) < 1e-6) {
                            t.mixIdx.push_back(j);
                            t.mixGain.push_back(sp.mixGains[k]);
                        }
                    }
                }
                t.mixBuf.assign(kMaxBlockAudio, 0.0f);
            }
            t.rs = std::make_unique<cascade::dsp::RationalResampler>(
                static_cast<unsigned>(kOutRateHz + 0.5), static_cast<unsigned>(inRate + 0.5));
            t.out.assign(t.rs->maxOut(kMaxBlockAudio) + 8, 0.0f);
            t.dest = std::move(dest);
            set->taps.push_back(std::move(t));
            break;
        }
    }
    return set;
}

// What makes one radio's running set stale: everything dspSignature covers for
// its own channels and decoders, plus each of its speakers and the output
// object behind it (a changed output means a rebuilt tap).
inline std::string radioSignature(const Plan& plan, const Graph& g, NodeId radio,
                                  double deviceRateHz,
                                  const std::vector<DecoderInfo>* catalogue,
                                  const std::vector<PluginApis>* apis, const DestTable& dests) {
    Plan mine;
    for (const ChannelPlan& cp : plan.channels) {
        if (cp.radio == radio) { mine.channels.push_back(cp); }
    }
    for (const DecoderPlan& dp : plan.decoders) {
        if (dp.radio == radio) { mine.decoders.push_back(dp); }
    }
    std::string s = dspSignature(mine, g, deviceRateHz, kNoNode, kOutRateHz, catalogue, apis);
    char buf[96];
    for (const AudioSinkPlan& sp : plan.sinks) {
        if (sp.radio != radio) { continue; }
        std::snprintf(buf, sizeof(buf), "s%u c%u %p|", static_cast<unsigned>(sp.sink),
                      static_cast<unsigned>(sp.channel),
                      static_cast<const void*>(destFor(dests, sp.sink).get()));
        s += buf;
        for (std::size_t k = 0; k < sp.mixChannels.size(); ++k) {   // wire-a second pass: what the mixer sums, and how
            std::snprintf(buf, sizeof(buf), "m%u*%.9g|", static_cast<unsigned>(sp.mixChannels[k]), static_cast<double>(sp.mixGains[k]));
            s += buf;
        }
    }
    return s;
}

class Runner {
public:
    // GUI THREAD. Hands a complete set over. Returns immediately; the DSP
    // thread picks it up at the top of its next block.
    void publish(std::shared_ptr<StripSet> set) {
        // A set published and never adopted is released HERE, on this
        // thread, and after the lock - destroying it under the mutex would
        // hold the DSP thread out for however long its destructor takes.
        std::shared_ptr<StripSet> superseded;
        {
            std::lock_guard<std::mutex> lock(pendingMutex_);
            superseded = std::move(pending_);
            pending_ = std::move(set);
            stopPending_ = false;
            hasPending_.store(true, std::memory_order_release);
        }
    }

    // DSP THREAD. Takes any published set. Returns true when one was adopted,
    // which is what a test uses to prove the hand-off happened.
    //
    // THE ATOMIC IS CHECKED FIRST AND THE LOCK IS TAKEN ONLY WHEN THERE IS
    // SOMETHING TO TAKE. In the overwhelmingly common case - no rewire this
    // block - this is one relaxed load and no lock at all, so the audio thread
    // never waits on the GUI thread except in the instant a patch actually
    // changed, where the GUI thread holds the mutex for one pointer move.
    bool adopt() {
        const DspScope scope(*this);
        if (!scope.entered) { return false; }
        return adoptImpl();
    }

    // DSP THREAD. Runs every channel over the block. Adopts first, so a patch
    // published between blocks takes effect at a block boundary and never
    // halfway through one.
    void process(const std::complex<float>* in, std::size_t n) {
        const DspScope scope(*this);
        if (!scope.entered) { return; }   // a flush has the runner
        adoptImpl();
        processImpl(in, n);
    }

    // DSP THREAD. Fills `left` and `right` with `frames` of the patch's
    // audio and returns TRUE; returns FALSE when no patch is listening,
    // leaving both buffers untouched so the caller keeps its demodulated
    // audio.
    //
    // DELIBERATELY THE SAME SHAPE AS PluginRunner::pullPluginAudio, down to
    // the short-block rule: a patch that has not produced enough this block
    // is still the thing being listened to, so the shortfall is silence
    // rather than a handback to the demodulator. Handing back would make a
    // momentarily starved patch chatter between two sources, which is worse
    // than a gap and much harder to diagnose.
    //
    // During a flushNow() this answers FALSE - the patch is not playing for
    // those few blocks, so the receiver's own audio carries on.
    bool pullAudio(float* left, float* right, std::size_t frames) {
        const DspScope scope(*this);
        if (!scope.entered) { return false; }
        return pullAudioImpl(left, right, frames);
    }

    // DSP THREAD. The audio of the channel the patch is listening to, or
    // nothing when it is not running one. Test-facing: the pointer is only
    // good until the next process(), and nothing outside the tests reads it.
    const float* listeningAudio(std::size_t& count) const {
        count = 0;
        const DspScope scope(const_cast<Runner&>(*this));
        if (!scope.entered) { return nullptr; }
        return listeningAudioImpl(count);
    }

    // GUI THREAD, and SYNCHRONOUS. Stops the patch and destroys every set
    // the runner holds - running, pending and retired - before it returns.
    //
    // WHY THIS EXISTS BESIDE clear(). clear() is the everyday stop: it asks,
    // and the set dies at a later reap(). That is not good enough before the
    // plugin host unmaps its modules, because a set may own decoder handles
    // and a destroy() that runs after its DLL is gone is a crash in somebody
    // else's code with no useful stack. So this does it NOW.
    //
    // HOW, WITHOUT A LOCK ON THE AUDIO PATH. Every DSP entry point marks
    // itself inside (inDsp_) and then checks frozen_; this sets frozen_ and
    // then waits until inDsp_ is clear. Both sides use sequentially
    // consistent operations, so at least one of them sees the other: either
    // the DSP thread sees the freeze and leaves without touching anything,
    // or this sees the DSP thread inside and waits for it to finish its
    // block. The wait is one DSP block at most - process() never blocks on
    // anything this thread holds - and it happens only on a plugin rescan or
    // removal, which is a pause the user has asked for.
    void flushNow() {
        frozen_.store(true, std::memory_order_seq_cst);
        while (inDsp_.load(std::memory_order_seq_cst)) { std::this_thread::yield(); }

        // The DSP thread is out and stays out until frozen_ clears, so this
        // thread may touch what it owns.
        std::shared_ptr<StripSet> running = std::move(active_);
        std::shared_ptr<StripSet> pending;
        std::vector<std::shared_ptr<StripSet>> dead;
        dead.reserve(kRetiredReserve);
        {
            std::lock_guard<std::mutex> lock(pendingMutex_);
            pending = std::move(pending_);
            stopPending_ = false;
            hasPending_.store(false, std::memory_order_release);
            dead.swap(retired_);
        }
        resetRing();
        forgetSquelchReports();
        // The seq_cst store is what hands everything written above back to
        // the DSP thread: its next entry loads frozen_ and sees false only
        // after this, so it sees an empty runner.
        frozen_.store(false, std::memory_order_seq_cst);

        // Destroyed here, on this thread, with nothing held.
        running.reset();
        pending.reset();
        dead.clear();
    }

    // --- the squelch, live (0.99.18) ------------------------------------------
    // GUI THREAD. A channel's squelch threshold (kSquelchOffDb for off), taken
    // by the DSP thread from its next block. A slider drag therefore moves the
    // gate without rebuilding the set - a rebuild restarts every decoder on it.
    // Up to kSquelchSlots channels; one beyond that keeps its built threshold.
    void setSquelchDb(NodeId channel, float db) {
        for (SqCtl& c : sqCtl_) {
            if (c.node.load(std::memory_order_relaxed) == channel) {
                c.db.store(db, std::memory_order_relaxed);
                return;
            }
        }
        for (SqCtl& c : sqCtl_) {
            if (c.node.load(std::memory_order_relaxed) == kNoNode) {
                c.db.store(db, std::memory_order_relaxed);
                c.node.store(channel, std::memory_order_release);
                return;
            }
        }
    }

    // ANY THREAD. A channel's squelch as of its latest block: the level it is
    // judging and whether it is open. False when the channel has not run one.
    bool squelchState(NodeId channel, float& levelDb, bool& open) const {
        for (const SqRead& r : sqRead_) {
            if (r.node.load(std::memory_order_acquire) != channel) { continue; }
            levelDb = r.db.load(std::memory_order_relaxed);
            open = r.open.load(std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    static constexpr std::size_t kSquelchSlots = 64;

    // ANY THREAD. How many blocks a set has run, ever: a count that stops
    // moving is a runner with nothing to run (flushed, stopped, or starved),
    // whatever its last squelch reports said.
    std::uint64_t blocksRun() const { return blocksRun_.load(std::memory_order_relaxed); }

private:
    struct SqCtl {
        std::atomic<NodeId> node{kNoNode};
        std::atomic<float> db{kSquelchOffDb};
    };
    struct SqRead {
        std::atomic<NodeId> node{kNoNode};
        std::atomic<float> db{-200.0f};
        std::atomic<bool> open{false};
    };
    std::array<SqCtl, kSquelchSlots> sqCtl_{};
    std::array<SqRead, kSquelchSlots> sqRead_{};

    // SQUELCH REPORTS DIE WITH THEIR SET. Before 2026-10 a flushed or replaced
    // set left its last reports in place, and squelchState() kept answering
    // for a set that no longer ran - a channel open at the flush stayed open
    // for good (the Airband monitor's review). Called by the DSP thread when
    // it adopts or stops, and by flushNow() while the DSP thread is frozen
    // out; the slots are atomics, so a GUI read never sees a torn one.
    void forgetSquelchReports() {
        for (SqRead& r : sqRead_) { r.node.store(kNoNode, std::memory_order_release); }
    }

    std::atomic<std::uint64_t> blocksRun_{0};

    // DSP THREAD: the threshold the GUI set for `channel`, or `current` when it
    // has set none.
    float squelchFor(NodeId channel, float current) const {
        for (const SqCtl& c : sqCtl_) {
            if (c.node.load(std::memory_order_acquire) == channel) {
                return c.db.load(std::memory_order_relaxed);
            }
        }
        return current;
    }

    // Marks the calling DSP thread inside the runner for the length of one
    // call, unless a flush has frozen it. See flushNow().
    struct DspScope {
        Runner& r;
        bool entered = false;
        explicit DspScope(Runner& runner) : r(runner) {
            r.inDsp_.store(true, std::memory_order_seq_cst);
            entered = !r.frozen_.load(std::memory_order_seq_cst);
            if (!entered) { r.inDsp_.store(false, std::memory_order_seq_cst); }
        }
        ~DspScope() {
            if (entered) { r.inDsp_.store(false, std::memory_order_seq_cst); }
        }
        DspScope(const DspScope&) = delete;
        DspScope& operator=(const DspScope&) = delete;
    };

    std::atomic<bool> frozen_{false};
    std::atomic<bool> inDsp_{false};

    bool adoptImpl() {
        if (!hasPending_.load(std::memory_order_acquire)) { return false; }
        std::shared_ptr<StripSet> taken;
        bool stop = false;
        {
            std::lock_guard<std::mutex> lock(pendingMutex_);
            locks_.fetch_add(1, std::memory_order_relaxed);
            taken = std::move(pending_);
            pending_.reset();
            stop = stopPending_;
            stopPending_ = false;
            // CLEARED HERE, unconditionally, including when the pointer
            // turns out to be empty. Leaving it set is externally
            // invisible - adopt() still answers false - and makes the DSP
            // thread take this mutex on every block from then on, which
            // is the one thing this file exists to avoid. A mutant that
            // removed this survived until lockCount() was asserted.
            hasPending_.store(false, std::memory_order_release);

            // THE OLD SET GOES BACK TO THE GUI THREAD, not to the
            // destructor. Retired under the lock this block already holds,
            // so reap() never races the push. The vector is reserved at
            // construction and emptied every GUI frame, so this does not
            // allocate on the audio thread in practice; if the GUI thread
            // ever stalls long enough to fill it, growing it here is still
            // the right trade - the alternative is destroying a plugin
            // handle on the wrong thread.
            if ((taken || stop) && active_) { retired_.push_back(std::move(active_)); }
        }
        if (!taken) {
            if (stop) {
                resetRing();
                forgetSquelchReports();
            }
            return false;
        }
        active_ = std::move(taken);
        // The old set's squelch reports go with it: until the new set has run
        // a block, "what is channel X doing" has no answer (2026-10, review).
        forgetSquelchReports();
        // THE RING GOES WITH THE OLD SET. Its contents are at the previous
        // channel's rate and from the previous channel's frequency; playing
        // them after a rewire is playing the patch the user just replaced.
        resetRing();
        generation_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // The body of process(), run inside a DspScope after adoptImpl().
    void processImpl(const std::complex<float>* in, std::size_t n) {
        if (!active_ || in == nullptr) { return; }
        blocksRun_.fetch_add(1, std::memory_order_relaxed);
        for (std::size_t ci = 0; ci < active_->channels.size(); ++ci) {
            RunningChannel& rc = active_->channels[ci];
            rc.produced = 0;
            scratch_.clear();
            iqScratch_.clear();
            // The squelch judges the channel's own I/Q, so it is asked for
            // whenever there is a squelch, not only for an I/Q decoder.
            const std::complex<float>* stripIn = in;
            if (!rc.pre.empty()) {   // wire-a second pass: the IF filters between the radio and this channel, on a copy of the block
                if (rc.preIq.size() < n) { rc.preIq.resize(n); }
                std::copy(in, in + n, rc.preIq.begin());
                for (const std::unique_ptr<cascade::dsp::IfFilter>& f : rc.pre) { f->process(rc.preIq.data(), n); }
                stripIn = rc.preIq.data();
            }
            rc.strip.process(stripIn, n, rc.mode, scratch_,
                             (rc.wantIq || rc.squelch) ? &iqScratch_ : nullptr);
            const std::size_t take = (scratch_.size() < rc.audio.size()) ? scratch_.size()
                                                                         : rc.audio.size();
            for (std::size_t i = 0; i < take; ++i) { rc.audio[i] = scratch_[i]; }
            rc.produced = take;
            if (rc.wantIq) {
                // Same count as the audio by construction (one I/Q sample per
                // demodulated one), and capped by the same preallocation.
                for (std::size_t i = 0; i < take && i < iqScratch_.size(); ++i) {
                    rc.iq[i] = iqScratch_[i];
                }
            }

            // THE SQUELCH: this block's audio, gated, into `gated` - at the
            // threshold the GUI last set for this channel.
            if (rc.squelch && take > 0 && iqScratch_.size() >= take) {
                const float want = squelchFor(rc.node, rc.squelchDb);
                if (want != rc.squelchDb) {
                    rc.squelchDb = want;
                    rc.squelch->setThresholdDb(want);
                }
                for (std::size_t i = 0; i < take; ++i) { rc.gated[i] = rc.audio[i]; }
                if (rc.gate) {   // wire-a second pass: the channel's own gate (airband per-channel settings)
                    rc.gate->process(iqScratch_.data(), rc.gated.data(), take);
                    if (ci < kSquelchSlots) {
                        SqRead& r = sqRead_[ci];
                        r.db.store(rc.gate->levelDb(), std::memory_order_relaxed);
                        r.open.store(rc.gate->isOpen(), std::memory_order_relaxed);
                        r.node.store(rc.node, std::memory_order_release);
                    }
                } else {
                rc.squelch->process(iqScratch_.data(), take, rc.gated.data());
                if (ci < kSquelchSlots) {
                    SqRead& r = sqRead_[ci];
                    r.db.store(rc.squelch->levelDb(), std::memory_order_relaxed);
                    r.open.store(rc.squelch->isOpen(), std::memory_order_relaxed);
                    r.node.store(rc.node, std::memory_order_release);
                }
                }
            }
            const float* heard = rc.squelch ? rc.gated.data() : rc.audio.data();

            // The listening channel also goes to the sink's rate and into
            // the ring the audio stage draws from.
            if (!active_->mixAll && rc.node == active_->listening && active_->toAudio && take > 0) {
                const std::size_t got = active_->toAudio->process(
                    heard, take, active_->resampled.data(),
                    active_->resampled.size());
                pushRing(active_->resampled.data(), got);
            }
        }

        // THE MIX (airband monitor): every channel's squelched audio summed
        // at the strips' common rate, then resampled once into the ring.
        if (active_->mixAll && active_->toAudio && !active_->mix.empty()) {
            std::size_t m = 0;
            for (const RunningChannel& rc : active_->channels) { m = std::max(m, rc.produced); }
            m = std::min(m, active_->mix.size());
            std::fill(active_->mix.begin(), active_->mix.begin() + static_cast<std::ptrdiff_t>(m),
                      0.0f);
            for (const RunningChannel& rc : active_->channels) {
                const float* heard = rc.squelch ? rc.gated.data() : rc.audio.data();
                const std::size_t k = std::min(rc.produced, m);
                const float g = active_->mixGain * rc.mixLevel;
                for (std::size_t i = 0; i < k; ++i) { active_->mix[i] += g * heard[i]; }
            }
            if (m > 0) {
                const std::size_t got = active_->toAudio->process(
                    active_->mix.data(), m, active_->resampled.data(), active_->resampled.size());
                pushRing(active_->resampled.data(), got);
            }
        }

        // EVERY SPEAKER'S OUTPUT, from this block of its channel.
        for (StripSet::AudioTap& t : active_->taps) {
            if (!t.mixIdx.empty() && t.rs && t.dest) {   // wire-a second pass: the sum of the mixer's inputs
                std::size_t m = 0;
                for (const std::size_t ci : t.mixIdx) { m = std::max(m, active_->channels[ci].produced); }
                m = std::min(m, t.mixBuf.size());
                if (m == 0) { continue; }
                std::fill(t.mixBuf.begin(), t.mixBuf.begin() + static_cast<std::ptrdiff_t>(m), 0.0f);
                for (std::size_t k = 0; k < t.mixIdx.size(); ++k) {
                    const RunningChannel& mc = active_->channels[t.mixIdx[k]];
                    const float* heard = mc.squelch ? mc.gated.data() : mc.audio.data();
                    const std::size_t cnt = std::min(mc.produced, m);
                    const float g = t.mixGain[k];
                    if (g == 0.0f) { continue; }
                    for (std::size_t i = 0; i < cnt; ++i) { t.mixBuf[i] += g * heard[i]; }
                }
                const std::size_t got = t.rs->process(t.mixBuf.data(), m, t.out.data(), t.out.size());
                if (got > 0) { t.dest->write(t.out.data(), got); }
                continue;
            }
            const RunningChannel& rc = active_->channels[t.chanIndex];
            if (rc.produced == 0 || !t.rs || !t.dest) { continue; }
            // What the speaker hears is the SQUELCHED audio.
            const float* heard = rc.squelch ? rc.gated.data() : rc.audio.data();
            const std::size_t got =
                t.rs->process(heard, rc.produced, t.out.data(), t.out.size());
            if (got > 0) { t.dest->write(t.out.data(), got); }
        }

        // THE DECODERS, after every channel has produced its block, so a
        // decoder always reads its channel's samples from THIS block.
        for (const std::unique_ptr<RunningDecoder>& up : active_->decoders) {
            RunningDecoder& d = *up;
            if (d.failed) { continue; }
            switch (d.source) {
                case DecoderSource::Radio:
                    feedIq(d, in, n);
                    break;
                case DecoderSource::Channel: {
                    const RunningChannel& rc = active_->channels[d.chanIndex];
                    feedIq(d, rc.iq.data(), rc.produced);
                    break;
                }
                case DecoderSource::Audio: {
                    const RunningChannel& rc = active_->channels[d.chanIndex];
                    feedAudio(d, rc.audio.data(), rc.produced);
                    break;
                }
            }
            pollText(d);
            if (d.imageApi != nullptr && !d.failed) { pollImage(d); }
        }
    }

    // THE NEWEST PICTURE, polled at most every kImagePollSeconds of input.
    // poll_image hands a BORROW of the plugin's pixels; they are copied into
    // a HostImage and released before this returns, so no borrow is ever
    // outstanding when the set - and with it destroy() - goes. The copy is an
    // allocation on the audio thread, which is why it is throttled: a picture
    // decoder builds a line or two a second, and a few copies a second of a
    // weather-satellite frame is noise beside the demodulation.
    static constexpr double kImagePollSeconds = 0.25;
    void pollImage(RunningDecoder& d) {
        const auto every = static_cast<std::uint64_t>(d.rateHz * kImagePollSeconds);
        if (d.lastImagePoll != 0 && d.framesFed - d.lastImagePoll < every) { return; }
        d.lastImagePoll = d.framesFed == 0 ? 1 : d.framesFed;
        CascadeImage img{};
        img.structSize = sizeof(CascadeImage);
        const std::int32_t r = cascade::core::calls::pollImage(d.slot, d.imageApi, d.handle, &img);
        if (r < 0) {
            d.failed = true;
            return;
        }
        if (r != 1) { return; }
        // Checked the way the plugin runner checks it: a corrupt size must not
        // make the host read or allocate absurd amounts.
        const std::uint32_t bpp = img.format == CASCADE_IMAGE_RGB24 ? 3u
                                  : img.format == CASCADE_IMAGE_GRAY8 ? 1u
                                                                     : 0u;
        const bool sane = bpp != 0u && img.pixels != nullptr && img.width >= 1u &&
                          img.height >= 1u && img.width <= CASCADE_IMAGE_MAX_DIM &&
                          img.height <= CASCADE_IMAGE_MAX_DIM &&
                          img.stride >= img.width * bpp;
        // (THE READ OF THE PLUGIN'S PIXELS IS GUARDED - plugin containment P2, fault::copyRowsFromPlugin: a pointer that is wild, or readable
        // for less than the numbers say, is the plugin's fault. A plugin switched off by it is not polled again.)
        if (!sane) { cascade::core::fault::noteMisuse(d.slot, cascade::core::fault::Misuse::BadReturn); }
        cascade::core::HostImage h;
        bool copied = false;
        if (sane) {
            h.plugin = d.name;
            h.width = img.width;
            h.height = img.height;
            h.format = img.format;
            h.complete = img.complete != 0;
            h.sequence = img.sequence;
            h.revision = ++d.imageRevision;
            const std::size_t row = static_cast<std::size_t>(img.width) * bpp;
            h.pixels.resize(row * img.height);
            copied = cascade::core::fault::copyRowsFromPlugin(d.slot, cascade::core::fault::Entry::PollImage, h.pixels.data(), row,
                                                              img.pixels, img.stride, img.height);
            if (!copied) { d.failed = true; }
        }
        if (copied) {
            std::lock_guard<std::mutex> lock(imagesMutex_);
            // The newest per node only: a GUI that is not looking loses
            // superseded frames, never grows a queue of them.
            bool replaced = false;
            for (auto& slot : images_) {
                if (slot.first == d.node) {
                    slot.second = std::move(h);
                    replaced = true;
                    break;
                }
            }
            if (!replaced) { images_.emplace_back(d.node, std::move(h)); }
        }
        // Released whether or not it was sane: every successful poll_image
        // gets exactly one release_image, before destroy().
        cascade::core::calls::releaseImage(d.slot, d.imageApi, d.handle, &img);
    }

    // The one place each kind of table is called, so a picture decoder - which
    // takes either input through one process() - is fed by the same code.
    static void processIq(RunningDecoder& d, const float* interleaved, std::size_t frames) {
        if (cascade::core::fault::isQuarantined(d.slot)) { return; }
        if (d.iqApi != nullptr) {
            d.iqApi->process(d.handle, interleaved, frames);
        } else if (d.imageApi != nullptr) {
            d.imageApi->process(d.handle, interleaved, frames);
        }
    }
    static void processAudio(RunningDecoder& d, const float* samples, std::size_t frames) {
        if (cascade::core::fault::isQuarantined(d.slot)) { return; }
        if (d.audioApi != nullptr) {
            d.audioApi->process(d.handle, samples, frames);
        } else if (d.imageApi != nullptr) {
            d.imageApi->process(d.handle, samples, frames);
        }
    }

    // Hands `count` complex samples to an I/Q decoder, through its resampler
    // when it has one, a fixed-size slice at a time.
    static void feedIq(RunningDecoder& d, const std::complex<float>* x, std::size_t count) {
        for (std::size_t off = 0; off < count; off += kDecoderSlice) {
            const std::size_t m = (count - off < kDecoderSlice) ? (count - off) : kDecoderSlice;
            if (!d.rsI) {
                // std::complex<float> is layout-compatible with float[2], and
                // that is the ABI's I,Q,I,Q rule - a view, not a copy.
                processIq(d, reinterpret_cast<const float*>(x + off), m);
                d.framesFed += m;
                continue;
            }
            for (std::size_t i = 0; i < m; ++i) {
                d.inI[i] = x[off + i].real();
                d.inQ[i] = x[off + i].imag();
            }
            const std::size_t ki = d.rsI->process(d.inI.data(), m, d.outI.data(), d.outI.size());
            const std::size_t kq = d.rsQ->process(d.inQ.data(), m, d.outQ.data(), d.outQ.size());
            // Identical filters on identical input counts produce identical
            // output counts; the min is a guard, not an expectation.
            const std::size_t k = (ki < kq) ? ki : kq;
            for (std::size_t i = 0; i < k; ++i) {
                d.interleaved[2 * i] = d.outI[i];
                d.interleaved[2 * i + 1] = d.outQ[i];
            }
            if (k > 0) {
                processIq(d, d.interleaved.data(), k);
                d.framesFed += k;
            }
        }
    }

    static void feedAudio(RunningDecoder& d, const float* x, std::size_t count) {
        for (std::size_t off = 0; off < count; off += kDecoderSlice) {
            const std::size_t m = (count - off < kDecoderSlice) ? (count - off) : kDecoderSlice;
            if (!d.rsI) {
                processAudio(d, x + off, m);
                d.framesFed += m;
                continue;
            }
            const std::size_t k = d.rsI->process(x + off, m, d.outI.data(), d.outI.size());
            if (k > 0) {
                processAudio(d, d.outI.data(), k);
                d.framesFed += k;
            }
        }
    }

    // Reads whatever text the decoder has, splits it into lines, and queues
    // complete ones for the GUI. Bounded: a handful of polls per block, and a
    // line never longer than kMaxLineBytes, so a misbehaving plugin cannot
    // hold the audio thread or grow memory without limit.
    void pollText(RunningDecoder& d) {
        char buf[1024];
        for (int tries = 0; tries < 8; ++tries) {
            const std::int32_t r =
                (d.iqApi != nullptr)      ? cascade::core::calls::pollText(d.slot, d.iqApi, d.handle, buf, sizeof(buf))
                : (d.audioApi != nullptr) ? cascade::core::calls::pollText(d.slot, d.audioApi, d.handle, buf, sizeof(buf))
                                          : cascade::core::calls::pollText(d.slot, d.imageApi, d.handle, buf, sizeof(buf));
            if (r < 0) {
                // "Failed permanently": fed and polled no further. The handle
                // is KEPT until the set dies, so destroy() still runs exactly
                // once, after the last call of anything else on it.
                d.failed = true;
                return;
            }
            if (r == 0) { return; }
            // Never trust a length past what was offered.
            const std::size_t len = (static_cast<std::size_t>(r) < sizeof(buf))
                                        ? static_cast<std::size_t>(r)
                                        : sizeof(buf);
            for (std::size_t i = 0; i < len; ++i) {
                const char c = buf[i];
                if (c == '\n') {
                    if (!d.partial.empty()) { emitLine(d); }
                    d.partial.clear();
                } else if (c != '\r' && d.partial.size() < kMaxLineBytes) {
                    d.partial.push_back(c);
                }
            }
        }
    }

    // THE ONE LOCK THIS FILE TAKES ON THE AUDIO THREAD OUTSIDE A HAND-OFF, and
    // only when a decoder has finished a line - never per block. The GUI side
    // holds it for a vector swap and nothing else, so the audio thread cannot
    // be made to wait behind allocation or I/O. The queue is bounded; a GUI
    // that stops draining loses the NEWEST lines and counts them, rather than
    // the audio thread growing it forever.
    void emitLine(const RunningDecoder& d) {
        std::lock_guard<std::mutex> lock(textMutex_);
        if (lines_.size() >= kMaxPendingLines) {
            ++droppedLines_;
            return;
        }
        lines_.push_back(PatchLine{d.node, d.name, d.partial, d.privateData});
    }

public:
    // GUI THREAD. Every line the patch's decoders have finished since the last
    // call, oldest first.
    std::vector<PatchLine> drainText() {
        std::vector<PatchLine> out;
        std::lock_guard<std::mutex> lock(textMutex_);
        out.swap(lines_);
        return out;
    }

    // GUI THREAD. The newest picture from each picture decoder since the last
    // call.
    std::vector<std::pair<NodeId, cascade::core::HostImage>> drainImages() {
        std::vector<std::pair<NodeId, cascade::core::HostImage>> out;
        std::lock_guard<std::mutex> lock(imagesMutex_);
        out.swap(images_);
        return out;
    }

    // Lines lost because nobody drained them in time.
    std::uint64_t droppedLines() const {
        std::lock_guard<std::mutex> lock(textMutex_);
        return droppedLines_;
    }

    static constexpr std::size_t kMaxPendingLines = 1000;

private:
    // The body of pullAudio(); see there for the contract.
    bool pullAudioImpl(float* left, float* right, std::size_t frames) {
        if (!active_ || (active_->listening == kNoNode && !active_->mixAll) || !active_->toAudio) {
            return false;
        }
        if (left == nullptr || right == nullptr) { return false; }
        for (std::size_t i = 0; i < frames; ++i) {
            float v = 0.0f;
            if (ringCount_ > 0) {
                v = ring_[ringRead_];
                ringRead_ = (ringRead_ + 1 == ring_.size()) ? 0 : ringRead_ + 1;
                --ringCount_;
            } else {
                ++starved_;
            }
            left[i] = v;
            right[i] = v;   // mono, on both
        }
        return true;
    }

public:
    // Frames of silence handed out because the patch had nothing ready.
    // The honest health number for this path, and the one a dropout shows
    // up in - a patch that is never ready is a patch producing nothing.
    std::uint64_t starvedFrames() const { return starved_; }

    std::size_t bufferedFrames() const { return ringCount_; }

private:
    // The body of listeningAudio().
    const float* listeningAudioImpl(std::size_t& count) const {
        count = 0;
        // The kNoNode test is an early-out, not a guard: the loop below
        // compares every channel against listening, and no real node id is
        // kNoNode, so removing this changes no answer - only the length of
        // the scan. A break-it run correctly reports it as equivalent.
        if (!active_ || active_->listening == kNoNode) { return nullptr; }
        for (const RunningChannel& rc : active_->channels) {
            if (rc.node == active_->listening) {
                count = rc.produced;
                return rc.audio.data();
            }
        }
        return nullptr;
    }

public:
    // How many sets have been adopted. Test-facing, and cheap enough to leave
    // in: it is the only way to tell "the swap happened" from "the swap was
    // published and quietly dropped".
    std::uint64_t generation() const { return generation_.load(std::memory_order_relaxed); }

    // How many times the DSP thread has taken the publish mutex. The
    // promise is that this moves only when a patch actually changed, so a
    // test can assert the audio thread is not queueing behind the GUI
    // thread on every block.
    std::uint64_t lockCount() const { return locks_.load(std::memory_order_relaxed); }

    std::size_t channelCount() const { return active_ ? active_->channels.size() : 0; }

    bool running() const { return static_cast<bool>(active_); }

    // GUI THREAD. Asks the DSP thread to stop running the patch at its next
    // block, and drops anything published but not yet adopted.
    //
    // A REQUEST, NOT AN ACT: see the note at the top of this file. The set
    // that is running is the DSP thread's until the DSP thread lets it go, and
    // it comes back through reap(). A receiver that is stopped runs no blocks,
    // so the request waits until it starts again - harmless, because a stopped
    // receiver feeds the set nothing in the meantime.
    void clear() {
        std::shared_ptr<StripSet> dropped;
        {
            std::lock_guard<std::mutex> lock(pendingMutex_);
            dropped = std::move(pending_);
            stopPending_ = true;
            hasPending_.store(true, std::memory_order_release);
        }
    }

    // GUI THREAD, every frame, whether or not the patch page is open - the
    // set a closing page stops is retired AFTER the page has gone. Destroys
    // every set the DSP thread has stopped running.
    void reap() {
        std::vector<std::shared_ptr<StripSet>> dead;
        dead.reserve(kRetiredReserve);
        {
            std::lock_guard<std::mutex> lock(pendingMutex_);
            // Swapped, so retired_ comes away with the fresh reservation
            // and the DSP thread's next push does not allocate.
            dead.swap(retired_);
        }
        // `dead` is destroyed here, on this thread, outside the lock.
    }

private:
    static constexpr std::size_t kRetiredReserve = 32;

    void resetRing() {
        ringRead_ = 0;
        ringWrite_ = 0;
        ringCount_ = 0;
    }

    // Written by the GUI thread under the mutex, read by the DSP thread.
    std::mutex pendingMutex_;
    std::shared_ptr<StripSet> pending_;
    bool stopPending_ = false;
    std::atomic<bool> hasPending_{false};
    // Sets the DSP thread has stopped running, waiting for reap(). Pushed by
    // the DSP thread and swapped out by the GUI thread, both under the mutex.
    std::vector<std::shared_ptr<StripSet>> retired_ = [] {
        std::vector<std::shared_ptr<StripSet>> v;
        v.reserve(kRetiredReserve);
        return v;
    }();

    // DSP THREAD ONLY after adoption. No other thread may touch this.
    std::shared_ptr<StripSet> active_;
    std::vector<float> scratch_;
    std::vector<std::complex<float>> iqScratch_;

    // Decoded lines on their way to the GUI; see emitLine().
    mutable std::mutex textMutex_;
    std::vector<PatchLine> lines_;
    std::uint64_t droppedLines_ = 0;
    std::mutex imagesMutex_;
    std::vector<std::pair<NodeId, cascade::core::HostImage>> images_;

    // A second of audio at 48 kHz, allocated once. DSP thread only: it is
    // written by process() and read by pullAudio(), which the pipeline
    // calls from the same thread.
    //
    // OLDEST DROPPED WHEN IT OVERFLOWS, not newest. A full ring means the
    // sink is behind, and the samples worth keeping are the ones about to
    // be played, not the ones that went stale a second ago.
    std::vector<float> ring_ = std::vector<float>(48000, 0.0f);
    std::size_t ringRead_ = 0;
    std::size_t ringWrite_ = 0;
    std::size_t ringCount_ = 0;
    std::uint64_t starved_ = 0;

    void pushRing(const float* p, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) {
            ring_[ringWrite_] = p[i];
            ringWrite_ = (ringWrite_ + 1 == ring_.size()) ? 0 : ringWrite_ + 1;
            if (ringCount_ < ring_.size()) {
                ++ringCount_;
            } else {
                // Full: the write just overwrote the oldest unread sample,
                // so the read cursor has to move with it.
                ringRead_ = ringWrite_;
            }
        }
    }

    std::atomic<std::uint64_t> generation_{0};
    std::atomic<std::uint64_t> locks_{0};
};

}  // namespace cascade::core::patch

#endif  // CASCADE_CORE_PATCH_RUNNER_HPP
