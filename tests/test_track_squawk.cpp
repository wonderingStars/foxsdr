// Tests for the squawk a track source states in CascadeTrack::flags (plugin_abi.h,
// CASCADE_TRACK_FLAG_SQUAWK, FoxSDR 0.99.118) and the host's one reader of it,
// core/plugin_ui_data.hpp trackSquawk().
//
// WHAT HAS TO HOLD, and why each check is here:
//   - OLD PLUGINS ARE UNCHANGED: a track whose flags carry none of the new bits
//     states no squawk (-1), so no plugin built before 0.99.118 shows a code.
//   - 0000 IS A CODE: the "present" bit, not a non-zero value, says a code was
//     stated, so 0000 reads as 0000 and not as "not stated".
//   - EVERY CODE ROUND-TRIPS: all 4096 four-octal-digit codes pack and unpack.
//   - THE NEW BITS STAY IN THEIR LANE: packing a code never sets or clears the
//     emergency, selected, no-position or estimated flags, nor the category; a
//     value too wide is cut to twelve bits, never spilled into bits 26..31.
//   - CODE BITS WITHOUT THE PRESENT BIT are ignored (a buggy plugin's stray bits
//     are not a squawk).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdint>

#include "core/plugin_abi.h"
#include "core/plugin_ui_data.hpp"
#include "test_check.hpp"

namespace {

CascadeTrack trackWithFlags(std::uint32_t flags) {
    CascadeTrack t{};
    t.kind = CASCADE_TRACK_AIRCRAFT;
    t.flags = flags;
    return t;
}

void testOldPluginsStateNone() {
    // Every flag a plugin could set before 0.99.118, alone and together.
    const std::uint32_t before = CASCADE_TRACK_FLAG_EMERGENCY | CASCADE_TRACK_FLAG_SELECTED |
                                 CASCADE_TRACK_FLAG_NO_POSITION | CASCADE_TRACK_FLAG_ESTIMATED |
                                 CASCADE_TRACK_CATEGORY_MASK;
    CHECK(cascade::core::trackSquawk(trackWithFlags(0u)) == -1);
    CHECK(cascade::core::trackSquawk(trackWithFlags(before)) == -1);
    CHECK(CASCADE_TRACK_SQUAWK(before) == 0u);
    // The new bits sit where nothing was before.
    CHECK((before & (CASCADE_TRACK_FLAG_SQUAWK | CASCADE_TRACK_SQUAWK_MASK)) == 0u);
    CHECK((CASCADE_TRACK_FLAG_SQUAWK & CASCADE_TRACK_SQUAWK_MASK) == 0u);
    // Twelve bits of code, exactly.
    CHECK((CASCADE_TRACK_SQUAWK_MASK >> CASCADE_TRACK_SQUAWK_SHIFT) == 07777u);
    // Bits 26..31 are still free for a later use.
    CHECK(((CASCADE_TRACK_FLAG_SQUAWK | CASCADE_TRACK_SQUAWK_MASK) & 0xFC000000u) == 0u);
}

void testZeroIsACode() {
    const CascadeTrack t = trackWithFlags(CASCADE_TRACK_WITH_SQUAWK(0u));
    CHECK((t.flags & CASCADE_TRACK_FLAG_SQUAWK) != 0u);
    CHECK(cascade::core::trackSquawk(t) == 0);
}

void testEveryCodeRoundTrips() {
    int bad = 0;
    for (std::uint32_t code = 0; code <= 07777u; ++code) {
        const std::uint32_t f = CASCADE_TRACK_WITH_SQUAWK(code);
        if (CASCADE_TRACK_SQUAWK(f) != code) { ++bad; }
        if (cascade::core::trackSquawk(trackWithFlags(f)) != static_cast<int>(code)) { ++bad; }
    }
    CHECK(bad == 0);
    CHECK(cascade::core::trackSquawk(trackWithFlags(CASCADE_TRACK_WITH_SQUAWK(07700u))) == 07700);
}

void testOtherFlagsUndisturbed() {
    const std::uint32_t others = CASCADE_TRACK_FLAG_EMERGENCY | CASCADE_TRACK_FLAG_ESTIMATED |
                                 CASCADE_TRACK_WITH_CATEGORY(CASCADE_AIRCRAFT_HEAVY);
    const std::uint32_t f = others | CASCADE_TRACK_WITH_SQUAWK(07777u);
    CHECK((f & CASCADE_TRACK_FLAG_EMERGENCY) != 0u);
    CHECK((f & CASCADE_TRACK_FLAG_ESTIMATED) != 0u);
    CHECK((f & CASCADE_TRACK_FLAG_SELECTED) == 0u);
    CHECK((f & CASCADE_TRACK_FLAG_NO_POSITION) == 0u);
    CHECK(CASCADE_TRACK_CATEGORY(f) == CASCADE_AIRCRAFT_HEAVY);
    CHECK(CASCADE_TRACK_SQUAWK(f) == 07777u);
    // Every code, against every older bit: none touched.
    int touched = 0;
    for (std::uint32_t code = 0; code <= 07777u; ++code) {
        if ((CASCADE_TRACK_WITH_SQUAWK(code) & (CASCADE_TRACK_FLAG_EMERGENCY | CASCADE_TRACK_FLAG_SELECTED |
                                                CASCADE_TRACK_FLAG_NO_POSITION | CASCADE_TRACK_FLAG_ESTIMATED |
                                                CASCADE_TRACK_CATEGORY_MASK)) != 0u) {
            ++touched;
        }
    }
    CHECK(touched == 0);
    // Too wide: cut to the field, never spilled.
    CHECK((CASCADE_TRACK_WITH_SQUAWK(0xFFFFFFFFu) & ~(CASCADE_TRACK_FLAG_SQUAWK | CASCADE_TRACK_SQUAWK_MASK)) == 0u);
    CHECK(CASCADE_TRACK_SQUAWK(CASCADE_TRACK_WITH_SQUAWK(010000u | 01234u)) == 01234u);
}

void testStrayCodeBitsIgnored() {
    // The code bits set, the present bit clear: not a squawk.
    const CascadeTrack t = trackWithFlags(CASCADE_TRACK_SQUAWK_MASK);
    CHECK(cascade::core::trackSquawk(t) == -1);
    CHECK(CASCADE_TRACK_SQUAWK(t.flags) == 0u);
}

}  // namespace

int main() {
    testOldPluginsStateNone();
    testZeroIsACode();
    testEveryCodeRoundTrips();
    testOtherFlagsUndisturbed();
    testStrayCodeBitsIgnored();
    return testSummary("test_track_squawk");
}
