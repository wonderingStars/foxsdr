// WHICH I/Q DECODERS ARE BEING DENIED A PART OF THE STREAM (lane MU1, 0.99.120): the judgement behind the notice
// "<plugin> missed part of the signal" (core/iq_loss_watch.hpp). The runner counts the frames it did not hand a decoder; this holds the
// rule that turns the count into "say so": more than 2 % of the last 10 s, gone again within 20 s of the loss ending.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <cstdint>
#include <string>
#include <vector>

#include "core/iq_loss_watch.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::IqLossWatch;
using cascade::core::IqShedRow;

constexpr double kRate = 2048000.0;   // the owner's RTL-SDR

// A decoder that loses `fraction` of the stream, read once a second for `seconds` seconds starting at `t0`; `cum` carries its running count.
void run(IqLossWatch& w, double t0, double seconds, double fraction, std::uint64_t& cum, const char* key = "dab.dll", const char* name = "DAB / DAB+ Radio") {
    for (double t = 0.0; t < seconds; t += 1.0) {
        cum += static_cast<std::uint64_t>(fraction * kRate);
        w.sample(t0 + t + 1.0, kRate, {{key, name, cum}});
    }
}

}  // namespace

int main() {
    // NOTHING LOST: nothing said, whatever the length of the run.
    {
        IqLossWatch w;
        std::uint64_t cum = 0;
        run(w, 0.0, 60.0, 0.0, cum);
        CHECK(w.starved().empty());
        CHECK(w.text().empty());
    }
    // THE OWNER'S LOG: about a fifth of the stream every 10 s (1996 ms of 10 s). Said once two seconds have been watched, with the file and the name.
    {
        IqLossWatch w;
        std::uint64_t cum = 0;
        run(w, 0.0, 1.0, 0.2, cum);
        CHECK(w.starved().empty());   // (a second of watching judges nothing)
        run(w, 1.0, 15.0, 0.2, cum);
        CHECK(w.starved().size() == 1u);
        CHECK(w.text() == "dab.dll\tDAB / DAB+ Radio");
    }
    // THE LINE: a little under 2 % of the stream is not said, a little over is.
    {
        IqLossWatch below;
        std::uint64_t a = 0;
        run(below, 0.0, 12.0, 0.019, a);
        CHECK(below.starved().empty());
        IqLossWatch above;
        std::uint64_t c = 0;
        run(above, 0.0, 12.0, 0.021, c);
        CHECK(above.starved().size() == 1u);
    }
    // THE LOG'S SMALL LINES (1 ms and 426 ms of 10 s) are the two sides of the line: 4 % is said, 0.01 % is not.
    {
        IqLossWatch tiny;
        std::uint64_t a = 0;
        run(tiny, 0.0, 30.0, 0.0001, a);
        CHECK(tiny.starved().empty());
        IqLossWatch some;
        std::uint64_t b = 0;
        run(some, 0.0, 30.0, 0.0426, b);
        CHECK(some.starved().size() == 1u);
    }
    // A BURST that is gone clears: one lost second in a quiet minute is 10 % of the window for ten seconds, then nothing - within 20 s of the loss ending.
    {
        IqLossWatch w;
        std::uint64_t cum = 0;
        run(w, 0.0, 30.0, 0.0, cum);
        cum += static_cast<std::uint64_t>(1.0 * kRate);   // a whole second not handed, at t = 30
        w.sample(31.0, kRate, {{"dab.dll", "DAB / DAB+ Radio", cum}});
        CHECK(w.starved().size() == 1u);
        run(w, 31.0, 5.0, 0.0, cum);   // five clean seconds: still inside the window
        CHECK(w.starved().size() == 1u);
        run(w, 36.0, 15.0, 0.0, cum);  // ...and 15 s after the loss it is gone (the limit is 20 s)
        CHECK(w.starved().empty());
    }
    // A LOSS THAT GOES ON for a minute and then stops: said throughout, cleared in 20 s.
    {
        IqLossWatch w;
        std::uint64_t cum = 0;
        run(w, 0.0, 60.0, 0.2, cum);
        CHECK(w.starved().size() == 1u);
        run(w, 60.0, 20.0, 0.0, cum);
        CHECK(w.starved().empty());
    }
    // THE RATE IS NOT KNOWN: nothing is judged, nothing said.
    {
        IqLossWatch w;
        std::uint64_t cum = 0;
        for (int i = 1; i <= 20; ++i) {
            cum += 400000;
            w.sample(i, 0.0, {{"dab.dll", "DAB / DAB+ Radio", cum}});
        }
        CHECK(w.starved().empty());
    }
    // THE DECODER IS STOPPED: it is forgotten at once, and started again with its count at 0 it is judged afresh (no negative loss, no stale verdict).
    {
        IqLossWatch w;
        std::uint64_t cum = 0;
        run(w, 0.0, 15.0, 0.2, cum);
        CHECK(w.starved().size() == 1u);
        CHECK(w.sample(16.0, kRate, {}));   // the notice goes: the caller is told something changed, or it would keep showing the old text (the drive run found this)
        CHECK(w.starved().empty());
        CHECK(!w.sample(16.5, kRate, {}));  // and nothing more to say
        std::uint64_t again = 0;
        run(w, 16.0, 15.0, 0.0, again);
        CHECK(w.starved().empty());
        // ...and a count that starts again under the same file without a gap in between is a new run too.
        std::uint64_t fresh = 0;
        run(w, 31.0, 10.0, 0.2, fresh);
        CHECK(w.starved().size() == 1u);
        w.sample(41.5, kRate, {{"dab.dll", "DAB / DAB+ Radio", 0}});
        CHECK(w.starved().empty());
    }
    // THE STREAM'S RATE IS GONE WITH THE LAST DECODER (the runner has no rate to report once nothing is instantiated): the notice still clears.
    {
        IqLossWatch w;
        std::uint64_t cum = 0;
        run(w, 0.0, 15.0, 0.2, cum);
        CHECK(w.starved().size() == 1u);
        CHECK(w.sample(16.0, 0.0, {}));
        CHECK(w.starved().empty() && w.text().empty());
    }
    // TWO DECODERS: only the one that lost is named; the order is the order they were first seen; the same file twice is one.
    {
        IqLossWatch w;
        std::uint64_t a = 0, b = 0;
        for (int i = 1; i <= 15; ++i) {
            a += static_cast<std::uint64_t>(0.3 * kRate);
            b += 10;
            w.sample(i, kRate, {{"dab.dll", "DAB / DAB+ Radio", a}, {"adsb.dll", "ADS-B", b}, {"adsb.dll", "ADS-B", b}});
        }
        const auto s = w.starved();
        CHECK(s.size() == 1u && s[0].key == "dab.dll" && s[0].name == "DAB / DAB+ Radio");
        for (int i = 16; i <= 30; ++i) {
            b += static_cast<std::uint64_t>(0.3 * kRate);
            w.sample(i, kRate, {{"dab.dll", "DAB / DAB+ Radio", a}, {"adsb.dll", "ADS-B", b}});
        }
        const auto t = w.starved();
        CHECK(t.size() == 1u && t[0].key == "adsb.dll");
        CHECK(w.text() == "adsb.dll\tADS-B");
    }
    // sample() says whether the list changed (the engine rebuilds the lists only then).
    {
        IqLossWatch w;
        std::uint64_t cum = 0;
        bool anyChange = false;
        for (int i = 1; i <= 5; ++i) { anyChange = w.sample(i, kRate, {{"dab.dll", "DAB / DAB+ Radio", cum}}) || anyChange; }
        CHECK(!anyChange);
        bool flagged = false;
        for (int i = 6; i <= 12; ++i) {
            cum += static_cast<std::uint64_t>(0.2 * kRate);
            flagged = w.sample(i, kRate, {{"dab.dll", "DAB / DAB+ Radio", cum}}) || flagged;
        }
        CHECK(flagged);
    }
    return testSummary("test_iq_loss_watch");
}
