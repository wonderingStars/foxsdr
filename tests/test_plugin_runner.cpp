// PluginRunner: the class that actually drives decoder plugins with audio.
//
// No DLL is loaded here. LoadedPlugin carries plain pointers to API tables, so
// a fake decoder is a static table plus a counter - which lets every case below
// assert on what the runner DID to the decoder (how many samples, how many
// instances, in what order it destroyed them) rather than on side effects
// observed through a real plugin.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/plugin_api.hpp"
#include "core/plugin_marker.hpp"
#include "core/plugin_runner.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::DecodedLine;
using cascade::core::DecoderIdleReason;
using cascade::core::DecoderStatus;
using cascade::core::LoadedPlugin;
using cascade::core::PluginRunner;

// --- A fake decoder whose behaviour each test can steer -------------------

struct FakeState {
    int created = 0;
    int destroyed = 0;
    uint32_t lastRate = 0;
    std::size_t samples = 0;
    std::string queued;    // handed out by poll_text, a chunk at a time
    std::size_t chunk = 0; // 0 = all at once
    bool failCreate = false;
    bool failPoll = false; // poll_text returns < 0: failed for good
    // Every poll_text call, whatever it returned. Counted because the ABI's
    // answer to a permanent failure is that the host STOPS ASKING, and a count
    // that stops moving is the only way to see that from outside the plugin.
    int polls = 0;
};

FakeState g_fake;

void* fakeCreate(uint32_t rateHz) {
    if (g_fake.failCreate) { return nullptr; }
    ++g_fake.created;
    g_fake.lastRate = rateHz;
    return &g_fake;  // any non-null handle
}

void fakeProcess(void*, const float*, size_t count) { g_fake.samples += count; }

int32_t fakePoll(void*, char* buf, size_t cap) {
    ++g_fake.polls;
    if (g_fake.failPoll) { return -1; }
    if (g_fake.queued.empty()) { return 0; }
    std::size_t n = g_fake.queued.size();
    if (g_fake.chunk != 0 && g_fake.chunk < n) { n = g_fake.chunk; }
    if (n > cap) { n = cap; }
    std::memcpy(buf, g_fake.queued.data(), n);
    g_fake.queued.erase(0, n);
    return static_cast<int32_t>(n);
}

void fakeDestroy(void*) { ++g_fake.destroyed; }

CascadeDecoderApi makeApi(uint32_t rateHz) {
    CascadeDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeDecoderApi));
    a.requiredRateHz = rateHz;
    a.create = &fakeCreate;
    a.process = &fakeProcess;
    a.poll_text = &fakePoll;
    a.destroy = &fakeDestroy;
    return a;
}

LoadedPlugin makePlugin(const char* name, const CascadeDecoderApi* api) {
    LoadedPlugin p;
    p.loaded = true;
    p.name = name;
    p.version = "1.0.0";
    p.decoder = api;
    return p;
}

void resetFake() { g_fake = FakeState{}; }

// The raw device band the I/Q cases are fed, and where the receiver is tuned.
// Chosen to look like a real ADS-B setup so a rate mismatch below reads as the
// mistake it would be in the product.
constexpr double kIqRate = 2400000.0;
constexpr double kCentre = 1090000000.0;

// --- A fake I/Q decoder, same trick as the audio one ----------------------

struct FakeIq {
    int created = 0;
    int destroyed = 0;
    double lastRate = 0.0;
    double lastCentre = 0.0;
    int retunes = 0;
    std::size_t frames = 0;
    std::string queued;
    bool failCreate = false;
    bool failPoll = false;  // poll_text returns < 0: failed for good
    int polls = 0;
};

FakeIq g_iq;

void* iqCreate(double rateHz, double centreHz) {
    if (g_iq.failCreate) { return nullptr; }
    ++g_iq.created;
    g_iq.lastRate = rateHz;
    g_iq.lastCentre = centreHz;
    return &g_iq;
}

void iqProcess(void*, const float*, size_t frames) { g_iq.frames += frames; }
void iqRetune(void*, double centreHz) { ++g_iq.retunes; g_iq.lastCentre = centreHz; }

int32_t iqPoll(void*, char* buf, size_t cap) {
    ++g_iq.polls;
    if (g_iq.failPoll) { return -1; }
    if (g_iq.queued.empty()) { return 0; }
    std::size_t n = g_iq.queued.size();
    if (n > cap) { n = cap; }
    std::memcpy(buf, g_iq.queued.data(), n);
    g_iq.queued.erase(0, n);
    return static_cast<int32_t>(n);
}

void iqDestroy(void*) { ++g_iq.destroyed; }

CascadeIqDecoderApi makeIqApi(double rateHz, bool withRetune) {
    CascadeIqDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeIqDecoderApi));
    a.requiredRateHz = rateHz;
    a.preferredRateHz = 0.0;
    a.create = &iqCreate;
    a.process = &iqProcess;
    a.retune = withRetune ? &iqRetune : nullptr;
    a.poll_text = &iqPoll;
    a.destroy = &iqDestroy;
    return a;
}

LoadedPlugin makeIqPlugin(const char* name, const CascadeIqDecoderApi* api) {
    LoadedPlugin p;
    p.loaded = true;
    p.name = name;
    p.version = "1.0.0";
    p.iqDecoder = api;
    return p;
}

void resetIq() { g_iq = FakeIq{}; }

// --- A fake IMAGE decoder -------------------------------------------------
//
// The one that matters most here: until this was wired, an image decoder was
// created and polled but never handed a sample, so `frames` below could only
// ever be 0 in the product.

struct FakeImg {
    int created = 0;
    int destroyed = 0;
    double lastRate = 0.0;
    double lastCentre = -1.0;   // -1 = never called, to tell it from a real 0
    int retunes = 0;
    std::size_t frames = 0;
    int polls = 0;
    int releases = 0;
    bool failCreate = false;
    // What poll_image hands out. offer = 0 -> "nothing pending"; offer < 0 ->
    // the ABI's "the decoder has failed permanently", which is a THIRD answer
    // and not a quiet one - this fake modelled only 0 and 1 while the runner
    // read the negative as silence, so neither could see the other's mistake.
    int offer = 0;
    uint32_t w = 0, h = 0, fmt = CASCADE_IMAGE_GRAY8, stride = 0;
    uint64_t seq = 0;
    std::vector<uint8_t> pixels;
    std::string queued;  // status text
};

FakeImg g_img;

void* imgCreate(double rateHz, double centreHz) {
    if (g_img.failCreate) { return nullptr; }
    ++g_img.created;
    g_img.lastRate = rateHz;
    g_img.lastCentre = centreHz;
    return &g_img;
}

void imgProcess(void*, const float*, size_t frames) { g_img.frames += frames; }
void imgRetune(void*, double centreHz) { ++g_img.retunes; g_img.lastCentre = centreHz; }

int32_t imgPollImage(void*, CascadeImage* out) {
    ++g_img.polls;
    if (g_img.offer < 0) { return g_img.offer; }
    if (g_img.offer == 0) { return 0; }
    // The host is required to fill structSize before the call; a plugin that
    // could not see it would have no way to tell what it is filling.
    if (out->structSize != static_cast<uint32_t>(sizeof(CascadeImage))) { return -1; }
    out->width = g_img.w;
    out->height = g_img.h;
    out->format = g_img.fmt;
    out->stride = g_img.stride;
    out->complete = 1;
    out->sequence = g_img.seq;
    out->pixels = g_img.pixels.data();
    return 1;
}

void imgRelease(void*, const CascadeImage*) { ++g_img.releases; }

int32_t imgPollText(void*, char* buf, size_t cap) {
    if (g_img.queued.empty()) { return 0; }
    std::size_t n = g_img.queued.size();
    if (n > cap) { n = cap; }
    std::memcpy(buf, g_img.queued.data(), n);
    g_img.queued.erase(0, n);
    return static_cast<int32_t>(n);
}

void imgDestroy(void*) { ++g_img.destroyed; }

CascadeImageDecoderApi makeImgApi(uint32_t inputKind, double rateHz, bool withRetune) {
    CascadeImageDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeImageDecoderApi));
    a.inputKind = inputKind;
    a.requiredRateHz = rateHz;
    a.preferredRateHz = 0.0;
    a.create = &imgCreate;
    a.process = &imgProcess;
    a.retune = withRetune ? &imgRetune : nullptr;
    a.poll_image = &imgPollImage;
    a.release_image = &imgRelease;
    a.poll_text = &imgPollText;
    a.destroy = &imgDestroy;
    return a;
}

LoadedPlugin makeImgPlugin(const char* name, const CascadeImageDecoderApi* api) {
    LoadedPlugin p;
    p.loaded = true;
    p.name = name;
    p.version = "1.0.0";
    p.imageDecoder = api;
    return p;
}

void resetImg() { g_img = FakeImg{}; }

// --- Per-plugin fakes, for the per-plugin start and stop (0.99.73) --------
//
// The fakes above are single objects: two plugins built on one of them cannot be told apart by a
// counter. N makes a fake of its own, with its own counters and its own handle, so a call that
// reached the wrong plugin moves the wrong counter - which is exactly what the per-plugin tests
// have to be able to see.
template <int N>
struct PerPlugin {
    static inline int created = 0;
    static inline int destroyed = 0;
    static inline uint32_t lastRate = 0;
    static inline std::size_t samples = 0;
    static inline std::string queued;
    static inline bool failCreate = false;
    static inline bool failPoll = false;
    static inline int handle = 0;  // its address is the handle

    static void reset() {
        created = 0;
        destroyed = 0;
        lastRate = 0;
        samples = 0;
        queued.clear();
        failCreate = false;
        failPoll = false;
    }
    static void* create(uint32_t rateHz) {
        if (failCreate) { return nullptr; }
        ++created;
        lastRate = rateHz;
        return &handle;
    }
    static void process(void*, const float*, size_t count) { samples += count; }
    static int32_t poll(void*, char* buf, size_t cap) {
        if (failPoll) { return -1; }
        if (queued.empty()) { return 0; }
        std::size_t n = queued.size();
        if (n > cap) { n = cap; }
        std::memcpy(buf, queued.data(), n);
        queued.erase(0, n);
        return static_cast<int32_t>(n);
    }
    static void destroy(void*) { ++destroyed; }
    static CascadeDecoderApi api() {
        CascadeDecoderApi a{};
        a.structSize = static_cast<uint32_t>(sizeof(CascadeDecoderApi));
        a.requiredRateHz = 0u;
        a.create = &create;
        a.process = &process;
        a.poll_text = &poll;
        a.destroy = &destroy;
        return a;
    }
};

// Bounds-safe element access for the assertions below. CHECK records a failure
// and CARRIES ON, so a plain v[0] guarded only by a preceding size CHECK is an
// out-of-bounds read in exactly the run that has something to report - the test
// would crash instead of naming the broken expectation. Returning a
// default-constructed element instead makes the follow-up checks fail honestly
// rather than being skipped.
template <typename T>
const T& at(const std::vector<T>& v, std::size_t i) {
    static const T kNone{};
    return i < v.size() ? v[i] : kNone;
}

// The status row for one module, found by KEY. Returned BY VALUE and
// default-constructed when there is no such row, for the same reason at()
// above returns a default element: a missing row must make the checks that
// follow fail honestly rather than read off the end of the list.
DecoderStatus rowFor(const std::vector<DecoderStatus>& st, const std::string& key) {
    for (const DecoderStatus& s : st) {
        if (s.key == key) { return s; }
    }
    return DecoderStatus{};
}

// Offers a 2x2 GRAY8 image whose rows are PADDED to `stride` bytes, so the
// host's row-by-row copy is exercised rather than a flat memcpy that would
// happen to work when stride == width.
void offerGray2x2(uint32_t stride, uint64_t seq) {
    g_img.offer = 1;
    g_img.w = 2;
    g_img.h = 2;
    g_img.fmt = CASCADE_IMAGE_GRAY8;
    g_img.stride = stride;
    g_img.seq = seq;
    g_img.pixels.assign(static_cast<std::size_t>(stride) * 2u, 0xEE);  // padding filler
    g_img.pixels[0] = 1;
    g_img.pixels[1] = 2;
    g_img.pixels[stride + 0] = 3;
    g_img.pixels[stride + 1] = 4;
}

}  // namespace

int main() {
    // This file's checks are made the moment processIq()/retune() return: the decoders' own threads are waited for there (0.99.119).
    cascade::core::PluginRunner::setIqSettleForTest(true);
    // --- Rate matching --------------------------------------------------
    {
        resetFake();
        const CascadeDecoderApi any = makeApi(0u);  // "any rate"
        std::vector<LoadedPlugin> ps{makePlugin("Any", &any)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 1u);
        CHECK(g_fake.created == 1);
        // A rate-0 decoder is told the rate it will actually receive, not 0 -
        // otherwise it cannot size a filter.
        CHECK(g_fake.lastRate == 48000u);
    }
    {
        resetFake();
        const CascadeDecoderApi exact = makeApi(48000u);
        std::vector<LoadedPlugin> ps{makePlugin("Exact", &exact)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 1u);
        CHECK(g_fake.lastRate == 48000u);
    }
    {
        // The case that must NOT silently do nothing: a fixed-rate decoder the
        // pipeline cannot currently feed. It is not created, and the reason is
        // reported in words a user can act on.
        // UNTIL 0.83.0 THIS CASE WAS IDLED with a RateMismatch, and the test
        // pinned that. The ABI had promised "the host resamples to it" all
        // along, and two shipped decoders (a 16 kHz tone decoder, a 22.05 kHz
        // pager decoder) were stranded by the gap. The expectation below is
        // the promise, not the limitation.
        resetFake();
        const CascadeDecoderApi wrong = makeApi(8000u);
        std::vector<LoadedPlugin> ps{makePlugin("Fixed8k", &wrong)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 1u);
        CHECK(g_fake.created == 1);
        // The decoder is created AT ITS OWN RATE, which is what it will be fed.
        CHECK(g_fake.lastRate == 8000u);
        const std::vector<DecoderStatus> st = r.status();
        CHECK(st.size() == 1u);
        CHECK(st[0].reason == DecoderIdleReason::Running);
        CHECK(st[0].detail.find("8000") != std::string::npos);
        CHECK(st[0].detail.find("48000") != std::string::npos);
        CHECK(st[0].detail.find("resampl") != std::string::npos);

        // And it receives ONE SIXTH of the samples: 48000 -> 8000 is 1/6, so
        // ten blocks of 4800 at the pipeline rate are 8000 samples at the
        // decoder's, give or take the resampler's start-up (its history is
        // empty at first, so the very first block yields a few fewer).
        std::vector<float> block(4800, 0.25f);
        for (int k = 0; k < 10; ++k) { r.processAudio(block.data(), block.size()); }
        CHECK(g_fake.samples >= 7900u);
        CHECK(g_fake.samples <= 8000u);
    }
    {
        // A NON-INTEGER RATIO, which is the case a decimator alone could not
        // do: 48000 -> 22050 is 147/320. Twenty blocks of 4800 are 96000 in,
        // 44100 out.
        resetFake();
        const CascadeDecoderApi pager = makeApi(22050u);
        std::vector<LoadedPlugin> ps{makePlugin("Pager22k", &pager)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 1u);
        CHECK(g_fake.lastRate == 22050u);
        std::vector<float> block(4800, 0.0f);
        for (int k = 0; k < 20; ++k) { r.processAudio(block.data(), block.size()); }
        CHECK(g_fake.samples >= 44000u);
        CHECK(g_fake.samples <= 44100u);
    }
    {
        // A decoder that asks for the pipeline's own rate is fed straight
        // through: every sample, no resampler, the plain status sentence.
        resetFake();
        const CascadeDecoderApi same = makeApi(48000u);
        std::vector<LoadedPlugin> ps{makePlugin("Same48k", &same)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        std::vector<float> block(1000, 0.0f);
        r.processAudio(block.data(), block.size());
        CHECK(g_fake.samples == 1000u);
        CHECK(r.status()[0].detail.find("resampl") == std::string::npos);
    }

    // --- Samples actually reach the decoder ------------------------------
    {
        resetFake();
        const CascadeDecoderApi any = makeApi(0u);
        std::vector<LoadedPlugin> ps{makePlugin("Any", &any)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        std::vector<float> block(512, 0.25f);
        r.processAudio(block.data(), block.size());
        r.processAudio(block.data(), block.size());
        CHECK(g_fake.samples == 1024u);
        // Degenerate inputs are no-ops, not crashes.
        r.processAudio(nullptr, 10);
        r.processAudio(block.data(), 0);
        CHECK(g_fake.samples == 1024u);
    }

    // --- Line assembly ----------------------------------------------------
    {
        resetFake();
        g_fake.queued = "alpha\nbeta\n";
        const CascadeDecoderApi any = makeApi(0u);
        std::vector<LoadedPlugin> ps{makePlugin("Tag", &any)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        std::vector<float> block(64, 0.0f);
        r.processAudio(block.data(), block.size());
        const std::vector<DecodedLine> out = r.drainText();
        CHECK(out.size() == 2u);
        CHECK(out[0].text == "alpha");
        CHECK(out[1].text == "beta");
        // Tagged, so two decoders running together are distinguishable.
        CHECK(out[0].plugin == "Tag");
        // Draining twice does not repeat.
        CHECK(r.drainText().empty());
    }
    {
        // A line SPLIT ACROSS POLLS must arrive once and whole. The ABI
        // explicitly permits a partial line at the end of a poll, so this is
        // ordinary behaviour rather than an edge case, and emitting the
        // fragment would show the user a line that then changed.
        resetFake();
        g_fake.queued = "hello world\n";
        g_fake.chunk = 3;  // 3 bytes per poll
        const CascadeDecoderApi any = makeApi(0u);
        std::vector<LoadedPlugin> ps{makePlugin("Split", &any)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        std::vector<float> block(64, 0.0f);
        r.processAudio(block.data(), block.size());
        const std::vector<DecodedLine> out = r.drainText();
        CHECK(out.size() == 1u);
        CHECK(out[0].text == "hello world");
    }
    {
        // Text with no trailing newline stays buffered rather than being
        // emitted early...
        resetFake();
        g_fake.queued = "partial";
        const CascadeDecoderApi any = makeApi(0u);
        std::vector<LoadedPlugin> ps{makePlugin("Partial", &any)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        std::vector<float> block(64, 0.0f);
        r.processAudio(block.data(), block.size());
        CHECK(r.drainText().empty());
        // ...and completes when the newline arrives.
        g_fake.queued = " line\n";
        r.processAudio(block.data(), block.size());
        const std::vector<DecodedLine> out = r.drainText();
        CHECK(out.size() == 1u);
        CHECK(out[0].text == "partial line");
    }

    // --- Failure paths ----------------------------------------------------
    {
        resetFake();
        g_fake.failCreate = true;
        const CascadeDecoderApi any = makeApi(0u);
        std::vector<LoadedPlugin> ps{makePlugin("Broken", &any)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 0u);
        const std::vector<DecoderStatus> st = r.status();
        CHECK(st.size() == 1u);
        CHECK(st[0].reason == DecoderIdleReason::CreateFailed);
    }
    {
        // A decoder that declares no audio table is listed with a reason, not
        // dropped: "my plugin is installed and nothing happens" is the
        // question this answers.
        resetFake();
        LoadedPlugin iqOnly;
        iqOnly.loaded = true;
        iqOnly.name = "IqThing";
        iqOnly.decoder = nullptr;
        std::vector<LoadedPlugin> ps{iqOnly};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 0u);
        const std::vector<DecoderStatus> st = r.status();
        CHECK(st.size() == 1u);
        CHECK(st[0].reason == DecoderIdleReason::NoAudioTable);
    }

    // --- Lifetime: every instance is destroyed exactly once ---------------
    {
        // The rule that matters most. A handle outliving its module is a crash
        // inside someone else's DLL, so rebuild() must destroy the old set
        // before creating a new one, and clear() must destroy the rest.
        resetFake();
        const CascadeDecoderApi any = makeApi(0u);
        std::vector<LoadedPlugin> ps{makePlugin("A", &any), makePlugin("B", &any)};
        {
            PluginRunner r;
            r.rebuild(ps, 48000.0, kIqRate, kCentre);
            CHECK(g_fake.created == 2);
            CHECK(g_fake.destroyed == 0);
            r.rebuild(ps, 48000.0, kIqRate, kCentre);  // a rescan
            CHECK(g_fake.destroyed == 2);
            CHECK(g_fake.created == 4);
            r.clear();
            CHECK(g_fake.destroyed == 4);
            CHECK(r.activeCount() == 0u);
            r.clear();  // idempotent
            CHECK(g_fake.destroyed == 4);
        }
        // ...and the destructor does not double-destroy what clear() took.
        CHECK(g_fake.created == g_fake.destroyed);
    }
    {
        // Destruction via the destructor alone, with instances still live.
        resetFake();
        const CascadeDecoderApi any = makeApi(0u);
        std::vector<LoadedPlugin> ps{makePlugin("A", &any)};
        {
            PluginRunner r;
            r.rebuild(ps, 48000.0, kIqRate, kCentre);
            CHECK(g_fake.created == 1);
        }
        CHECK(g_fake.destroyed == 1);
    }

    // --- I/Q decoders -----------------------------------------------------
    {
        // An "any rate" I/Q decoder is created with the RAW device rate and
        // the receiver's centre, not the channel rate: it works on the whole
        // band and must know where that band is.
        resetIq();
        const CascadeIqDecoderApi api = makeIqApi(0.0, true);
        std::vector<LoadedPlugin> ps{makeIqPlugin("ADS-B", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 1u);
        CHECK(g_iq.created == 1);
        CHECK(g_iq.lastRate == kIqRate);
        CHECK(g_iq.lastCentre == kCentre);
    }
    {
        // FRAMES, not floats. The ABI passes 2*frames floats interleaved, and
        // an off-by-two here would halve or double every decoder's idea of
        // time - which is the kind of bug that shows up as "it decodes at
        // 2.4 MS/s but not 1.2".
        resetIq();
        const CascadeIqDecoderApi api = makeIqApi(0.0, true);
        std::vector<LoadedPlugin> ps{makeIqPlugin("ADS-B", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        std::vector<float> iq(2 * 1000, 0.0f);  // 1000 complex samples
        r.processIq(iq.data(), 1000);
        CHECK(g_iq.frames == 1000u);
        r.processIq(nullptr, 10);
        r.processIq(iq.data(), 0);
        CHECK(g_iq.frames == 1000u);
    }
    {
        // Audio must not be delivered to an I/Q decoder, nor I/Q to an audio
        // one. They are different streams with different meanings, and
        // crossing them would feed a decoder noise it cannot recognise while
        // looking, from the outside, exactly like a decoder that is working.
        resetFake();
        resetIq();
        const CascadeDecoderApi aApi = makeApi(0u);
        const CascadeIqDecoderApi iApi = makeIqApi(0.0, true);
        std::vector<LoadedPlugin> ps{makePlugin("Aud", &aApi), makeIqPlugin("Iq", &iApi)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 2u);
        std::vector<float> buf(256, 0.0f);
        r.processAudio(buf.data(), 128);
        CHECK(g_fake.samples == 128u);
        CHECK(g_iq.frames == 0u);
        r.processIq(buf.data(), 128);
        CHECK(g_fake.samples == 128u);
        CHECK(g_iq.frames == 128u);
    }
    {
        // A fixed-rate I/Q decoder the device cannot supply idles with a
        // reason naming the I/Q stream, so it is not confused with the audio
        // rate mismatch above. "Cannot supply" means a device SLOWER than the
        // decoder needs: a faster one is converted down to its rate
        // (tests/test_iq_decoder_rate.cpp).
        resetIq();
        const CascadeIqDecoderApi api = makeIqApi(192000.0, true);  // AIS-like
        std::vector<LoadedPlugin> ps{makeIqPlugin("AIS", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, 96000.0, kCentre);
        CHECK(r.activeCount() == 0u);
        CHECK(g_iq.created == 0);
        const std::vector<DecoderStatus> st = r.status();
        CHECK(st.size() == 1u);
        CHECK(st[0].reason == DecoderIdleReason::RateMismatch);
        CHECK(st[0].stream == cascade::core::DecoderStream::Iq);
        CHECK(st[0].detail.find("I/Q") != std::string::npos);
    }
    {
        // retune reaches the decoder, is not sent when nothing moved, and is
        // safe when the plugin left the optional pointer NULL.
        resetIq();
        const CascadeIqDecoderApi withRt = makeIqApi(0.0, true);
        std::vector<LoadedPlugin> ps{makeIqPlugin("Rt", &withRt)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        r.retune(kCentre);  // unchanged
        CHECK(g_iq.retunes == 0);
        r.retune(1090500000.0);
        CHECK(g_iq.retunes == 1);
        CHECK(g_iq.lastCentre == 1090500000.0);
        r.retune(1090500000.0);  // still unchanged
        CHECK(g_iq.retunes == 1);
    }
    {
        resetIq();
        const CascadeIqDecoderApi noRt = makeIqApi(0.0, false);  // retune == NULL
        std::vector<LoadedPlugin> ps{makeIqPlugin("NoRt", &noRt)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        r.retune(1091000000.0);  // must not dereference the null pointer
        CHECK(g_iq.retunes == 0);
        CHECK(r.activeCount() == 1u);
    }
    {
        // I/Q text is tagged and line-split by the same path as audio.
        resetIq();
        g_iq.queued = "ADSB 406135 ident=EZY595R\n";
        const CascadeIqDecoderApi api = makeIqApi(0.0, true);
        std::vector<LoadedPlugin> ps{makeIqPlugin("ADS-B", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        std::vector<float> iq(64, 0.0f);
        r.processIq(iq.data(), 32);
        const std::vector<DecodedLine> out = r.drainText();
        CHECK(out.size() == 1u);
        CHECK(out[0].plugin == "ADS-B");
        CHECK(out[0].text == "ADSB 406135 ident=EZY595R");
    }
    {
        // I/Q instances are destroyed exactly once, like audio ones.
        resetIq();
        const CascadeIqDecoderApi api = makeIqApi(0.0, true);
        std::vector<LoadedPlugin> ps{makeIqPlugin("A", &api), makeIqPlugin("B", &api)};
        {
            PluginRunner r;
            r.rebuild(ps, 48000.0, kIqRate, kCentre);
            CHECK(g_iq.created == 2);
            r.rebuild(ps, 48000.0, kIqRate, kCentre);
            CHECK(g_iq.destroyed == 2);
        }
        CHECK(g_iq.created == g_iq.destroyed);
    }

    // --- IMAGE decoders: the wire that did not exist ----------------------
    {
        // THE BUG THIS FILE EXISTS TO CATCH. An image decoder was created and
        // polled for pictures but never handed a single sample, so it could not
        // produce anything at all. An audio-input one must receive the audio
        // stream, and be told the rate it will get.
        resetImg();
        const CascadeImageDecoderApi api = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, false);
        std::vector<LoadedPlugin> ps{makeImgPlugin("SSTV", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        CHECK(g_img.created == 1);
        CHECK(g_img.lastRate == 48000.0);
        // The ABI says centerHz is 0 for an audio-input decoder: the audio has
        // already been tuned and demodulated, so an RF frequency would be a
        // number it could only misuse.
        CHECK(g_img.lastCentre == 0.0);
        CHECK(r.activeCount() == 1u);
        std::vector<float> block(512, 0.25f);
        r.processAudio(block.data(), block.size());
        CHECK(g_img.frames == 512u);
        // ...and it is NOT fed the raw I/Q as well.
        r.processIq(block.data(), 128);
        CHECK(g_img.frames == 512u);
    }
    {
        // An I/Q-input image decoder (LRPT) gets the raw device band and the
        // receiver's centre, exactly like an I/Q text decoder - and none of the
        // audio.
        resetImg();
        const CascadeImageDecoderApi api = makeImgApi(CASCADE_INPUT_IQ, 0.0, true);
        std::vector<LoadedPlugin> ps{makeImgPlugin("LRPT", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        CHECK(g_img.created == 1);
        CHECK(g_img.lastRate == kIqRate);
        CHECK(g_img.lastCentre == kCentre);
        std::vector<float> iq(2 * 300, 0.0f);
        r.processIq(iq.data(), 300);
        CHECK(g_img.frames == 300u);
        r.processAudio(iq.data(), 64);
        CHECK(g_img.frames == 300u);
        // The receiver moving reaches it, because where the band sits is what
        // an I/Q decoder tunes within.
        r.retune(137100000.0);
        CHECK(g_img.retunes == 1);
        CHECK(g_img.lastCentre == 137100000.0);
    }
    {
        // An AUDIO-input image decoder must NOT be retuned: it was created with
        // centerHz 0 by the ABI's own rule, so handing it a real RF frequency
        // later would contradict what it was told.
        resetImg();
        const CascadeImageDecoderApi api = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, true);
        std::vector<LoadedPlugin> ps{makeImgPlugin("SSTV", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        r.retune(137100000.0);
        CHECK(g_img.retunes == 0);
        CHECK(g_img.lastCentre == 0.0);
    }
    {
        // A fixed-rate image decoder the stream cannot supply idles with a
        // reason, and is matched against the rate of the stream IT asked for -
        // checking an I/Q decoder against the audio rate would refuse every
        // correct plugin.
        resetImg();
        const CascadeImageDecoderApi api = makeImgApi(CASCADE_INPUT_IQ, 140000.0, false);
        std::vector<LoadedPlugin> ps{makeImgPlugin("LRPT", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, 96000.0, kCentre);   // slower than 140 kHz: a faster radio would be converted down
        CHECK(g_img.created == 0);
        CHECK(r.activeCount() == 0u);
        const std::vector<DecoderStatus> st = r.status();
        CHECK(st.size() == 1u);
        CHECK(at(st, 0).reason == DecoderIdleReason::RateMismatch);
        CHECK(at(st, 0).output == cascade::core::DecoderOutput::Image);
        CHECK(at(st, 0).stream == cascade::core::DecoderStream::Iq);
        CHECK(at(st, 0).wantRateHz == 140000.0);
    }
    {
        // A rate an image decoder CAN have: 48 kHz audio, which is what the
        // pipeline delivers. Running, and reported as an image producer so the
        // panel does not describe a picture as silent text.
        resetImg();
        const CascadeImageDecoderApi api = makeImgApi(CASCADE_INPUT_AUDIO, 48000.0, false);
        std::vector<LoadedPlugin> ps{makeImgPlugin("SSTV", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 1u);
        const std::vector<DecoderStatus> st = r.status();
        CHECK(st.size() == 1u);
        CHECK(at(st, 0).reason == DecoderIdleReason::Running);
        CHECK(at(st, 0).output == cascade::core::DecoderOutput::Image);
    }

    // --- Images come back out, copied and released ------------------------
    {
        resetImg();
        const CascadeImageDecoderApi api = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, false);
        std::vector<LoadedPlugin> ps{makeImgPlugin("SSTV", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);

        std::vector<cascade::core::HostImage> imgs;
        // Nothing offered yet: one entry, empty, tagged with the plugin.
        r.pollImages(imgs);
        CHECK(imgs.size() == 1u);
        CHECK(at(imgs, 0).plugin == "SSTV");
        CHECK(at(imgs, 0).width == 0u);
        CHECK(at(imgs, 0).revision == 0u);
        CHECK(g_img.releases == 0);  // nothing borrowed, nothing to release

        // A picture with PADDED rows (stride 5 for a 2-pixel row): the host
        // copy must be tightly packed, or every consumer downstream - the
        // texture upload, the BMP writer - sees a sheared image.
        offerGray2x2(/*stride=*/5, /*seq=*/7);
        r.pollImages(imgs);
        CHECK(at(imgs, 0).width == 2u && at(imgs, 0).height == 2u);
        CHECK(at(imgs, 0).format == CASCADE_IMAGE_GRAY8);
        CHECK(at(imgs, 0).complete);
        CHECK(at(imgs, 0).sequence == 7u);
        // The packed pixels are compared as a WHOLE VECTOR: indexing them
        // element by element after a size check has the same out-of-bounds
        // hazard as indexing the image list itself.
        CHECK(at(imgs, 0).pixels == std::vector<std::uint8_t>({1, 2, 3, 4}));
        CHECK(at(imgs, 0).revision == 1u);
        // The borrow is returned immediately, once per successful poll.
        CHECK(g_img.releases == 1);

        // Nothing new offered: the picture STAYS, and is not re-copied. A GUI
        // that had to be handed the pixels again every frame would re-upload a
        // megapixel texture 60 times a second to show the same image.
        g_img.offer = 0;
        const int pollsBefore = g_img.polls;
        r.pollImages(imgs);
        CHECK(at(imgs, 0).width == 2u);
        CHECK(at(imgs, 0).revision == 1u);
        CHECK(g_img.releases == 1);
        CHECK(g_img.polls == pollsBefore + 1);  // asked, told nothing pending
    }
    {
        // Nonsense geometry is refused, not allocated. The width is a
        // third-party number about to size a buffer and bound a read; a stride
        // shorter than a row would walk the host off the end of the plugin's
        // buffer on the last line.
        resetImg();
        const CascadeImageDecoderApi api = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, false);
        std::vector<LoadedPlugin> ps{makeImgPlugin("Bad", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        std::vector<cascade::core::HostImage> imgs;

        offerGray2x2(2, 1);
        g_img.stride = 1;  // shorter than the 2-byte row
        r.pollImages(imgs);
        CHECK(at(imgs, 0).width == 0u);
        CHECK(at(imgs, 0).revision == 0u);
        CHECK(g_img.releases == 1);  // refused, but still released

        offerGray2x2(2, 2);
        g_img.w = CASCADE_IMAGE_MAX_DIM + 1u;
        r.pollImages(imgs);
        CHECK(at(imgs, 0).width == 0u);

        offerGray2x2(2, 3);
        g_img.fmt = 99u;  // not GRAY8 or RGB24
        r.pollImages(imgs);
        CHECK(at(imgs, 0).width == 0u);
        CHECK(at(imgs, 0).revision == 0u);
        CHECK(g_img.releases == 3);
    }
    {
        // A rebuild that puts a DIFFERENT plugin in the same slot must re-seed
        // the caller's buffer. Keeping the old entry would label the new
        // decoder's picture with the previous plugin's name - and the count
        // alone cannot detect the swap.
        resetImg();
        const CascadeImageDecoderApi api = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, false);
        PluginRunner r;
        std::vector<cascade::core::HostImage> imgs;
        r.rebuild({makeImgPlugin("First", &api)}, 48000.0, kIqRate, kCentre);
        offerGray2x2(2, 1);
        r.pollImages(imgs);
        CHECK(imgs.size() == 1u);
        CHECK(at(imgs, 0).plugin == "First");
        CHECK(at(imgs, 0).width == 2u);

        g_img.offer = 0;
        r.rebuild({makeImgPlugin("Second", &api)}, 48000.0, kIqRate, kCentre);
        r.pollImages(imgs);
        CHECK(imgs.size() == 1u);
        CHECK(at(imgs, 0).plugin == "Second");
        CHECK(at(imgs, 0).width == 0u);      // the old plugin's picture is gone
        CHECK(at(imgs, 0).revision == 0u);
    }
    {
        // Status text from an image decoder joins the same log as everything
        // else: it is where a slow-scan decoder says what it is receiving, and
        // a second log for it would only hide it.
        resetImg();
        g_img.queued = "SSTV Martin M1 sync at 1200 Hz\n";
        const CascadeImageDecoderApi api = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, false);
        std::vector<LoadedPlugin> ps{makeImgPlugin("SSTV", &api)};
        PluginRunner r;
        r.rebuild(ps, 48000.0, kIqRate, kCentre);
        std::vector<float> block(64, 0.0f);
        r.processAudio(block.data(), block.size());
        const std::vector<DecodedLine> out = r.drainText();
        CHECK(out.size() == 1u);
        CHECK(at(out, 0).plugin == "SSTV");
        CHECK(at(out, 0).text == "SSTV Martin M1 sync at 1200 Hz");
    }
    {
        // Lifetime, the rule that matters most: a handle outliving its module
        // is a crash inside someone else's DLL.
        resetImg();
        const CascadeImageDecoderApi api = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, false);
        std::vector<LoadedPlugin> ps{makeImgPlugin("A", &api), makeImgPlugin("B", &api)};
        {
            PluginRunner r;
            r.rebuild(ps, 48000.0, kIqRate, kCentre);
            CHECK(g_img.created == 2);
            r.rebuild(ps, 48000.0, kIqRate, kCentre);  // a rescan
            CHECK(g_img.destroyed == 2);
            r.clear();
            CHECK(g_img.destroyed == 4);
            r.clear();  // idempotent
            CHECK(g_img.destroyed == 4);
        }
        CHECK(g_img.created == g_img.destroyed);
    }
    {
        // A plugin declaring BOTH a text decoder and an image decoder gets one
        // instance of each, and both are fed.
        resetFake();
        resetImg();
        const CascadeDecoderApi tApi = makeApi(0u);
        const CascadeImageDecoderApi iApi = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, false);
        LoadedPlugin p = makePlugin("Both", &tApi);
        p.imageDecoder = &iApi;
        PluginRunner r;
        r.rebuild({p}, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 2u);
        std::vector<float> block(128, 0.0f);
        r.processAudio(block.data(), block.size());
        CHECK(g_fake.samples == 128u);
        CHECK(g_img.frames == 128u);
    }
    {
        // Polling images with nothing loaded is safe, and empties the caller's
        // buffer rather than leaving a picture from a plugin that is gone.
        resetImg();
        PluginRunner r;
        std::vector<cascade::core::HostImage> imgs;
        r.pollImages(imgs);
        CHECK(imgs.empty());
    }

    // --- Feeding with nothing loaded is safe ------------------------------
    {
        resetFake();
        PluginRunner r;
        std::vector<float> block(64, 0.0f);
        r.processAudio(block.data(), block.size());
        CHECK(r.drainText().empty());
        CHECK(r.activeCount() == 0u);
    }

    // --- STOP: a stopped plugin gets no instance and is fed nothing --------
    //
    // The property the feature is sold on. "Stopped" has to mean the decoder
    // is DESTROYED, not merely ignored: a decoder that keeps its handle keeps
    // its buffers, its threads and its state, and would resume mid-message
    // when started rather than beginning again.
    {
        resetFake();
        const CascadeDecoderApi api = makeApi(0u);
        LoadedPlugin p = makePlugin("ADS-B", &api);
        p.path = "C:/plugins/adsb-decoder.dll";

        PluginRunner r;
        r.rebuild({p}, 48000.0, kIqRate, kCentre);
        CHECK(g_fake.created == 1);
        CHECK(r.activeCount() == 1u);

        // Stopped by MODULE FILE NAME, which is the identity the tune grant
        // uses; the display name above is deliberately something else.
        r.setStopped({"adsb-decoder.dll"});
        CHECK(r.isStopped("adsb-decoder.dll"));
        r.rebuild({p}, 48000.0, kIqRate, kCentre);
        // The instance that existed was destroyed, and no new one was made.
        CHECK(g_fake.destroyed == 1);
        CHECK(g_fake.created == 1);
        CHECK(r.activeCount() == 0u);

        // ...and nothing reaches it. Both halves matter: the sample count is
        // the decoder's own record of what it was handed, and drainText is
        // what the user would have seen.
        g_fake.queued = "MESSAGE FROM A STOPPED PLUGIN\n";
        std::vector<float> block(256, 0.25f);
        r.processAudio(block.data(), block.size());
        CHECK(g_fake.samples == 0u);
        CHECK(r.drainText().empty());
        CHECK(r.audioFramesFed() == 0u);

        // START: the same rebuild path builds it again, and it decodes.
        r.setStopped({});
        CHECK(!r.isStopped("adsb-decoder.dll"));
        r.rebuild({p}, 48000.0, kIqRate, kCentre);
        CHECK(g_fake.created == 2);
        CHECK(r.activeCount() == 1u);
        r.processAudio(block.data(), block.size());
        CHECK(g_fake.samples == 256u);
        const std::vector<DecodedLine> out = r.drainText();
        CHECK(out.size() == 1u);
        CHECK(at(out, 0).text == "MESSAGE FROM A STOPPED PLUGIN");
    }

    // --- STOP applies to an I/Q decoder too, and survives a rescan ---------
    //
    // The rescan case is the one that would rot silently: rescanPlugins()
    // clears the runner before unloading the modules, so a stop dropped by
    // clear() would let the plugin come back on the very next scan - and a
    // stop that does not survive a rescan does not survive a launch either.
    {
        resetIq();
        const CascadeIqDecoderApi api = makeIqApi(kIqRate, true);
        LoadedPlugin p = makeIqPlugin("ADS-B", &api);
        p.path = "C:/plugins/adsb-decoder.dll";

        PluginRunner r;
        r.setStopped({"adsb-decoder.dll"});
        r.rebuild({p}, 48000.0, kIqRate, kCentre);
        CHECK(g_iq.created == 0);
        CHECK(r.activeCount() == 0u);
        std::vector<float> iq(512, 0.1f);  // 256 frames, interleaved
        r.processIq(iq.data(), 256);
        CHECK(g_iq.frames == 0u);
        CHECK(r.iqFramesFed() == 0u);

        // A STOPPED I/Q DECODER CANNOT BE RETUNED, because there is nothing to
        // retune: retune() walks the instances, and a plugin with none cannot
        // be handed a frequency it might act on.
        r.retune(kCentre + 1.0e6);
        CHECK(g_iq.retunes == 0);

        // The rescan: clear() destroys everything, and the next rebuild must
        // still refuse to start it.
        r.clear();
        r.rebuild({p}, 48000.0, kIqRate, kCentre);
        CHECK(g_iq.created == 0);
        CHECK(r.activeCount() == 0u);
    }

    // --- An empty stop entry stops nothing --------------------------------
    {
        // A record with no path yields an empty key. If "" matched, one stray
        // entry in a hand-edited config would stop every path-less plugin at
        // once - so an empty key must never match anything.
        resetFake();
        const CascadeDecoderApi api = makeApi(0u);
        LoadedPlugin p = makePlugin("Pathless", &api);  // makePlugin sets no path
        CHECK(p.path.empty());
        PluginRunner r;
        r.setStopped({""});
        CHECK(!r.isStopped(""));
        r.rebuild({p}, 48000.0, kIqRate, kCentre);
        CHECK(g_fake.created == 1);
        CHECK(r.activeCount() == 1u);
    }

    // --- Stopping one plugin leaves the others running --------------------
    {
        resetFake();
        resetIq();
        const CascadeDecoderApi tApi = makeApi(0u);
        const CascadeIqDecoderApi iApi = makeIqApi(kIqRate, false);
        LoadedPlugin a = makePlugin("Text", &tApi);
        a.path = "C:/plugins/text-decoder.dll";
        LoadedPlugin b = makeIqPlugin("Iq", &iApi);
        b.path = "C:/plugins/iq-decoder.dll";

        PluginRunner r;
        r.setStopped({"iq-decoder.dll"});
        r.rebuild({a, b}, 48000.0, kIqRate, kCentre);
        CHECK(g_fake.created == 1);
        CHECK(g_iq.created == 0);
        CHECK(r.activeCount() == 1u);
        // The survivor is still fed, which is the half a too-eager stop would
        // break.
        std::vector<float> block(64, 0.0f);
        r.processAudio(block.data(), block.size());
        CHECK(g_fake.samples == 64u);
    }

    // --- isFeeding: "not stopped" is NOT "running" ------------------------
    //
    // THE CASE THAT MADE THIS EXIST. The audio mute asked the stop list
    // whether a decoder had a claim on the speakers, and the stop list cannot
    // tell an idle plugin from a working one. Reproduced on the running
    // application with the generator at 2 MS/s and the receiver on 162.000
    // MHz: "audio mute: muted=1 by=AIS" printed one line above "\"AIS\" needs
    // 192000 Hz raw I/Q and the receiver is producing 2000000 Hz, so it is not
    // being fed." The sound was taken away on behalf of a decoder the
    // application itself said was doing nothing.
    //
    // So the question is asked of the STATUS the panel draws, and the two
    // cannot disagree: whatever the row calls idle, this calls not feeding.
    {
        resetIq();
        // Wants 192 kHz; the receiver below is producing 96 kS/s. (The report was a faster receiver, 2 MS/s, which is now converted
        // down to the decoder's rate: the case that is still idle, and that this question must still answer, is a slower one.)
        const CascadeIqDecoderApi api = makeIqApi(192000.0, false);
        LoadedPlugin p = makeIqPlugin("AIS", &api);
        p.path = "C:/plugins/ais-decoder.dll";

        PluginRunner r;
        r.rebuild({p}, 48000.0, 96000.0, kCentre);
        // Nobody stopped it, and it is still not doing anything.
        CHECK(!r.isStopped("ais-decoder.dll"));
        CHECK(!r.isFeeding("ais-decoder.dll"));
        CHECK(g_iq.created == 0);
        // ...and the panel agrees, which is the point.
        const std::vector<DecoderStatus> st = r.status();
        CHECK(st.size() == 1u);
        CHECK(at(st, 0).reason == DecoderIdleReason::RateMismatch);
        CHECK(at(st, 0).key == "ais-decoder.dll");

        // Give it the rate it asked for and it is feeding.
        r.rebuild({p}, 48000.0, 192000.0, kCentre);
        CHECK(r.isFeeding("ais-decoder.dll"));
        CHECK(g_iq.created == 1);

        // Stopping it takes the claim away again - the case the stop list DID
        // get right, which has to keep working.
        r.setStopped({"ais-decoder.dll"});
        r.rebuild({p}, 48000.0, 192000.0, kCentre);
        CHECK(!r.isFeeding("ais-decoder.dll"));
    }

    // --- isFeeding asks by IDENTITY, not by display name ------------------
    //
    // Two modules may carry the same descriptor name - an upgraded copy beside
    // an older one is the ordinary way it happens - and only one of them may
    // be fed. Keyed on the name, the idle one would inherit the working one's
    // claim on the audio and mute the radio from a row that says "not being
    // fed".
    {
        resetFake();
        resetIq();
        const CascadeDecoderApi audioApi = makeApi(48000u);    // matches
        const CascadeIqDecoderApi iqApi = makeIqApi(192000.0, false);  // does not
        LoadedPlugin good = makePlugin("AIS", &audioApi);
        good.path = "C:/plugins/ais-decoder-2.0.0.dll";
        LoadedPlugin idle = makeIqPlugin("AIS", &iqApi);
        idle.path = "C:/plugins/ais-decoder-1.0.0.dll";

        PluginRunner r;
        r.rebuild({good, idle}, 48000.0, 96000.0, kCentre);   // slower than the I/Q decoder needs (faster would be converted down)
        CHECK(r.isFeeding("ais-decoder-2.0.0.dll"));
        CHECK(!r.isFeeding("ais-decoder-1.0.0.dll"));
    }

    // --- Nothing to feed, and nothing to claim ----------------------------
    {
        resetIq();
        // create() refused: loaded, not stopped, and producing nothing.
        g_iq.failCreate = true;
        const CascadeIqDecoderApi api = makeIqApi(kIqRate, false);
        LoadedPlugin p = makeIqPlugin("Broken", &api);
        p.path = "C:/plugins/broken-decoder.dll";
        PluginRunner r;
        r.rebuild({p}, 48000.0, kIqRate, kCentre);
        CHECK(!r.isFeeding("broken-decoder.dll"));

        // A plugin with no decoder table at all - a basemap, an aircraft-info
        // lookup - is fed nothing by this runner and never was.
        LoadedPlugin bare;
        bare.loaded = true;
        bare.name = "OpenMapTiles basemap";
        bare.path = "C:/plugins/openmaptiles-basemap.dll";
        PluginRunner r2;
        r2.rebuild({bare}, 48000.0, kIqRate, kCentre);
        CHECK(!r2.isFeeding("openmaptiles-basemap.dll"));

        // An empty key answers for nobody, the same rule the stop list applies.
        CHECK(!r2.isFeeding(""));
    }

    // --- A DECODER THAT FAILS PERMANENTLY IS STOPPED, AND SAYS SO ----------
    //
    // The ABI defines a NEGATIVE return from poll_text or poll_image as "the
    // decoder has failed permanently; the host stops polling it". Every poll
    // site in the runner used to fold that in with 0 - "nothing pending" - so
    // a decoder that had given up was polled and FED for the rest of the
    // session while its row went on saying it was decoding. The NOAA APT row
    // is where it showed: an image that never arrives and a WAIT chip that
    // never changes look exactly like a decoder still building a picture.
    {
        resetFake();
        g_fake.queued = "one\n";
        const CascadeDecoderApi api = makeApi(0u);
        LoadedPlugin p = makePlugin("APRS", &api);
        p.path = "C:/plugins/aprs-decoder.dll";

        PluginRunner r;
        r.rebuild({p}, 48000.0, kIqRate, kCentre);
        std::vector<float> block(256, 0.25f);
        r.processAudio(block.data(), block.size());
        CHECK(r.drainText().size() == 1u);
        CHECK(r.isFeeding("aprs-decoder.dll"));
        CHECK(r.activeCount() == 1u);

        // It gives up. The samples of THIS round are still delivered, because
        // the failure is discovered by the poll that follows the feed - so the
        // counts are taken afterwards and compared against themselves.
        g_fake.failPoll = true;
        g_fake.queued = "two\n";
        r.processAudio(block.data(), block.size());
        const std::size_t samplesAtFailure = g_fake.samples;
        const std::size_t fedAtFailure = r.audioFramesFed();
        const int pollsAtFailure = g_fake.polls;

        // The row the panel draws now says what happened, in words, against
        // the module it is about.
        const std::vector<DecoderStatus> st = r.status();
        CHECK(st.size() == 1u);
        CHECK(at(st, 0).reason == DecoderIdleReason::PollFailed);
        CHECK(at(st, 0).key == "aprs-decoder.dll");
        CHECK(at(st, 0).detail.find("APRS") != std::string::npos);
        // ...and it no longer holds a claim on the speakers, which is what
        // isFeeding is asked for, nor a place in the running count.
        CHECK(!r.isFeeding("aprs-decoder.dll"));
        CHECK(r.activeCount() == 0u);

        // It is written to the decoder log too, once and tagged like any other
        // line: a failure that only tints a chip on a panel is one nobody
        // reads the moment the panel is closed.
        const std::vector<DecodedLine> said = r.drainText();
        CHECK(said.size() == 1u);
        CHECK(at(said, 0).plugin == "APRS");
        CHECK(at(said, 0).text.find("failed") != std::string::npos);

        // AND IT IS LEFT ALONE FROM THEN ON: not fed, not polled. That is the
        // half which makes the ABI contract true rather than merely reported.
        g_fake.queued = "three\n";
        r.processAudio(block.data(), block.size());
        r.processAudio(block.data(), block.size());
        CHECK(g_fake.samples == samplesAtFailure);
        CHECK(g_fake.polls == pollsAtFailure);
        CHECK(r.audioFramesFed() == fedAtFailure);
        CHECK(r.drainText().empty());

        // A rebuild is the way back - a fresh instance, and a row that says so.
        g_fake.failPoll = false;
        r.rebuild({p}, 48000.0, kIqRate, kCentre);
        const std::vector<DecoderStatus> after = r.status();
        CHECK(g_fake.created == 2);
        CHECK(r.activeCount() == 1u);
        CHECK(r.isFeeding("aprs-decoder.dll"));
        CHECK(at(after, 0).reason == DecoderIdleReason::Running);
    }
    {
        // THE ROW THAT SAID WAIT FOR EVER. An image decoder reporting
        // permanent failure through poll_image must stop being polled and fed,
        // and the panel must be able to say so - while the picture it had
        // already built STAYS, because half a weather image is still the last
        // thing that decoder saw and losing it would punish the user for the
        // plugin's fault.
        resetImg();
        const CascadeImageDecoderApi api = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, false);
        LoadedPlugin p = makeImgPlugin("NOAA APT", &api);
        p.path = "C:/plugins/apt-decoder.dll";

        PluginRunner r;
        r.rebuild({p}, 48000.0, kIqRate, kCentre);
        std::vector<cascade::core::HostImage> imgs;
        std::vector<float> block(256, 0.25f);
        offerGray2x2(/*stride=*/2, /*seq=*/1);
        r.processAudio(block.data(), block.size());
        r.pollImages(imgs);
        CHECK(at(imgs, 0).width == 2u);
        CHECK(at(imgs, 0).revision == 1u);
        CHECK(g_img.releases == 1);
        CHECK(r.isFeeding("apt-decoder.dll"));

        // It gives up.
        g_img.offer = -1;
        r.pollImages(imgs);
        const int pollsAtFailure = g_img.polls;
        const std::size_t framesAtFailure = g_img.frames;

        const std::vector<DecoderStatus> st = r.status();
        CHECK(st.size() == 1u);
        CHECK(at(st, 0).reason == DecoderIdleReason::PollFailed);
        CHECK(at(st, 0).output == cascade::core::DecoderOutput::Image);
        CHECK(at(st, 0).detail.find("NOAA APT") != std::string::npos);
        CHECK(!r.isFeeding("apt-decoder.dll"));
        CHECK(r.activeCount() == 0u);

        // NO BORROW IS TAKEN ON A NEGATIVE RETURN, so nothing may be released:
        // the ABI calls release_image exactly once per SUCCESSFUL poll_image,
        // and releasing a picture that was never handed over would return a
        // buffer the plugin still owns.
        CHECK(g_img.releases == 1);
        // The picture that did arrive is still on screen.
        CHECK(at(imgs, 0).width == 2u);
        CHECK(at(imgs, 0).revision == 1u);

        // The failure reached the decoder log, once.
        const std::vector<DecodedLine> said = r.drainText();
        CHECK(said.size() == 1u);
        CHECK(at(said, 0).plugin == "NOAA APT");

        // ...and it is neither polled nor fed again, even if it changes its
        // mind and starts offering pictures.
        g_img.offer = 1;
        r.pollImages(imgs);
        r.processAudio(block.data(), block.size());
        r.pollImages(imgs);
        CHECK(g_img.polls == pollsAtFailure);
        CHECK(g_img.frames == framesAtFailure);
        CHECK(at(imgs, 0).revision == 1u);
        // Only the block that went in before the failure is counted as fed.
        CHECK(r.audioFramesFed() == 256u);
    }
    {
        // A FAILURE IS PER INSTANCE, NOT PER RUNNER. Two decoders run side by
        // side every day, and one of them giving up must not take the samples
        // away from the other - which is exactly what a flag on the runner
        // rather than on the instance would have done.
        resetFake();
        resetIq();
        const CascadeDecoderApi tApi = makeApi(0u);
        const CascadeIqDecoderApi iApi = makeIqApi(0.0, false);
        LoadedPlugin text = makePlugin("POCSAG", &tApi);
        text.path = "C:/plugins/pocsag-decoder.dll";
        LoadedPlugin iq = makeIqPlugin("ADS-B", &iApi);
        iq.path = "C:/plugins/adsb-decoder.dll";

        PluginRunner r;
        r.rebuild({text, iq}, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 2u);

        g_iq.failPoll = true;
        std::vector<float> iqBlock(2 * 128, 0.0f);
        r.processIq(iqBlock.data(), 128);
        const std::size_t iqFramesAtFailure = g_iq.frames;
        const int iqPollsAtFailure = g_iq.polls;

        const std::vector<DecoderStatus> st = r.status();
        CHECK(st.size() == 2u);
        CHECK(rowFor(st, "adsb-decoder.dll").reason == DecoderIdleReason::PollFailed);
        CHECK(rowFor(st, "pocsag-decoder.dll").reason == DecoderIdleReason::Running);
        CHECK(!r.isFeeding("adsb-decoder.dll"));
        CHECK(r.isFeeding("pocsag-decoder.dll"));
        CHECK(r.activeCount() == 1u);
        const std::vector<DecodedLine> failLine = r.drainText();
        CHECK(failLine.size() == 1u);
        CHECK(at(failLine, 0).plugin == "ADS-B");

        // The survivor is still fed and still decodes, which is the half a
        // too-eager stop would break.
        g_fake.queued = "POCSAG 1234567 ALPHA\n";
        std::vector<float> audio(64, 0.0f);
        r.processAudio(audio.data(), audio.size());
        CHECK(g_fake.samples == 64u);
        CHECK(r.audioFramesFed() == 64u);
        const std::vector<DecodedLine> out = r.drainText();
        CHECK(out.size() == 1u);
        CHECK(at(out, 0).text == "POCSAG 1234567 ALPHA");

        // ...while the failed one is left alone, and the I/Q frame count stops
        // at the block that was already in flight when it gave up.
        r.processIq(iqBlock.data(), 128);
        CHECK(g_iq.frames == iqFramesAtFailure);
        CHECK(g_iq.polls == iqPollsAtFailure);
        CHECK(r.iqFramesFed() == 128u);
    }

    // =========================================================================
    // PER-PLUGIN START AND STOP, and the stop set kept by plugin ID (0.99.73).
    //
    // A fitted plugin runs only while it is used: the owner wakes and puts to sleep ONE plugin at a
    // time. What this section pins is what that must NOT do - touch another plugin's instance, its
    // counters, its status row, or the stream epoch - and what it must do exactly once.
    // =========================================================================
    {
        // TWO TEXT PLUGINS, each with its own fake (a handle that points at its own counters), so a
        // call that reached the wrong plugin moves the wrong counter.
        PerPlugin<0>::reset();
        PerPlugin<1>::reset();
        const CascadeDecoderApi apiA = PerPlugin<0>::api();
        const CascadeDecoderApi apiB = PerPlugin<1>::api();
        LoadedPlugin a = makePlugin("Alpha", &apiA);
        a.path = "C:/plugins/alpha-decoder-1.0.0-abi3-win-x64.dll";
        LoadedPlugin b = makePlugin("Bravo", &apiB);
        b.path = "C:/plugins/bravo-decoder-1.0.0-abi3-win-x64.dll";
        const std::string aKey = "alpha-decoder-1.0.0-abi3-win-x64.dll";
        const std::string bKey = "bravo-decoder-1.0.0-abi3-win-x64.dll";

        auto clock = std::make_shared<cascade::core::StreamClock>();
        PluginRunner r;
        r.setStreamClock(clock);
        // BOTH ASLEEP at the wholesale rebuild: a dormant plugin is given no instance and no row.
        r.setDormant({aKey, bKey});
        r.rebuild({a, b}, 48000.0, kIqRate, kCentre);
        CHECK(PerPlugin<0>::created == 0);
        CHECK(PerPlugin<1>::created == 0);
        CHECK(r.activeCount() == 0u);
        CHECK(r.status().empty());
        CHECK(r.isDormant(aKey));
        CHECK(!r.hasInstances(aKey));
        CHECK(!r.isFeeding(aKey));
        cascade::core::StreamFacts epoch0;
        CHECK(clock->read(epoch0));
        std::vector<float> block(256, 0.25f);
        r.processAudio(block.data(), block.size());
        CHECK(PerPlugin<0>::samples == 0u);  // a dormant plugin is handed no samples

        // START A: exactly A is created, once, against the rate the last rebuild left.
        CHECK(r.startPlugin(a));
        CHECK(PerPlugin<0>::created == 1);
        CHECK(PerPlugin<1>::created == 0);
        CHECK(PerPlugin<0>::lastRate == 48000u);
        CHECK(r.hasInstances(aKey));
        CHECK(!r.hasInstances(bKey));
        CHECK(r.isFeeding(aKey));
        CHECK(!r.isDormant(aKey));
        CHECK(r.isDormant(bKey));
        CHECK(r.activeCount() == 1u);
        CHECK(r.status().size() == 1u);
        CHECK(rowFor(r.status(), aKey).reason == DecoderIdleReason::Running);
        // A SECOND START changes nothing: a second instance would feed the plugin twice.
        CHECK(!r.startPlugin(a));
        CHECK(PerPlugin<0>::created == 1);
        CHECK(r.activeCount() == 1u);
        // ...and it is fed, B is not.
        r.processAudio(block.data(), block.size());
        CHECK(PerPlugin<0>::samples == 256u);
        CHECK(PerPlugin<1>::samples == 0u);
        CHECK(r.audioFramesFed() == 256u);

        // START B: A is not touched - not destroyed, not re-created, its counters carried on.
        CHECK(r.startPlugin(b));
        CHECK(PerPlugin<1>::created == 1);
        CHECK(PerPlugin<0>::created == 1);
        CHECK(PerPlugin<0>::destroyed == 0);
        CHECK(r.activeCount() == 2u);
        CHECK(r.status().size() == 2u);
        CHECK(r.audioFramesFed() == 256u);  // the count is the runner's, and was not reset
        r.processAudio(block.data(), block.size());
        CHECK(PerPlugin<0>::samples == 512u);
        CHECK(PerPlugin<1>::samples == 256u);
        CHECK(r.audioFramesFed() == 512u);
        // THE STREAM EPOCH was not begun again by either start.
        cascade::core::StreamFacts epoch1;
        CHECK(clock->read(epoch1));
        CHECK(epoch1.epoch == epoch0.epoch);
        // The clock counts the STREAM, not what any plugin took: the three blocks of 256 handed to the
        // runner since the epoch began (one while both slept) are all in it, and neither start reset it.
        CHECK(epoch1.audioFrames == 768u);

        // STOP A: exactly A's instance goes, once; B keeps its instance, its state and its row.
        PerPlugin<1>::queued = "BRAVO LINE\n";
        r.stopPlugin(aKey);
        CHECK(PerPlugin<0>::destroyed == 1);
        CHECK(PerPlugin<1>::destroyed == 0);
        CHECK(!r.hasInstances(aKey));
        CHECK(r.hasInstances(bKey));
        CHECK(r.activeCount() == 1u);
        CHECK(r.status().size() == 1u);
        CHECK(!r.isFeeding(aKey));
        CHECK(r.isFeeding(bKey));
        CHECK(r.isDormant(aKey));
        CHECK(r.audioFramesFed() == 512u);
        r.processAudio(block.data(), block.size());
        CHECK(PerPlugin<0>::samples == 512u);  // A is handed nothing more
        CHECK(PerPlugin<1>::samples == 512u);
        const std::vector<DecodedLine> bLines = r.drainText();
        CHECK(bLines.size() == 1u);
        CHECK(at(bLines, 0).plugin == "Bravo");
        // A SECOND STOP is harmless, and does not destroy again.
        r.stopPlugin(aKey);
        CHECK(PerPlugin<0>::destroyed == 1);
        cascade::core::StreamFacts epoch2;
        CHECK(clock->read(epoch2));
        CHECK(epoch2.epoch == epoch0.epoch);

        // THE STATUS ROW OF THE SURVIVOR FOLLOWED THE REMOVAL: B was row 1 and is row 0 now, and
        // when B later fails permanently it is B's own row that says so - not a row that is gone.
        PerPlugin<1>::failPoll = true;
        r.processAudio(block.data(), block.size());
        CHECK(rowFor(r.status(), bKey).reason == DecoderIdleReason::PollFailed);
        CHECK(!r.isFeeding(bKey));
        CHECK(r.status().size() == 1u);
        PerPlugin<1>::failPoll = false;

        // A WHOLESALE REBUILD KEEPS THE RUNNER AS THE PER-PLUGIN CALLS LEFT IT: A was put to sleep,
        // so it stays asleep; B is running, so it is created again.
        r.rebuild({a, b}, 48000.0, kIqRate, kCentre);
        CHECK(PerPlugin<0>::created == 1);
        CHECK(PerPlugin<1>::created == 2);
        CHECK(r.activeCount() == 1u);
        // ...and a start puts A back in the set the next rebuild builds.
        CHECK(r.startPlugin(a));
        CHECK(PerPlugin<0>::created == 2);
        r.rebuild({a, b}, 48000.0, kIqRate, kCentre);
        CHECK(PerPlugin<0>::created == 3);
        CHECK(r.activeCount() == 2u);
        // The rebuild DID begin a new epoch: the contrast the start and stop above are tested against.
        cascade::core::StreamFacts epoch3;
        CHECK(clock->read(epoch3));
        CHECK(epoch3.epoch != epoch0.epoch);

        // The dormant set survives clear() - a rescan - as the stop set does.
        r.setDormant({aKey});
        r.clear();
        r.rebuild({a, b}, 48000.0, kIqRate, kCentre);
        CHECK(!r.hasInstances(aKey));
        CHECK(r.hasInstances(bKey));
    }

    // --- startPlugin refuses what it must ---------------------------------
    {
        PerPlugin<0>::reset();
        const CascadeDecoderApi apiA = PerPlugin<0>::api();
        LoadedPlugin a = makePlugin("Alpha", &apiA);
        a.path = "C:/plugins/alpha-decoder-1.0.0.dll";
        PluginRunner r;
        // Before any rebuild there is no rate to create an instance against.
        CHECK(!r.startPlugin(a));
        CHECK(PerPlugin<0>::created == 0);
        r.rebuild({}, 48000.0, kIqRate, kCentre);
        // A plugin that did not load is not started.
        LoadedPlugin refused = a;
        refused.loaded = false;
        CHECK(!r.startPlugin(refused));
        CHECK(PerPlugin<0>::created == 0);
        // A STOPPED plugin is not started by startPlugin: only setStopped reverses a stop.
        r.setStopped({"alpha-decoder-1.0.0.dll"});
        CHECK(!r.startPlugin(a));
        CHECK(PerPlugin<0>::created == 0);
        r.setStopped({});
        CHECK(r.startPlugin(a));
        CHECK(PerPlugin<0>::created == 1);
        // A failed create() is a status row, as it is in a rebuild - and no instance.
        PerPlugin<1>::reset();
        PerPlugin<1>::failCreate = true;
        const CascadeDecoderApi apiB = PerPlugin<1>::api();
        LoadedPlugin b = makePlugin("Bravo", &apiB);
        b.path = "C:/plugins/bravo-decoder-1.0.0.dll";
        CHECK(r.startPlugin(b));
        CHECK(!r.hasInstances("bravo-decoder-1.0.0.dll"));
        CHECK(rowFor(r.status(), "bravo-decoder-1.0.0.dll").reason == DecoderIdleReason::CreateFailed);
        CHECK(r.activeCount() == 1u);
    }

    // --- THE CRASH-LOOP MARKER SAYS `first-pass` ONLY FOR A PLUGIN THAT MADE AN INSTANCE (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31).
    // The runner restored a plugin's phase with "an instance was made, or ANY audio processor is running" - `processors_` is every plugin's - so while a
    // noise filter ran, a decoder whose create() returned nothing (its dongle absent) was marked first-pass with no instance behind it: if the application
    // then died for its own reasons within five seconds that plugin was the lone first-pass slot and took a strike, and after the five seconds the first-pass
    // clock promoted it to `running`, which graduated it off probation although it never ran.
    {
        cascade::core::marker::resetForTest();
        cascade::core::marker::open(std::string());   // (an in-memory marker: nothing is kept)
        using cascade::core::marker::Phase;
        PerPlugin<1>::reset();
        PerPlugin<1>::failCreate = true;
        const CascadeDecoderApi apiB = PerPlugin<1>::api();
        LoadedPlugin decoderThatFails = makePlugin("Bravo", &apiB);
        decoderThatFails.path = "C:/plugins/bravo-decoder-1.0.0.dll";
        static int procMade = 0;
        const CascadeAudioProcessorApi procApi = [] {
            CascadeAudioProcessorApi a{};
            a.structSize = static_cast<uint32_t>(sizeof(CascadeAudioProcessorApi));
            a.title = "Noise filter";
            a.create = [](uint32_t, uint32_t) -> void* { return &procMade; };
            a.process = [](void*, float*, size_t) {};
            a.destroy = [](void*) {};
            return a;
        }();
        LoadedPlugin filter;
        filter.loaded = true;
        filter.name = "Filter";
        filter.version = "1.0.0";
        filter.path = "C:/plugins/noise-filter-1.0.0.dll";
        filter.audioProcessor = &procApi;

        PluginRunner r;
        r.rebuild({filter}, 48000.0, kIqRate, kCentre);
        CHECK(r.processorTitles().size() == 1u);                                            // the premise: a processor is running
        CHECK(cascade::core::marker::phaseOf("noise-filter-1.0.0.dll") == Phase::FirstPass);   // (the plugin that made one is first-pass, as ever)
        CHECK(r.startPlugin(decoderThatFails));                                            // create() returns nothing
        CHECK(!r.hasInstances("bravo-decoder-1.0.0.dll"));
        const Phase after = cascade::core::marker::phaseOf("bravo-decoder-1.0.0.dll");
        if (after == Phase::FirstPass) { std::printf("FAIL a plugin with no instance was marked first-pass because another plugin's processor is running\n"); }
        CHECK(after == Phase::Idle);
        // the other half of the rule: a plugin that DID make an instance is first-pass whether or not a processor runs
        PerPlugin<2>::reset();
        const CascadeDecoderApi apiC = PerPlugin<2>::api();
        LoadedPlugin decoderThatWorks = makePlugin("Charlie", &apiC);
        decoderThatWorks.path = "C:/plugins/charlie-decoder-1.0.0.dll";
        CHECK(r.startPlugin(decoderThatWorks));
        CHECK(r.hasInstances("charlie-decoder-1.0.0.dll"));
        CHECK(cascade::core::marker::phaseOf("charlie-decoder-1.0.0.dll") == Phase::FirstPass);
        r.clear();
        cascade::core::marker::resetForTest();
    }

    // --- THE STOP LIST IS KEPT BY ID: the versioned file name no longer matters ------------
    {
        PerPlugin<0>::reset();
        const CascadeDecoderApi apiA = PerPlugin<0>::api();
        LoadedPlugin oldBuild = makePlugin("Pocsag", &apiA);
        oldBuild.path = "C:/plugins/pocsag-decoder-1.0.2-abi3-win-x64.dll";
        LoadedPlugin newBuild = makePlugin("Pocsag", &apiA);
        newBuild.path = "C:/plugins/pocsag-decoder-1.0.3-abi3-win-x64.dll";

        PluginRunner r;
        // What an older config held: the FILE NAME of the build the user stopped...
        r.setStopped({"pocsag-decoder-1.0.2-abi3-win-x64.dll"});
        r.rebuild({oldBuild}, 48000.0, kIqRate, kCentre);
        CHECK(PerPlugin<0>::created == 0);
        CHECK(r.isStopped("pocsag-decoder-1.0.2-abi3-win-x64.dll"));
        // ...is still the stop after the plugin updates: the new build is the same plugin.
        CHECK(r.isStopped("pocsag-decoder-1.0.3-abi3-win-x64.dll"));
        r.clear();
        r.rebuild({newBuild}, 48000.0, kIqRate, kCentre);
        CHECK(PerPlugin<0>::created == 0);
        CHECK(r.activeCount() == 0u);
        CHECK(!r.startPlugin(newBuild));
        // The same list given as IDS - what the application passes - stops it too.
        r.setStopped({"pocsag-decoder"});
        CHECK(r.isStopped("pocsag-decoder-1.0.3-abi3-win-x64.dll"));
        r.rebuild({newBuild}, 48000.0, kIqRate, kCentre);
        CHECK(PerPlugin<0>::created == 0);
        // A DIFFERENT plugin is not caught by it.
        PerPlugin<1>::reset();
        const CascadeDecoderApi apiB = PerPlugin<1>::api();
        LoadedPlugin other = makePlugin("Other", &apiB);
        other.path = "C:/plugins/pocsag-encoder-1.0.0-abi3-win-x64.dll";
        r.rebuild({newBuild, other}, 48000.0, kIqRate, kCentre);
        CHECK(PerPlugin<1>::created == 1);
        CHECK(r.activeCount() == 1u);
        // And lifted, it runs.
        r.setStopped({});
        r.rebuild({newBuild, other}, 48000.0, kIqRate, kCentre);
        CHECK(PerPlugin<0>::created == 1);
    }

    // --- an I/Q decoder and an image decoder stop and start alone too ----------------------
    {
        resetIq();
        resetImg();
        const CascadeIqDecoderApi iApi = makeIqApi(0.0, true);
        const CascadeImageDecoderApi gApi = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, false);
        LoadedPlugin iq = makeIqPlugin("Iq", &iApi);
        iq.path = "C:/plugins/iq-decoder-1.0.0.dll";
        LoadedPlugin img = makeImgPlugin("Pic", &gApi);
        img.path = "C:/plugins/pic-decoder-1.0.0.dll";
        PluginRunner r;
        r.setDormant({"iq-decoder", "pic-decoder"});
        r.rebuild({iq, img}, 48000.0, kIqRate, kCentre);
        CHECK(r.activeCount() == 0u);
        // The I/Q decoder starts against the CENTRE the runner holds now (a retune while it slept
        // was recorded), and a retune after that reaches it.
        r.retune(kCentre + 5.0e5);
        CHECK(r.startPlugin(iq));
        CHECK(g_iq.created == 1);
        CHECK(g_iq.lastCentre == kCentre + 5.0e5);
        CHECK(g_iq.lastRate == kIqRate);
        r.retune(kCentre + 6.0e5);
        CHECK(g_iq.retunes == 1);
        // The image decoder starts and is fed audio; stopping the I/Q one leaves it counting.
        CHECK(r.startPlugin(img));
        CHECK(g_img.created == 1);
        std::vector<float> audio(128, 0.1f);
        r.processAudio(audio.data(), audio.size());
        CHECK(g_img.frames == 128u);
        r.stopPlugin("iq-decoder-1.0.0.dll");
        CHECK(g_iq.destroyed == 1);
        CHECK(g_img.destroyed == 0);
        r.processAudio(audio.data(), audio.size());
        CHECK(g_img.frames == 256u);
        // The I/Q instance is gone: nothing reaches it, and a retune finds nobody.
        std::vector<float> iqBlock(256, 0.1f);
        r.processIq(iqBlock.data(), 128);
        CHECK(g_iq.frames == 0u);
        r.retune(kCentre + 7.0e5);
        CHECK(g_iq.retunes == 1);
    }

    // --- A PICTURE SURVIVES ANOTHER PLUGIN BEING STOPPED --------------------------------------
    //
    // A decoder offers a picture when it changes, so one already received is never offered again.
    // The caller's picture list is re-seeded when the set of image instances changes; re-seeding
    // every slot from empty - harmless while the set changed only wholesale - would blank the
    // survivor's picture the moment a neighbour went to sleep.
    {
        resetImg();
        const CascadeImageDecoderApi gApi = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, false);
        LoadedPlugin one = makeImgPlugin("PicOne", &gApi);
        one.path = "C:/plugins/pic-one-1.0.0.dll";
        LoadedPlugin two = makeImgPlugin("PicTwo", &gApi);
        two.path = "C:/plugins/pic-two-1.0.0.dll";
        PluginRunner r;
        r.rebuild({one, two}, 48000.0, kIqRate, kCentre);
        std::vector<cascade::core::HostImage> shown;
        offerGray2x2(2, 7);
        r.pollImages(shown);
        CHECK(shown.size() == 2u);
        CHECK(at(shown, 0).width == 2u);
        CHECK(at(shown, 1).width == 2u);
        const std::uint64_t revOne = at(shown, 0).revision;
        g_img.offer = 0;  // nothing new from now on: whatever is shown is carried
        r.stopPlugin("pic-two-1.0.0.dll");
        r.pollImages(shown);
        CHECK(shown.size() == 1u);
        CHECK(at(shown, 0).plugin == "PicOne");
        CHECK(at(shown, 0).width == 2u);          // THE PICTURE WAS KEPT
        CHECK(at(shown, 0).pixels.size() == 4u);
        CHECK(at(shown, 0).revision == revOne);
        // The plugin started again begins with no picture of its own.
        CHECK(r.startPlugin(two));
        r.pollImages(shown);
        CHECK(shown.size() == 2u);
        CHECK(at(shown, 0).plugin == "PicOne");
        CHECK(at(shown, 0).width == 2u);
        CHECK(at(shown, 1).plugin == "PicTwo");
        CHECK(at(shown, 1).width == 0u);
    }

    // A picture click reaches only its live producer, at valid native pixels.
    {
        resetImg();
        static std::vector<std::pair<uint32_t, uint32_t>> presses;
        presses.clear();
        const CascadeImageInputApi input{sizeof(CascadeImageInputApi), [](uint32_t x, uint32_t y) {
            presses.emplace_back(x, y);
        }};
        const auto api = makeImgApi(CASCADE_INPUT_AUDIO, 0.0, false);
        auto plugin = makeImgPlugin("Clickable", &api);
        plugin.path = "C:/plugins/clickable-1.0.0.dll";
        plugin.imageInput = &input;
        PluginRunner runner;
        runner.rebuild({plugin}, 48000, kIqRate, kCentre);
        CHECK(!runner.imagePress("Clickable", 0, 0)); // no picture yet
        std::vector<cascade::core::HostImage> shown;
        offerGray2x2(2, 7);
        runner.pollImages(shown);
        CHECK(runner.imagePress("Clickable", 1, 1));
        CHECK((presses == std::vector<std::pair<uint32_t, uint32_t>>{{1, 1}}));
        CHECK(!runner.imagePress("Other", 1, 1));
        CHECK(!runner.imagePress("Clickable", 2, 1));
        CHECK(!runner.imagePress("Clickable", 1, 2));
        g_img.offer = -1;
        runner.pollImages(shown);
        CHECK(!runner.imagePress("Clickable", 0, 0)); // retained failed picture is inert
        runner.stopPlugin("clickable-1.0.0.dll");
        CHECK(!runner.imagePress("Clickable", 0, 0));
        CHECK(presses.size() == 1);
        runner.startPlugin(plugin);
        CHECK(!runner.imagePress("Clickable", 0, 0)); // restarted session has no picture
        plugin.imageInput = nullptr;
        runner.rebuild({plugin}, 48000, kIqRate, kCentre);
        offerGray2x2(2, 8);
        runner.pollImages(shown);
        CHECK(!runner.imagePress("Clickable", 0, 0)); // old modules remain read-only
    }
    return testSummary("test_plugin_runner");
}
