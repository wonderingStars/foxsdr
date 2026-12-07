// Tests for sink/audio_out.hpp.
//
// Two layers, matching the module's design:
//   1. pullBlock() headless — the exact code the PortAudio callback runs
//      (priming, ring pull, volume scaling, starvation zero-fill + underrun
//      count) is exercised without any device, against expectations computed
//      in-test.
//   2. The real machine surface — device enumeration and an actual
//      open/write/close round trip on the system default output device.
//      This machine has audio, so failures are asserted loudly (with the
//      PortAudio error text), never silently skipped.
//
// PRIMING. A fresh AudioOut starts unprimed, and pullBlock plays silence
// (uncounted) until the ring holds AudioOut::kPrimeFrames. Most of the tests
// below are not ABOUT that mechanic — they are about volume, ordering,
// starvation accounting once the ring IS primed — so they call
// primeAndDrain() first to reach "primed, empty ring" without re-deriving
// priming in every one of them. Priming itself gets its own tests, grouped
// together, further down.
//
// Volume checks use exact float equality on purpose: the test computes
// sample * volume with the same single multiplication the implementation
// performs, so the results must be bit-identical — a tolerance would only
// mask a wrong-operation bug.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "sink/audio_out.hpp"

#include <portaudio.h>  // failure diagnostics + cross-checking isDefault

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "audio_stream_stand_in.hpp"
#include "test_check.hpp"

using cascade::sink::AudioDevice;
using cascade::sink::AudioOut;
using cascade::sink::openRequestUsable;
using cascade::sink::usableSuggestedLatency;

namespace {

// Fixed-seed LCG (Numerical Recipes constants) — deterministic sample data
// in [-1, 1), no <random>.
std::uint32_t g_lcg = 0x13572468u;
float nextSample() {
    g_lcg = g_lcg * 1664525u + 1013904223u;
    return static_cast<float>(g_lcg >> 8) * (2.0f / 16777216.0f) - 1.0f;
}

// Gets a fresh AudioOut from "never fed" to "primed, ring empty" in one
// shot: write a throwaway block sized to reach kPrimeFrames, then drain
// exactly that much in a single pullBlock call. The call that crosses the
// threshold is defined (see pullBlock's own comment) to play for real on the
// same callback, so this one read empties the ring again — the object comes
// back primed with nothing queued, ready for a test to write its OWN data
// and measure real playback without also having to prove priming works.
void primeAndDrain(AudioOut& ao, int channels) {
    const std::size_t chan = channels == 2 ? 2 : 1;
    std::vector<float> pad(AudioOut::kPrimeFrames * chan, 0.0f);
    CHECK(ao.write(pad.data(), pad.size()) == pad.size());
    std::vector<float> junk(pad.size());
    CHECK(AudioOut::pullBlock(&ao, junk.data(), AudioOut::kPrimeFrames) == pad.size());
}

// On an open(-1, ...) failure, re-derive the reason straight from PortAudio
// so the ctest log shows WHY (no default device? init failure? open error?).
void printOpenFailureDiagnostics(double sampleRateHz) {
    const PaError initErr = Pa_Initialize();
    if (initErr != paNoError) {
        std::printf("diag: Pa_Initialize failed: %s\n", Pa_GetErrorText(initErr));
        return;
    }
    const PaDeviceIndex def = Pa_GetDefaultOutputDevice();
    if (def == paNoDevice) {
        std::printf("diag: Pa_GetDefaultOutputDevice() == paNoDevice "
                    "(no default output device on this machine)\n");
    } else {
        const PaDeviceInfo* info = Pa_GetDeviceInfo(def);
        PaStreamParameters out{};
        out.device = def;
        out.channelCount = 1;
        out.sampleFormat = paFloat32;
        out.suggestedLatency =
            info != nullptr ? info->defaultLowOutputLatency : 0.0;
        PaStream* s = nullptr;
        const PaError err = Pa_OpenStream(&s, nullptr, &out, sampleRateHz, 0,
                                          paNoFlag, nullptr, nullptr);
        if (err == paNoError) {
            Pa_CloseStream(s);
            std::printf("diag: default device %d (%s) opens blocking-mode fine "
                        "— failure is in AudioOut::open itself\n",
                        static_cast<int>(def),
                        info != nullptr && info->name != nullptr ? info->name : "?");
        } else {
            std::printf("diag: Pa_OpenStream on default device %d failed: %s\n",
                        static_cast<int>(def), Pa_GetErrorText(err));
        }
    }
    Pa_Terminate();
}

}  // namespace

int main() {
    // THE REAL CALLBACK IS THE SUBJECT, so the null sound output (tests/silent_audio.hpp) is off here. Nothing but zeros is ever written to a stream that is open.
    foxsdrTestUsesRealSoundOutput("the real default device, to which only zeros are written");

    // --- pullBlock: exact volume scaling and FIFO order, headless -----------
    {
        AudioOut ao;
        primeAndDrain(ao, 1);  // this test is about volume/order, not priming
        float src[64];
        for (float& s : src) { s = nextSample(); }
        CHECK(ao.write(src, 64) == 64u);

        // Two pulls at different volumes: the volume must be read per call
        // (a slider move mid-stream affects the very next callback), and the
        // ring must hand back the same order it was fed.
        float dst[32];
        ao.setVolume(0.5f);
        CHECK(AudioOut::pullBlock(&ao, dst, 32) == 32u);
        for (int i = 0; i < 32; ++i) { CHECK(dst[i] == src[i] * 0.5f); }

        ao.setVolume(0.3f);  // non-dyadic: still bit-exact, same single multiply
        CHECK(AudioOut::pullBlock(&ao, dst, 32) == 32u);
        for (int i = 0; i < 32; ++i) { CHECK(dst[i] == src[32 + i] * 0.3f); }

        CHECK(ao.underruns() == 0u);  // both pulls were fully served
    }

    // --- pullBlock: unity and zero volume are exact end points --------------
    {
        AudioOut ao;
        primeAndDrain(ao, 1);
        float src[16];
        for (float& s : src) { s = nextSample(); }

        CHECK(ao.write(src, 16) == 16u);
        ao.setVolume(1.0f);
        float dst[16];
        CHECK(AudioOut::pullBlock(&ao, dst, 16) == 16u);
        for (int i = 0; i < 16; ++i) { CHECK(dst[i] == src[i]); }  // pass-through

        CHECK(ao.write(src, 16) == 16u);
        ao.setVolume(0.0f);
        CHECK(AudioOut::pullBlock(&ao, dst, 16) == 16u);
        for (int i = 0; i < 16; ++i) { CHECK(dst[i] == 0.0f); }  // muted
    }

    // --- setVolume clamps to [0, 1] (and NaN mutes rather than poisons) -----
    {
        AudioOut ao;
        primeAndDrain(ao, 1);
        const float s = 0.625f;  // dyadic: survives any [0,1] multiply exactly
        float d = 0.0f;

        ao.setVolume(2.0f);  // above range → clamps to unity
        CHECK(ao.write(&s, 1) == 1u);
        CHECK(AudioOut::pullBlock(&ao, &d, 1) == 1u);
        CHECK(d == s);

        ao.setVolume(-3.0f);  // below range → clamps to silence
        CHECK(ao.write(&s, 1) == 1u);
        CHECK(AudioOut::pullBlock(&ao, &d, 1) == 1u);
        CHECK(d == 0.0f);

        ao.setVolume(std::nanf(""));  // NaN → silence, not NaN output
        CHECK(ao.write(&s, 1) == 1u);
        CHECK(AudioOut::pullBlock(&ao, &d, 1) == 1u);
        CHECK(d == 0.0f);
    }

    // --- pullBlock: a starvation counts ONE event and unprimes --------------
    {
        AudioOut ao;
        primeAndDrain(ao, 1);  // primed, ring empty
        ao.setVolume(1.0f);
        float dst[64];
        for (float& d : dst) { d = 123.0f; }  // sentinel = stale device buffer

        // Primed, ring empty: EVERY sample silenced, one underrun charged,
        // and the latch drops back to unprimed (see pullBlock's own comment
        // for why: a ring that just ran dry should get one short silent gap
        // to rebuild its lead, not keep stuttering while it does).
        CHECK(AudioOut::pullBlock(&ao, dst, 64) == 0u);
        for (int i = 0; i < 64; ++i) { CHECK(dst[i] == 0.0f); }
        CHECK(ao.underruns() == 1u);

        // THE POINT OF UNPRIMING. The ring is still empty and nothing has
        // been written, so these next calls run the UNPRIMED silent path —
        // silence, but NOT a second and third underrun. A stutter costs one
        // event, not one per callback until the producer catches up.
        CHECK(AudioOut::pullBlock(&ao, dst, 64) == 0u);
        CHECK(AudioOut::pullBlock(&ao, dst, 64) == 0u);
        CHECK(ao.underruns() == 1u);
        CHECK(ao.primingCallbacks() >= 2u);  // those two were priming callbacks

        // A zero-length request still cannot add an underrun.
        CHECK(AudioOut::pullBlock(&ao, dst, 0) == 0u);
        CHECK(ao.underruns() == 1u);
    }

    // --- pullBlock: partial fill boundary, then refilling past the prime ----
    {
        AudioOut ao;
        primeAndDrain(ao, 1);  // primed, ring empty
        ao.setVolume(0.5f);
        float src[10];
        for (float& s : src) { s = nextSample(); }
        CHECK(ao.write(src, 10) == 10u);

        float dst[16];
        for (float& d : dst) { d = 123.0f; }
        // Primed with only 10 real samples queued: ask for 16, the 10 real
        // samples arrive scaled, the 6-sample tail is silence, ONE underrun —
        // and (new) the latch drops back to unprimed, same as the dedicated
        // starvation test above.
        CHECK(AudioOut::pullBlock(&ao, dst, 16) == 10u);
        for (int i = 0; i < 10; ++i) { CHECK(dst[i] == src[i] * 0.5f); }
        for (int i = 10; i < 16; ++i) { CHECK(dst[i] == 0.0f); }
        CHECK(ao.underruns() == 1u);

        // A SMALL top-up is not enough to resume on its own: unprimed now
        // means the FULL lead is required again, not merely "enough for the
        // next callback". This is the part of the mechanic that actually
        // stops a marginal producer from stuttering forever — a small write
        // that arrives just as the previous callback starved must not
        // immediately hand back real (and possibly still-too-thin) audio.
        CHECK(ao.write(src, 8) == 8u);
        CHECK(AudioOut::pullBlock(&ao, dst, 8) == 0u);  // still short: silence
        CHECK(ao.underruns() == 1u);                    // not a second underrun

        // Refilling PAST the prime resumes real playback, and the resuming
        // callback plays — exactly as priming from a cold start does. Top up
        // with silence so the ring reaches kPrimeFrames; the 8 real samples
        // already queued sit at the FRONT (FIFO), so the resuming callback
        // reads them first, in order, still scaled.
        std::vector<float> pad(AudioOut::kPrimeFrames - 8, 0.0f);
        CHECK(ao.write(pad.data(), pad.size()) == pad.size());
        CHECK(AudioOut::pullBlock(&ao, dst, 8) == 8u);
        for (int i = 0; i < 8; ++i) { CHECK(dst[i] == src[i] * 0.5f); }
        CHECK(ao.underruns() == 1u);  // resumed cleanly, no new underrun
    }

    // --- priming: the full sequence from the defect write-up ----------------
    // Cold start, short of the lead (silent, uncounted), topped up past it
    // (the crossing callback plays for real), then drained all the way to a
    // genuine starvation — exercising kPrimeFrames, primingCallbacks() and
    // ringFrames() together against exact numbers rather than a helper.
    {
        AudioOut ao;
        ao.setVolume(1.0f);
        std::vector<float> chunk(1000);
        for (float& s : chunk) { s = nextSample(); }
        CHECK(ao.write(chunk.data(), chunk.size()) == chunk.size());
        CHECK(ao.ringFrames() == 1000u);

        // 1000 < kPrimeFrames (5760): silent, and NOT an underrun — but it IS
        // a priming callback.
        float dst[480];
        for (float& d : dst) { d = 123.0f; }
        const std::uint64_t primingBefore = ao.primingCallbacks();
        CHECK(AudioOut::pullBlock(&ao, dst, 480) == 0u);
        for (float d : dst) { CHECK(d == 0.0f); }
        CHECK(ao.underruns() == 0u);
        CHECK(ao.primingCallbacks() == primingBefore + 1);
        // Nothing was consumed by the silent callback: the 1000 real samples
        // are still queued, untouched, at the front.
        CHECK(ao.ringFrames() == 1000u);

        // Top up past the threshold (1000 + 5000 = 6000 >= 5760): the NEXT
        // callback is the one that crosses it, and plays for real.
        std::vector<float> more(5000);
        for (float& s : more) { s = nextSample(); }
        CHECK(ao.write(more.data(), more.size()) == more.size());
        CHECK(ao.ringFrames() == 6000u);

        float playDst[200];
        CHECK(AudioOut::pullBlock(&ao, playDst, 200) == 200u);
        for (int i = 0; i < 200; ++i) { CHECK(playDst[i] == chunk[static_cast<std::size_t>(i)]); }
        CHECK(ao.underruns() == 0u);
        CHECK(ao.ringFrames() == 6000u - 200u);

        // Drain the rest until the ring runs dry: the one callback that
        // straddles empty is the single starvation this sequence produces.
        std::size_t remaining = 6000 - 200;
        float drainDst[997];
        bool starved = false;
        for (int iter = 0; iter < 100 && !starved; ++iter) {
            const std::size_t got = AudioOut::pullBlock(&ao, drainDst, 997);
            if (got < 997u) { starved = true; }
            remaining -= got;
        }
        CHECK(starved);
        CHECK(remaining == 0u);
        CHECK(ao.underruns() == 1u);
        CHECK(ao.ringFrames() == 0u);
    }

    // --- THE LEAD IS A RUNTIME VALUE (0.99.73) -------------------------------
    // The 12CF report: a slow computer starved 110 to 126 callbacks a minute at
    // the fixed 120 ms lead. The sink's lead is now held per instance and read
    // by the callback, so the application can deepen it. Every assertion below
    // is written to fail on the OLD constant: each fills the ring to a level
    // that clears 120 ms and does NOT clear the lead under test.
    {
        // A new sink starts where it always did, and its matcher's target is the
        // lead plus 40 ms: today's 120 -> 160.
        AudioOut ao;
        CHECK(ao.leadFrames() == AudioOut::kPrimeFrames);
        CHECK(ao.leadFrames() == 5760u);
        CHECK(ao.targetFrames() == 7680u);

        // setLeadFrames takes effect on the object and the target follows it.
        ao.setLeadFrames(11520);   // 240 ms
        CHECK(ao.leadFrames() == 11520u);
        CHECK(ao.targetFrames() == 11520u + 1920u);   // 280 ms
        // Clamped to what the ring can hold: never below the default, never above 960 ms.
        ao.setLeadFrames(0);
        CHECK(ao.leadFrames() == AudioOut::kPrimeFrames);
        ao.setLeadFrames(1);
        CHECK(ao.leadFrames() == AudioOut::kPrimeFrames);
        ao.setLeadFrames(std::size_t{1} << 40);
        CHECK(ao.leadFrames() == AudioOut::kMaxLeadFrames);
        CHECK(ao.leadFrames() == 46080u);
        ao.setLeadFrames(46080);
        CHECK(ao.leadFrames() == 46080u);
    }
    {
        // PRIME AT 240 AFTER A RAISE. 6000 frames is more than the old constant
        // (5760) and less than the lead (11520): the callback must stay silent,
        // uncounted, and keep what is queued.
        AudioOut ao;
        ao.setVolume(1.0f);
        ao.setLeadFrames(11520);
        std::vector<float> chunk(6000);
        for (float& s : chunk) { s = nextSample(); }
        CHECK(ao.write(chunk.data(), chunk.size()) == chunk.size());
        float dst[480];
        for (float& d : dst) { d = 123.0f; }
        CHECK(AudioOut::pullBlock(&ao, dst, 480) == 0u);          // still priming
        for (float d : dst) { CHECK(d == 0.0f); }
        CHECK(!ao.primed());
        CHECK(ao.underruns() == 0u);
        CHECK(ao.ringFrames() == 6000u);                          // nothing consumed
        // One frame short of the lead is still short...
        std::vector<float> more(11519 - 6000);
        for (float& s : more) { s = nextSample(); }
        CHECK(ao.write(more.data(), more.size()) == more.size());
        CHECK(ao.ringFrames() == 11519u);
        CHECK(AudioOut::pullBlock(&ao, dst, 480) == 0u);
        CHECK(!ao.primed());
        // ...and the frame that makes 11520 primes it: THAT callback plays, from the front.
        const float last = nextSample();
        CHECK(ao.write(&last, 1) == 1u);
        CHECK(AudioOut::pullBlock(&ao, dst, 480) == 480u);
        CHECK(ao.primed());
        for (int i = 0; i < 480; ++i) { CHECK(dst[i] == chunk[static_cast<std::size_t>(i)]); }
        CHECK(ao.underruns() == 0u);
    }
    {
        // RE-PRIME AFTER AN UNDERRUN USES THE NEW LEAD, and a ring that is already
        // playing is not stopped by the raise.
        AudioOut ao;
        ao.setVolume(1.0f);
        primeAndDrain(ao, 1);                 // primed at the default lead, ring empty
        std::vector<float> chunk(3000);
        for (float& s : chunk) { s = nextSample(); }
        CHECK(ao.write(chunk.data(), chunk.size()) == chunk.size());
        ao.setLeadFrames(11520);              // raised WHILE PLAYING
        CHECK(ao.primed());                   // the raise does not stop it
        float dst[480];
        CHECK(AudioOut::pullBlock(&ao, dst, 480) == 480u);        // and it still plays
        CHECK(ao.underruns() == 0u);
        // Now starve it: 2520 frames are queued, 3000 are asked for.
        float big[3000];
        CHECK(AudioOut::pullBlock(&ao, big, 3000) == 2520u);
        CHECK(ao.underruns() == 1u);
        CHECK(!ao.primed());                  // back to priming...
        // ...and priming now needs the NEW lead: 8000 frames clear the old 5760
        // and not the 11520.
        std::vector<float> refill(8000, 0.25f);
        CHECK(ao.write(refill.data(), refill.size()) == refill.size());
        CHECK(AudioOut::pullBlock(&ao, dst, 480) == 0u);
        CHECK(!ao.primed());
        CHECK(ao.underruns() == 1u);          // priming is not a second underrun
        std::vector<float> rest(11520 - 8000, 0.25f);
        CHECK(ao.write(rest.data(), rest.size()) == rest.size());
        CHECK(AudioOut::pullBlock(&ao, dst, 480) == 480u);
        CHECK(ao.primed());
        CHECK(ao.underruns() == 1u);
    }
    {
        // THE RING HOLDS THE DEEPEST LEAD AND THE MATCHER'S MARGIN WITHOUT A RESIZE
        // (mono here; the stereo case is below, with a real open): 960 ms plus 40 ms.
        AudioOut ao;
        ao.setLeadFrames(AudioOut::kMaxLeadFrames);
        const std::size_t want = ao.targetFrames();               // 48000 frames
        CHECK(want == 48000u);
        std::vector<float> fill(want, 0.1f);
        CHECK(ao.write(fill.data(), fill.size()) == fill.size());
        CHECK(ao.ringFrames() == want);
        float dst[480];
        ao.setVolume(1.0f);
        CHECK(AudioOut::pullBlock(&ao, dst, 480) == 480u);        // primed at 960 ms
        CHECK(ao.primed());
    }
    {
        // A lower lead drops the OLDEST queued sound in the callback, down to
        // the new target. The first played sample must come from the newest
        // 160 ms, rather than the 960 ms backlog left by the old setting.
        AudioOut ao;
        ao.setVolume(1.0f);
        ao.setLeadFrames(AudioOut::kMaxLeadFrames);
        std::vector<float> old(48000);
        for (std::size_t i = 0; i < old.size(); ++i) { old[i] = static_cast<float>(i); }
        CHECK(ao.write(old.data(), old.size()) == old.size());
        float first[480];
        CHECK(AudioOut::pullBlock(&ao, first, 480) == 480u);
        CHECK(ao.ringFrames() == 47520u);
        const std::uint64_t primingBefore = ao.primingCallbacks();
        ao.setLeadFrames(AudioOut::kPrimeFrames);
        CHECK(ao.ringFrames() == 47520u);  // setter is not a competing ring reader
        float fresh[480];
        CHECK(AudioOut::pullBlock(&ao, fresh, 480) == 480u);
        CHECK(fresh[0] == 40320.0f);
        CHECK(fresh[479] == 40799.0f);
        CHECK(ao.ringFrames() == 7200u);  // 160 ms target less this 10 ms callback
        CHECK(ao.primingCallbacks() == primingBefore + 1);
        CHECK(ao.primed());
        CHECK(ao.underruns() == 0u);
    }
    {
        // Lowering a setting with less than the new target already queued
        // must preserve every sample and keep continuous playback.
        AudioOut ao;
        ao.setVolume(1.0f);
        primeAndDrain(ao, 1);
        ao.setLeadFrames(11520);
        std::vector<float> queued(7000);
        for (std::size_t i = 0; i < queued.size(); ++i) { queued[i] = static_cast<float>(i); }
        CHECK(ao.write(queued.data(), queued.size()) == queued.size());
        const std::uint64_t primingBefore = ao.primingCallbacks();
        ao.setLeadFrames(AudioOut::kPrimeFrames);
        float dst[480];
        CHECK(AudioOut::pullBlock(&ao, dst, 480) == 480u);
        CHECK(dst[0] == 0.0f);
        CHECK(dst[479] == 479.0f);
        CHECK(ao.ringFrames() == 6520u);
        CHECK(ao.primingCallbacks() == primingBefore);
        CHECK(ao.primed());
    }

    // --- ringFrames() / ringCapacityFrames(): mono, then stereo after open --
    {
        AudioOut ao;
        CHECK(ao.ringCapacityFrames() == (std::size_t{1} << 17));  // mono: 131072 (2.73 s)
        CHECK(ao.ringFrames() == 0u);
        float one = 0.25f;
        CHECK(ao.write(&one, 1) == 1u);
        CHECK(ao.ringFrames() == 1u);

        // A real open()'s own drain empties the ring first (see AudioOut::
        // open's comment), so this checks the CAPACITY figure, which is what
        // changes with the layout — 131072 samples is 65536 stereo FRAMES
        // (1.37 s), half the mono figure because a frame costs two samples.
        // (It was 1 << 15 samples until 0.99.73: 16384 stereo frames, 341 ms.)
        const bool ok = ao.open(-1, 48000.0, 2);
        CHECK(ok);
        if (ok) {
            ao.close();
            CHECK(ao.channels() == 2);
            CHECK(ao.ringCapacityFrames() == (std::size_t{1} << 16));  // stereo: 65536

            // THE DEEPEST LEAD FITS IN STEREO, with the matcher's 40 ms and 365 ms to
            // spare: 960 ms is 46080 frames, the target 48000 of the 65536. The old
            // 16384-frame ring could not have held it.
            ao.setLeadFrames(AudioOut::kMaxLeadFrames);
            std::vector<float> frames(2 * 48000);   // the deepest target, whatever the sink says
            for (std::size_t i = 0; i < 48000; ++i) {
                frames[2 * i] = 0.1f;
                frames[2 * i + 1] = 0.2f;
            }
            // The lead is counted in FRAMES, not samples: one frame short of 46080 is
            // silent, and the frame that completes it primes - in stereo as in mono.
            ao.setVolume(1.0f);
            float dst2[960];
            CHECK(ao.writeStereo(frames.data(), 46079) == 46079u);
            CHECK(AudioOut::pullBlock(&ao, dst2, 480) == 0u);
            CHECK(!ao.primed());
            // ...and the rest of the target (48000 frames in all) still fits.
            CHECK(ao.targetFrames() == 48000u);
            CHECK(ao.writeStereo(frames.data(), 48000 - 46079) == 48000u - 46079u);
            CHECK(ao.ringFrames() == 48000u);
            CHECK(AudioOut::pullBlock(&ao, dst2, 480) == 960u);   // 480 frames = 960 samples
            CHECK(ao.primed());
            ao.setLeadFrames(AudioOut::kPrimeFrames);
            CHECK(AudioOut::pullBlock(&ao, dst2, 480) == 960u);
            CHECK(ao.ringFrames() == 7200u);
            for (std::size_t i = 0; i < 480; ++i) {
                CHECK(dst2[2 * i] == 0.1f);
                CHECK(dst2[2 * i + 1] == 0.2f);
            }
        } else {
            printOpenFailureDiagnostics(48000.0);
        }
    }

    // --- write() is bounded (non-blocking) and loses nothing it accepted -----
    {
        AudioOut ao;
        ao.setVolume(1.0f);
        // Feed an integer staircase until the ring refuses a full chunk. All
        // values stay below 2^24 so their float representation is exact.
        std::vector<float> chunk(1024);
        std::size_t totalWritten = 0;
        bool sawPartial = false;
        for (int iter = 0; iter < 1000000 && !sawPartial; ++iter) {
            for (std::size_t i = 0; i < chunk.size(); ++i) {
                chunk[i] = static_cast<float>(totalWritten + i);
            }
            const std::size_t acc = ao.write(chunk.data(), chunk.size());
            totalWritten += acc;
            if (acc < chunk.size()) { sawPartial = true; }
        }
        CHECK(sawPartial);        // a ring, not an unbounded queue
        CHECK(totalWritten > 0u);
        CHECK(totalWritten < (std::size_t{1} << 24));  // float-exact staircase

        // Drain in a co-prime chunk size: every accepted sample must come
        // back exactly once, in order.
        float dst[997];
        std::size_t totalRead = 0;
        bool orderOk = true;
        for (int iter = 0; iter < 1000000; ++iter) {
            const std::size_t got = AudioOut::pullBlock(&ao, dst, 997);
            if (got == 0u) { break; }
            for (std::size_t i = 0; i < got; ++i) {
                if (dst[i] != static_cast<float>(totalRead + i)) { orderOk = false; }
            }
            totalRead += got;
        }
        CHECK(orderOk);
        CHECK(totalRead == totalWritten);  // conservation: no loss, no invention
    }

    // --- listOutputDevices: sane on this machine -----------------------------
    {
        AudioOut ao;
        const std::vector<AudioDevice> devices = ao.listOutputDevices();
        std::printf("output devices: %zu\n", devices.size());
        for (const AudioDevice& d : devices) {
            std::printf("  [%d] %s%s\n", d.index, d.name.c_str(),
                        d.isDefault ? "  (default)" : "");
        }
        CHECK(!devices.empty());  // this machine has audio hardware

        std::size_t namedCount = 0;
        std::size_t defaultCount = 0;
        for (const AudioDevice& d : devices) {
            CHECK(d.index >= 0);
            if (!d.name.empty()) { ++namedCount; }
            if (d.isDefault) { ++defaultCount; }
        }
        CHECK(namedCount >= 1u);
        // The default flag must mark exactly the device PortAudio reports.
        CHECK(defaultCount == 1u);
    }

    // --- Real default device: open → write 0.25 s → close --------------------
    {
        AudioOut ao;
        const bool ok = ao.open(-1, 48000.0);
        CHECK(ok);  // machine has audio: a failure here is a real failure
        if (!ok) {
            printOpenFailureDiagnostics(48000.0);
        } else {
            CHECK(ao.running());

            const std::uint64_t before = ao.underruns();
            // 0.25 s of silence at 48 kHz; the ring (32k+) is empty, so the
            // whole block must be accepted in one call.
            std::vector<float> zeros(12000, 0.0f);
            CHECK(ao.write(zeros.data(), zeros.size()) == zeros.size());

            // Proof the REAL callback is pulling: once the device drains the
            // ring it starves and the underrun counter must advance past the
            // pre-write snapshot. Single-threaded poll, deadline-bounded at
            // 15 s (well under the 120 s ctest cap); normal machines take
            // ~0.3 s. No second thread exists, so no abort flag is needed.
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(15);
            bool callbackRan = false;
            while (std::chrono::steady_clock::now() < deadline) {
                if (ao.underruns() > before) {
                    callbackRan = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            CHECK(callbackRan);

            ao.close();
            CHECK(!ao.running());
            ao.close();  // double close is safe
            CHECK(!ao.running());
        }
    }

    // --- close-without-open, and open() failure paths ------------------------
    {
        AudioOut ao;
        ao.close();  // never opened: must be a no-op, not a crash
        CHECK(!ao.running());
        CHECK(!ao.open(1 << 20, 48000.0));  // absurd device index refused
        CHECK(!ao.running());
        CHECK(!ao.open(-1, -48000.0));      // nonsense sample rate refused
        CHECK(!ao.running());
        CHECK(ao.channels() == 1);          // default layout until an open wins
        CHECK(!ao.open(-1, 48000.0, 3));    // only 1 and 2 are layouts
        CHECK(!ao.open(-1, 48000.0, 0));
        CHECK(ao.channels() == 1);          // a refused open changes nothing
    }

    // --- A request the host API's integer arithmetic must never see ----------
    // THE FIELD REPORT: 0.99.81 on Linux took SIGFPE inside PortAudio's ALSA
    // backend (PaAlsaStreamComponent_DetermineFramesPerBuffer) from this very
    // open(). The division itself is in the vendored library and is guarded
    // there (third_party/portaudio/FOXSDR-PATCHES.md, alsa-zero-periods; held by
    // test_portaudio_alsa_periods); what is guarded HERE is the part this code
    // owns: a rate or latency that is not a usable number is refused before
    // Pa_OpenStream, through the same refusal path as any other unusable
    // request, and leaves the object closed. Under the old `rate > 0` test
    // infinity and anything from 2^32 up went on to the host API; zero,
    // negatives and NaN were already refused and stay pinned here.
    {
        const double inf = std::numeric_limits<double>::infinity();
        const double nan = std::numeric_limits<double>::quiet_NaN();
        CHECK(!openRequestUsable(0.0, 1));
        CHECK(!openRequestUsable(-48000.0, 1));
        CHECK(!openRequestUsable(nan, 1));
        CHECK(!openRequestUsable(inf, 1));
        CHECK(!openRequestUsable(-inf, 1));
        CHECK(!openRequestUsable(4294967295.0, 1));  // ALSA's unsigned int limit
        CHECK(!openRequestUsable(1e300, 2));
        CHECK(!openRequestUsable(48000.0, 0));
        CHECK(!openRequestUsable(48000.0, 3));
        CHECK(!openRequestUsable(48000.0, -1));
        CHECK(openRequestUsable(8000.0, 1));          // the ends of what is real
        CHECK(openRequestUsable(48000.0, 1));
        CHECK(openRequestUsable(48000.0, 2));
        CHECK(openRequestUsable(768000.0, 2));

        CHECK(usableSuggestedLatency(0.0) == 0.0);    // "as low as you can" is legitimate
        CHECK(usableSuggestedLatency(0.009) == 0.009);
        CHECK(usableSuggestedLatency(10.0) == 10.0);
        CHECK(usableSuggestedLatency(nan) == 0.1);
        CHECK(usableSuggestedLatency(inf) == 0.1);
        CHECK(usableSuggestedLatency(-0.5) == 0.1);
        CHECK(usableSuggestedLatency(10.5) == 0.1);

        // End to end through open(): refused, still closed, still the default
        // layout, and no device is touched (the checks come first, so this
        // holds on a machine with no sound card too).
        AudioOut ao;
        CHECK(!ao.open(-1, nan, 1));
        CHECK(!ao.open(-1, inf, 1));
        CHECK(!ao.open(-1, 4294967296.0, 2));
        CHECK(!ao.open(-1, 1e300, 1));
        CHECK(!ao.running());
        CHECK(!ao.everOpened());
        CHECK(ao.channels() == 1);
    }

    // --- Stereo: real two-channel open, then the callback core headless -----
    // The device is opened for real (this machine has audio) and CLOSED
    // again before pullBlock is exercised: channels() survives the close by
    // contract, so the callback path can be measured deterministically with
    // no PortAudio thread racing the ring for samples.
    {
        AudioOut ao;
        const bool ok = ao.open(-1, 48000.0, 2);
        CHECK(ok);
        if (!ok) {
            printOpenFailureDiagnostics(48000.0);
        } else {
            CHECK(ao.running());
            CHECK(ao.channels() == 2);
            ao.close();
            CHECK(!ao.running());
            CHECK(ao.channels() == 2);  // layout of the ring, not of the stream

            // Nothing was ever WRITTEN before close(), so the ring cannot
            // have reached kPrimeFrames no matter how many real callbacks ran
            // in the open/close window — it is guaranteed unprimed here.
            // Prime it deterministically (see primeAndDrain) so the real
            // subject of this block — pullBlock's playback/starvation
            // accounting — is measured from "primed, empty" rather than
            // hitting the silent unprimed path on the first small write below.
            primeAndDrain(ao, 2);
            CHECK(ao.ringFrames() == 0u);  // ringFrames() in STEREO frames, not samples

            // Baseline, because the open above was REAL: between open and
            // close the device callback ran against a still-empty ring and
            // legitimately counted starvation. Windows happened not to fire a
            // callback in that window and Linux does, which made an absolute
            // count a property of the audio backend rather than of the code
            // under test. What this block actually asserts is pullBlock's own
            // starvation accounting, so it measures the DELTA from here.
            const std::uint64_t base = ao.underruns();

            // writeStereo takes FRAMES and pullBlock takes FRAMES; the
            // samples in between are interleaved L,R and must come back in
            // exactly that order with one volume applied to both channels.
            float frames[64];  // 32 frames
            for (int i = 0; i < 32; ++i) {
                frames[2 * i] = nextSample();
                frames[2 * i + 1] = nextSample();
            }
            CHECK(ao.writeStereo(frames, 32) == 32u);
            CHECK(ao.ringFrames() == 32u);  // 32 FRAMES (64 samples) queued

            ao.setVolume(0.5f);
            float dst[64];
            for (float& d : dst) { d = 123.0f; }
            // 16 frames requested -> 32 samples pulled.
            CHECK(AudioOut::pullBlock(&ao, dst, 16) == 32u);
            for (int i = 0; i < 32; ++i) { CHECK(dst[i] == frames[i] * 0.5f); }
            CHECK(ao.underruns() - base == 0u);
            CHECK(ao.ringFrames() == 16u);  // 16 frames consumed, 16 remain

            // Starvation covers BOTH channels of every unfilled frame and
            // still counts one event: 16 frames left in the ring, 24 asked
            // for, so 32 samples arrive and the remaining 16 are silence.
            for (float& d : dst) { d = 123.0f; }
            CHECK(AudioOut::pullBlock(&ao, dst, 24) == 32u);
            for (int i = 0; i < 32; ++i) { CHECK(dst[i] == frames[32 + i] * 0.5f); }
            for (int i = 32; i < 48; ++i) { CHECK(dst[i] == 0.0f); }
            CHECK(ao.underruns() - base == 1u);

            // The channel pair is never split: with an odd number of samples
            // of room left, writeStereo must refuse the straddling frame
            // rather than shift every later sample by one (which would swap
            // L and R for the rest of the session).
            AudioOut fill;
            CHECK(fill.open(-1, 48000.0, 2));
            fill.close();
            std::vector<float> block(4096, 0.25f);
            std::size_t framesIn = 0;
            for (int iter = 0; iter < 100000; ++iter) {
                const std::size_t took = fill.writeStereo(block.data(), 2048);
                framesIn += took;
                if (took < 2048u) { break; }
            }
            CHECK(framesIn > 0u);
            // Every accepted frame is whole, so the drain sees an even sample
            // count and each frame reads back as the pair it was written as.
            std::vector<float> out(4096, 0.0f);
            std::size_t framesOut = 0;
            bool pairsOk = true;
            fill.setVolume(1.0f);
            for (int iter = 0; iter < 100000; ++iter) {
                const std::size_t got = AudioOut::pullBlock(&fill, out.data(), 2048);
                if (got == 0u) { break; }
                if (got % 2u != 0u) { pairsOk = false; }
                framesOut += got / 2u;
            }
            CHECK(pairsOk);
            CHECK(framesOut == framesIn);  // conservation, in whole frames
        }
    }

    // -----------------------------------------------------------------------
    // Output-stream liveness and recovery identity.
    //
    // The bug these guard against was reported as "the radio keeps going
    // silent": the sink is opened once at construction, a USB audio device
    // re-enumerates, its PortAudio stream dies, and NOTHING in the app ever
    // asks again. Spectrum, waterfall and squelch all stay live because they
    // are upstream of the sink, so the receiver looks perfect while the user
    // hears nothing, and the underrun counter — the one buffer-health number
    // on screen — freezes instead of climbing, because a callback that is not
    // being called cannot starve.
    // -----------------------------------------------------------------------
    {
        // A sink that has never opened anything: dead, and known never to
        // have been alive. Recovery must be able to tell these apart, or a
        // headless box with no audio device retries an open every second for
        // the life of the process.
        AudioOut fresh;
        CHECK(!fresh.streamAlive());
        CHECK(!fresh.everOpened());
        CHECK(fresh.openedDeviceName().empty());

        AudioOut ao;
        if (!ao.open(-1, 48000.0, 1)) {
            printOpenFailureDiagnostics(48000.0);
            CHECK(false);  // this machine has audio; a failure here is real
        } else {
            CHECK(ao.everOpened());
            CHECK(ao.streamAlive());       // running() and alive agree here...
            CHECK(ao.running());
            // The request is stored VERBATIM: -1 means "the system default",
            // an intent a recovery has to preserve rather than resolve.
            CHECK(ao.openedDeviceRequested() == -1);
            CHECK(!ao.openedDeviceName().empty());
            const std::string opened = ao.openedDeviceName();

            ao.close();
            // ...and here they must not. close() takes the stream down, so
            // nothing is playing — but the identity of what WAS open has to
            // survive, because that is exactly the moment recovery needs it.
            CHECK(!ao.streamAlive());
            CHECK(!ao.running());
            CHECK(ao.everOpened());
            CHECK(ao.openedDeviceName() == opened);
            CHECK(ao.openedDeviceRequested() == -1);
        }
    }

    {
        // recoveryDeviceIndex: which device a reopen should target.
        using cascade::sink::recoveryDeviceIndex;
        const std::vector<AudioDevice> present{
            AudioDevice{0, "Microsoft Sound Mapper - Output", false},
            AudioDevice{1, "Speakers (Realtek USB Audio)", true},
            AudioDevice{2, "Headphones (Arctis Nova Pro Wireless)", false},
        };

        // "Follow the system default" stays that way whatever the list says.
        CHECK(recoveryDeviceIndex(-1, "Speakers (Realtek USB Audio)", present) == -1);
        CHECK(recoveryDeviceIndex(-1, "", present) == -1);
        CHECK(recoveryDeviceIndex(-1, "", {}) == -1);

        // A chosen device that is still here is reopened, by name.
        CHECK(recoveryDeviceIndex(1, "Speakers (Realtek USB Audio)", present) == 1);
        CHECK(recoveryDeviceIndex(2, "Headphones (Arctis Nova Pro Wireless)", present) == 2);

        // THE POINT OF MATCHING BY NAME. A device list renumbers when the set
        // changes: here the sound mapper is gone and everything shifted down
        // one. The remembered INDEX 1 now belongs to the headphones, so an
        // index-based recovery would move the user's audio to a device they
        // never chose — a worse outcome than the silence it is recovering
        // from, and a silent one. The name still resolves to the speakers.
        const std::vector<AudioDevice> renumbered{
            AudioDevice{0, "Speakers (Realtek USB Audio)", true},
            AudioDevice{1, "Headphones (Arctis Nova Pro Wireless)", false},
        };
        CHECK(recoveryDeviceIndex(1, "Speakers (Realtek USB Audio)", renumbered) == 0);

        // DUPLICATE NAMES ARE THE NORMAL CASE, not an edge case. PortAudio
        // lists one physical device once per host API, so this machine really
        // does report "Speakers (Realtek USB Audio)" at two indices (MME and
        // the second host API). A name-only match would answer with whichever
        // came first, quietly moving the stream to a different host API than
        // the one that was open. When the remembered index still holds the
        // remembered name, nothing moved and that index is the answer.
        const std::vector<AudioDevice> dupes{
            AudioDevice{4, "Speakers (Realtek USB Audio)", true},
            AudioDevice{6, "Headphones (Arctis Nova Pro Wir", false},
            AudioDevice{11, "Headphones (Arctis Nova Pro Wireless)", false},
            AudioDevice{12, "Speakers (Realtek USB Audio)", false},
        };
        CHECK(recoveryDeviceIndex(12, "Speakers (Realtek USB Audio)", dupes) == 12);
        CHECK(recoveryDeviceIndex(4, "Speakers (Realtek USB Audio)", dupes) == 4);
        // Only once the exact pairing is gone does the name alone decide.
        const std::vector<AudioDevice> dupesShifted{
            AudioDevice{3, "Speakers (Realtek USB Audio)", true},
            AudioDevice{11, "Speakers (Realtek USB Audio)", false},
        };
        CHECK(recoveryDeviceIndex(12, "Speakers (Realtek USB Audio)", dupesShifted) == 3);

        // The chosen device is genuinely gone: fall back to the default
        // rather than failing forever. Sound somewhere beats sound nowhere,
        // and the caller tells the user it happened.
        const std::vector<AudioDevice> without{
            AudioDevice{0, "Headphones (Arctis Nova Pro Wireless)", true},
        };
        CHECK(recoveryDeviceIndex(1, "Speakers (Realtek USB Audio)", without) == -1);
        CHECK(recoveryDeviceIndex(1, "Speakers (Realtek USB Audio)", {}) == -1);
    }

    {
        // clampDeviceRow: the SELECTED ROW, which is a different thing from
        // the device index above and is where the out-of-bounds lives.
        //
        // The watchdog re-enumerates the device list every time it finds the
        // stream dead, and the reason the stream died is usually that a device
        // went away — so the new list is SHORTER than the one the selected row
        // was chosen against. The Sinks combo subscripts that row guarded only
        // by "the list is not empty", so a stale row reads past the end.
        using cascade::sink::clampDeviceRow;
        const std::vector<AudioDevice> five{
            AudioDevice{0, "Microsoft Sound Mapper - Output", false},
            AudioDevice{1, "Speakers (Realtek USB Audio)", true},
            AudioDevice{2, "Headphones (Arctis Nova Pro Wireless)", false},
            AudioDevice{3, "Digital Output (S/PDIF)", false},
            AudioDevice{4, "LG HDR 4K (NVIDIA High Definition Audio)", false},
        };
        // A row that is still in range is left exactly alone: this must not
        // move a selection that is perfectly valid.
        CHECK(clampDeviceRow(0, five) == 0);
        CHECK(clampDeviceRow(2, five) == 2);
        CHECK(clampDeviceRow(4, five) == 4);

        // THE BUG. Two devices unplugged; the list is now two long and the
        // remembered row 4 indexes 21 bytes past the end of the vector.
        const std::vector<AudioDevice> shrunk{
            AudioDevice{0, "Microsoft Sound Mapper - Output", false},
            AudioDevice{1, "Speakers (Realtek USB Audio)", true},
        };
        const int clamped = clampDeviceRow(4, shrunk);
        if (clamped < 0 || clamped >= static_cast<int>(shrunk.size())) {
            std::printf("FAIL row 4 against a %zu-device list came back as %d\n", shrunk.size(),
                        clamped);
        }
        CHECK(clamped >= 0 && clamped < static_cast<int>(shrunk.size()));
        // Specifically: the default device's row, which is the closest thing
        // to a right answer once the chosen one is gone.
        CHECK(clamped == 1);

        // Nothing flagged default: the first row is the only guaranteed one.
        const std::vector<AudioDevice> noDefault{
            AudioDevice{7, "Speakers (Realtek USB Audio)", false},
        };
        CHECK(clampDeviceRow(3, noDefault) == 0);
        CHECK(clampDeviceRow(-1, noDefault) == 0);

        // An empty list has no valid row at all, and -1 is what the combo's
        // "No audio output devices" branch already expects.
        CHECK(clampDeviceRow(0, {}) == -1);
        CHECK(clampDeviceRow(-1, {}) == -1);
        CHECK(clampDeviceRow(9, {}) == -1);

        // A negative row against a populated list is the startup state (no
        // device chosen yet) and resolves the same way as a lost one.
        CHECK(clampDeviceRow(-1, five) == 1);
    }

    // --- A STREAM THAT WOULD NOT ABORT IS NOT CLOSED (0.99.102, crash 62DCA) -----
    // An exit-time access violation in ucrtbase called only from wdmaud.drv - the
    // WMME driver completing a buffer into a WAVEHDR Pa_CloseStream had already
    // freed, the one app-adjacent window the analysis found. No real device's
    // abort can be made to fail on demand (the stand-in's can, further down), so
    // this holds the real call to it, the way the minute tests hold their call
    // sites: in closeLocked, Pa_AbortStream's result is kept, judged by
    // abortAnswerAllowsClose, and the function returns before any Pa_CloseStream
    // when the answer is no.
    {
        std::ifstream in(std::string(CASCADE_SOURCE_DIR) + "/src/sink/audio_out.cpp", std::ios::binary);
        const std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const std::size_t fn = src.find("void AudioOut::closeLocked()");
        CHECK(fn != std::string::npos);
        const std::size_t end = fn == std::string::npos ? fn : src.find("\n}", fn);
        CHECK(end != std::string::npos);
        if (fn != std::string::npos && end != std::string::npos) {
            const std::string body = src.substr(fn, end - fn);
            const std::size_t kept = body.find("= Pa_AbortStream(");
            // The exact guard, not a fragment: `if (false && ...)` keeps every
            // fragment and guards nothing (the break-it check that found this
            // scan too loose).
            const std::size_t judged = body.find("if (!abortAnswerAllowsClose(abortErr)) {");
            const std::size_t bail = body.find("return;", judged);
            const std::size_t close = body.find("Pa_CloseStream(");
            CHECK(kept != std::string::npos);
            CHECK(judged != std::string::npos && judged > kept);
            CHECK(bail != std::string::npos && close != std::string::npos && bail < close);
        }
    }

    // -----------------------------------------------------------------------
    // A REFUSED PICK MUST NOT STOP THE SOUND THAT WAS PLAYING (0.99.119).
    //
    // THE FIELD: 13 of 64 `audio` reports were a device the person picked, which
    // refused. open() had closed the working stream before it looked at the new
    // device, so the refusal left silence, and the watchdog then "restarted" the
    // old device and reported it.
    //
    // Everything from here on opens no sound device: the null output first, then
    // the stand-in stream calls (audio_stream_stand_in.hpp).
    // -----------------------------------------------------------------------
    foxsdr_test_audio::setNullAudioEnv("1");
    {
        AudioOut ao;
        CHECK(ao.open(-1, 48000.0, 2));
        CHECK(!ao.open(99999, 48000.0, 2));  // no such device
        CHECK(ao.running());
        CHECK(ao.streamAlive());
        CHECK(ao.channels() == 2);
        CHECK(ao.openedDeviceRequested() == -1);  // still the output that was open
        CHECK(ao.lastOpenRefused());
        CHECK(!ao.open(-1, -48000.0, 2));  // an unusable request changes nothing either
        CHECK(ao.streamAlive());
        CHECK(ao.open(-1, 48000.0, 1));
        CHECK(!ao.lastOpenRefused());
    }

    // --- F4: which answers of an abort allow the close ------------------------
    {
        using cascade::sink::abortAnswerAllowsClose;
        CHECK(abortAnswerAllowsClose(paNoError));
        // PortAudio gives this, without trying to abort, when the host says the
        // stream has already stopped - a WASAPI stream whose thread ended by
        // itself. Taking it for a failed abort leaked the stream.
        CHECK(abortAnswerAllowsClose(paStreamIsStopped));
        CHECK(!abortAnswerAllowsClose(paUnanticipatedHostError));
        CHECK(!abortAnswerAllowsClose(paTimedOut));
        CHECK(!abortAnswerAllowsClose(paInternalError));
    }

    // --- When our own stream can be what makes the new device busy ------------
    {
        using cascade::sink::refusalMayBeOurOwnStream;
        CHECK(refusalMayBeOurOwnStream(paDeviceUnavailable, paALSA));
        CHECK(!refusalMayBeOurOwnStream(paDeviceUnavailable, paWASAPI));
        CHECK(!refusalMayBeOurOwnStream(paDeviceUnavailable, paMME));
        CHECK(!refusalMayBeOurOwnStream(paInvalidSampleRate, paALSA));
    }

    // --- The real open path, against the stand-in -----------------------------
    {
        AudioOut probe;
        if (probe.listOutputDevices().empty() || Pa_GetDefaultOutputDevice() == paNoDevice) {
            std::printf("SKIP the stand-in stream tests: no output device is listed on this machine\n");
            return testSummary("test_audio_out");
        }
    }

    // The device refuses at Pa_OpenStream (the field's "Invalid sample rate").
    {
        standin::reset();
        AudioOut ao;
        ao.setStreamCallsForTest(&standin::table);
        CHECK(ao.open(-1, 48000.0, 2));
        const std::string first = std::to_string(standin::streams.size());
        standin::calls.clear();
        standin::refuseOpens = 1;
        CHECK(!ao.open(-1, 48000.0, 2));
        CHECK(standin::calls == std::vector<std::string>{"open refused"});  // the playing stream was not touched
        CHECK(ao.running());
        CHECK(ao.streamAlive());
        CHECK(ao.channels() == 2);
        CHECK(ao.lastOpenRefused());
        CHECK(ao.lastOpenErrorCode() == paInvalidSampleRate);
        CHECK(standin::at("close " + first) == -1);
    }

    // A device that opens: the new stream is opened first, the old one ended,
    // and only then the new one started - never two started streams.
    {
        standin::reset();
        AudioOut ao;
        ao.setStreamCallsForTest(&standin::table);
        CHECK(ao.open(-1, 48000.0, 1));
        const std::string first = std::to_string(standin::streams.size());
        standin::calls.clear();
        standin::watched = &ao;
        CHECK(ao.open(-1, 48000.0, 2));
        standin::watched = nullptr;
        const std::string second = std::to_string(standin::streams.size());
        CHECK(standin::calls == (std::vector<std::string>{"open " + second, "abort " + first, "close " + first, "start " + second}));
        CHECK(standin::mostStartedAtOnce == 1);
        CHECK(standin::channelsAtStart == 2);  // the new callback must not read the old layout
        CHECK(ao.streamAlive());
        CHECK(ao.channels() == 2);
    }

    // It opens and will not start: nothing is playing (the watchdog's case), and
    // the layout stays that of the last stream that ran.
    {
        standin::reset();
        AudioOut ao;
        ao.setStreamCallsForTest(&standin::table);
        CHECK(ao.open(-1, 48000.0, 2));
        standin::calls.clear();
        standin::startAnswer = paUnanticipatedHostError;
        CHECK(!ao.open(-1, 48000.0, 1));
        const std::string second = std::to_string(standin::streams.size());
        CHECK(standin::at("close " + second) >= 0);
        CHECK(!ao.running());
        CHECK(!ao.streamAlive());
        CHECK(ao.channels() == 2);
    }

    // A stream that has already died has nothing to keep: it goes first.
    {
        standin::reset();
        AudioOut ao;
        ao.setStreamCallsForTest(&standin::table);
        CHECK(ao.open(-1, 48000.0, 2));
        standin::Stream* old = standin::streams.back();
        old->dead = true;
        CHECK(!ao.streamAlive());
        standin::calls.clear();
        standin::refuseOpens = 1;
        CHECK(!ao.open(-1, 48000.0, 2));
        const std::string first = std::to_string(old->id);
        // ...and F4: the abort answered paStreamIsStopped and the stream was still closed.
        CHECK(standin::calls == (std::vector<std::string>{"abort " + first, "close " + first, "open refused"}));
        CHECK(!ao.running());
    }

    // An abort that really failed still leaves the stream unclosed (crash 62DCA).
    {
        standin::reset();
        AudioOut ao;
        ao.setStreamCallsForTest(&standin::table);
        CHECK(ao.open(-1, 48000.0, 2));
        const std::string first = std::to_string(standin::streams.size());
        standin::abortAnswer = paUnanticipatedHostError;
        ao.close();
        CHECK(standin::at("abort " + first) >= 0);
        CHECK(standin::at("close " + first) == -1);
        CHECK(!ao.running());
    }

    // "Device unavailable" from a Windows host API is somebody else's hold: the
    // playing stream stays.
    {
        standin::reset();
        AudioOut ao;
        ao.setStreamCallsForTest(&standin::table);
        CHECK(ao.open(-1, 48000.0, 2));
        const PaHostApiInfo* api = Pa_GetHostApiInfo(Pa_GetDeviceInfo(Pa_GetDefaultOutputDevice())->hostApi);
        if (api != nullptr && api->type != paALSA) {
            standin::calls.clear();
            standin::openAnswer = paDeviceUnavailable;
            standin::refuseOpens = 1;
            CHECK(!ao.open(-1, 48000.0, 2));
            CHECK(standin::calls == std::vector<std::string>{"open refused"});
            CHECK(ao.streamAlive());
        } else {
            // ALSA: our own stream may be the hold, so it is let go and the open asked again.
            const std::string first = std::to_string(standin::streams.size());
            standin::calls.clear();
            standin::openAnswer = paDeviceUnavailable;
            standin::refuseOpens = 1;
            CHECK(ao.open(-1, 48000.0, 2));
            CHECK(standin::at("open refused") == 0);
            CHECK(standin::at("close " + first) >= 0);
            CHECK(ao.streamAlive());
        }
    }

    // --- F1b: a WASAPI output is asked to convert the rate itself -------------
    // Shared-mode WASAPI refuses 48000 on a 44.1 or 96 kHz device unless it is
    // given paWinWasapiAutoConvert (pa_win_wasapi.c). No other host API is
    // handed a WASAPI structure.
    {
        standin::reset();
        AudioOut ao;
        ao.setStreamCallsForTest(&standin::table);
        int wasapiSeen = 0;
        for (const AudioDevice& d : ao.listOutputDevices()) {
            const PaDeviceInfo* info = Pa_GetDeviceInfo(d.index);
            const PaHostApiInfo* api = info != nullptr ? Pa_GetHostApiInfo(info->hostApi) : nullptr;
            if (api == nullptr || info->maxOutputChannels < 1) { continue; }
            CHECK(ao.open(d.index, 48000.0, 1));
            if (api->type == paWASAPI) {
                ++wasapiSeen;
                CHECK(standin::lastHadHostInfo);
#ifdef _WIN32
                CHECK(standin::lastWasapi.size == sizeof(PaWasapiStreamInfo));
                CHECK(standin::lastWasapi.hostApiType == paWASAPI);
                CHECK(standin::lastWasapi.version == 1u);
                CHECK(standin::lastWasapi.flags == static_cast<unsigned long>(paWinWasapiAutoConvert));
#endif
            } else {
                CHECK(!standin::lastHadHostInfo);
            }
        }
        if (wasapiSeen == 0) { std::printf("SKIP the WASAPI structure: no WASAPI output on this machine\n"); }
        std::printf("stand-in: %d WASAPI output(s) checked for the rate conversion flag\n", wasapiSeen);
    }

    return testSummary("test_audio_out");
}
