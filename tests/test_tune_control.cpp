// Tests for core/tune_control.hpp - the two pure decisions behind the two
// tuning bugs fixed alongside this file: a band preset zeroing the VFO
// offset it should have zeroed for an I/Q decoder but keeping for an audio
// one, and a radio that lands somewhere other than it was asked with
// nothing anywhere saying so.
//
// Both live in a header with no ImGui, no pipeline and no live source
// because that is the only way either is checkable at all: the first is a
// one-line decision AppWindow used to make inline, and the second used to be
// unobservable outside a live retune against real (or absent) hardware.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "core/plugin_abi.h"
#include "core/tune_control.hpp"
#include "test_check.hpp"

using cascade::gui::autoPresetIndexOnStart;
using cascade::gui::autoPresetTriggersOnWindowClick;
using cascade::gui::autoReopenDue;
using cascade::gui::deviceScanAllowed;
using cascade::gui::kSoapyReopenHoldoffSec;
using cascade::gui::digitPlaceHz;
using cascade::gui::freqCellLeftX;
using cascade::gui::FreqRect;
using cascade::gui::kFreqBezelH;
using cascade::gui::kFreqBezelPadX;
using cascade::gui::kFreqBezelPadY;
using cascade::gui::kFreqBezelW;
using cascade::gui::kFreqBezelY;
using cascade::gui::kFreqCellW;
using cascade::gui::kFreqDigitCells;
using cascade::gui::kFreqPlateH;
using cascade::gui::kFreqPlatePadX;
using cascade::gui::kFreqPlateW;
using cascade::gui::kFreqSwitchH;
using cascade::gui::kFreqSwitchHalfH;
using cascade::gui::kFreqTubeH;
using cascade::gui::kFreqTubeSwitchGap;
using cascade::gui::switchRectForCell;
using cascade::gui::tubeRectForCell;
using cascade::gui::kTuneMismatchToleranceHz;
using cascade::gui::presetVfoOffsetHz;
using cascade::gui::stepDigit;
using cascade::gui::tuneMismatchMessage;
using cascade::gui::tuneGapMessage;
using cascade::gui::tuneRefusedMessage;
using cascade::gui::kDeckCoreW;
using cascade::gui::kDeckMinWindowW;
using cascade::gui::kFirstLaunchBarW;
using cascade::gui::kMeterCoreClearance;
using cascade::gui::kMeterGap;
using cascade::gui::kMeterRightMargin;
using cascade::gui::kMeterW;
using cascade::gui::kMuteBannerMinW;
using cascade::gui::meter1XOnBar;
using cascade::gui::meter2XOnBar;
using cascade::gui::metersFitOnBar;
using cascade::gui::muteBannerMiddleW;
using cascade::gui::muteBannerTakesTheMiddle;

namespace {
// A minimal audio preset (no CASCADE_PRESET_DEVICE_CENTRE): frequencyHz and
// bandwidthHz are all autoPresetIndexOnStart reads for this kind.
CascadePreset audioPreset(double freqHz, double bwHz) {
    CascadePreset ps{};
    ps.structSize = static_cast<std::uint32_t>(sizeof(CascadePreset));
    ps.frequencyHz = freqHz;
    ps.bandwidthHz = bwHz;
    ps.flags = 0u;
    return ps;
}

// A minimal band preset (CASCADE_PRESET_DEVICE_CENTRE set): only frequencyHz
// and the flag matter to this function.
CascadePreset bandPreset(double freqHz) {
    CascadePreset ps{};
    ps.structSize = static_cast<std::uint32_t>(sizeof(CascadePreset));
    ps.frequencyHz = freqHz;
    ps.flags = CASCADE_PRESET_DEVICE_CENTRE;
    return ps;
}
}  // namespace

namespace {
// An identity, read through a function so MSVC does not fold the comparison
// below into a compile-time constant and flag it C4127 - see the same trick
// in test_scope_view.cpp.
template <typename T>
T asValue(T v) {
    return v;
}
}  // namespace

int main() {
    // --- presetVfoOffsetHz ----------------------------------------------------
    {
        // THE ABI FLAG ITSELF, pinned: presetVfoOffsetHz keys on this exact
        // bit, and a plugin compiled against a different value would silently
        // stop zeroing the offset it asked to have zeroed. RED WHEN version 3
        // of the preset descriptor renumbers it.
        CHECK(asValue<std::uint32_t>(CASCADE_PRESET_DEVICE_CENTRE) == 0x00000001u);

        // AN I/Q DECODER'S PRESET: the offset is zeroed regardless of what the
        // user had it set to - this is the ADS-B measurement itself (a
        // remembered -12 kHz walked the device 12 kHz off 1090 MHz).
        CHECK(presetVfoOffsetHz(CASCADE_PRESET_DEVICE_CENTRE, -12000.0) == 0.0);
        CHECK(presetVfoOffsetHz(CASCADE_PRESET_DEVICE_CENTRE, 45000.0) == 0.0);
        CHECK(presetVfoOffsetHz(CASCADE_PRESET_DEVICE_CENTRE, 0.0) == 0.0);

        // AN AUDIO DECODER'S PRESET (no flag): the user's offset survives
        // untouched, because the VFO is where their station actually is.
        CHECK(presetVfoOffsetHz(0u, -12000.0) == -12000.0);
        CHECK(presetVfoOffsetHz(0u, 0.0) == 0.0);

        // A flag set ALONGSIDE others still zeroes the offset - this is an OR
        // of bits, not an exact-match test.
        CHECK(presetVfoOffsetHz(CASCADE_PRESET_DEVICE_CENTRE | 0x00000002u, 5000.0) == 0.0);
    }

    // --- tuneRefusedMessage: a tune the radio would not make at all -------------
    {
        // THE MEASURED CASE (2026-09-18): an R820T2 dongle, 24 MHz to 1766 MHz,
        // asked for 7.1 MHz. It refused, the counter did not move, and nothing
        // anywhere said why. RED WHEN a refusal outside the range says nothing.
        const std::string below = tuneRefusedMessage(7.1e6, true, 24.0e6, 1766.0e6, false);
        CHECK(below == "This radio cannot tune to 7.100 MHz - it stayed where it was. "
                       "Its range is 24.000 MHz to 1.766 GHz. The nearest it can tune is 24.000 MHz.");   // lane KM1 (row 2): and the nearest it can do
        CHECK(tuneRefusedMessage(1800.0e6, true, 24.0e6, 1766.0e6, false).find("The nearest it can tune is 1.766 GHz.") != std::string::npos);   // above: the top edge
        CHECK(tuneRefusedMessage(3.853e6, true, 24.0e6, 1766.0e6, true).find("The nearest it can tune is 24.000 MHz. This preset needs") != std::string::npos);   // the preset sentence follows
        // Above the range is the same sentence.
        CHECK(!tuneRefusedMessage(1800.0e6, true, 24.0e6, 1766.0e6, false).empty());
        // INSIDE THE RANGE A REFUSAL IS A BUSY DRIVER, NOT A FACT ABOUT THE
        // RADIO, and saying "cannot tune" for it is the false report 0.88.0 had
        // to remove. RED WHEN every refusal is reported.
        CHECK(tuneRefusedMessage(100.3e6, true, 24.0e6, 1766.0e6, false).empty());
        // The edges belong to the radio.
        CHECK(tuneRefusedMessage(24.0e6, true, 24.0e6, 1766.0e6, false).empty());
        CHECK(tuneRefusedMessage(1766.0e6, true, 24.0e6, 1766.0e6, false).empty());
        CHECK(!tuneRefusedMessage(24.0e6 - 1.0, true, 24.0e6, 1766.0e6, false).empty());
        CHECK(!tuneRefusedMessage(1766.0e6 + 1.0, true, 24.0e6, 1766.0e6, false).empty());
        // NO PUBLISHED RANGE, NOTHING SAID - and a range that is not a range
        // (zero width, or upside down) is no range.
        CHECK(tuneRefusedMessage(7.1e6, false, 0.0, 0.0, false).empty());
        CHECK(tuneRefusedMessage(7.1e6, true, 0.0, 0.0, false).empty());
        CHECK(tuneRefusedMessage(7.1e6, true, 1766.0e6, 24.0e6, false).empty());
        // A preset's refusal says what the preset needs.
        const std::string preset = tuneRefusedMessage(3.853e6, true, 24.0e6, 1766.0e6, true);
        CHECK(preset.find("This preset needs a receiver that covers that band.") !=
              std::string::npos);
    }

    // --- tuneGapMessage: a tune into a gap of the radio's range (E4000, 975 to 1300 MHz; drivers finding 3 of the 0.99.118 review) ---------------------
    {
        // 1090 MHz (ADS-B) is inside the published range 64 to 1700 MHz, so tuneRefusedMessage says nothing, and that was the silence this closes.
        CHECK(tuneRefusedMessage(1090.0e6, true, 64.0e6, 1700.0e6, false).empty());
        const std::string gap = tuneGapMessage(1090.0e6, true, 975.0e6, 1300.0e6, false);
        CHECK(gap == "This radio cannot tune to 1.090 GHz - it stayed where it was. Its tuner has a gap from 975.000 MHz to 1.300 GHz. The nearest it can tune is 975.000 MHz.");   // lane KM1 (row 2): the nearer edge
        CHECK(tuneGapMessage(1250.0e6, true, 975.0e6, 1300.0e6, false).find("The nearest it can tune is 1.300 GHz.") != std::string::npos);
        CHECK(tuneGapMessage(1090.0e6, true, 975.0e6, 1300.0e6, true).find("This preset needs a receiver that covers that band.") != std::string::npos);
        // The edges are the tuner's own, outside the gap nothing is said, and no gap means no sentence.
        CHECK(tuneGapMessage(975.0e6, true, 975.0e6, 1300.0e6, false).empty());
        CHECK(tuneGapMessage(1300.0e6, true, 975.0e6, 1300.0e6, false).empty());
        CHECK(!tuneGapMessage(975.0e6 + 1.0, true, 975.0e6, 1300.0e6, false).empty());
        CHECK(!tuneGapMessage(1300.0e6 - 1.0, true, 975.0e6, 1300.0e6, false).empty());
        CHECK(tuneGapMessage(433.92e6, true, 975.0e6, 1300.0e6, false).empty());
        CHECK(tuneGapMessage(1090.0e6, false, 0.0, 0.0, false).empty());
        CHECK(tuneGapMessage(1090.0e6, true, 1300.0e6, 975.0e6, false).empty());   // upside down is no gap
    }

    // --- tuneMismatchMessage: within tolerance ---------------------------------
    {
        // EXACTLY ON THE MARK.
        CHECK(tuneMismatchMessage(1090.0e6, 1090.0e6, true, 70.0e6, 6.0e9, false).empty());
        // A COERCED FEW HERTZ - what a real synthesiser's step size actually
        // costs, and the case this must never annotate.
        CHECK(tuneMismatchMessage(1090.0e6, 1090.0e6 + 3.0, true, 70.0e6, 6.0e9, false).empty());
        CHECK(tuneMismatchMessage(1090.0e6, 1090.0e6 - 3.0, false, 0.0, 0.0, false).empty());
        // No range and no preset: still empty when it landed on the mark.
        CHECK(tuneMismatchMessage(100.0e6, 100.0e6, false, 0.0, 0.0, false).empty());
    }

    // --- the tolerance boundary -------------------------------------------------
    {
        // EXACTLY AT THE NAMED CONSTANT counts as "coerced", not "refused" -
        // "more than" is the documented rule, so a difference equal to the
        // tolerance must not trigger. RED WHEN the comparison becomes >=.
        CHECK(tuneMismatchMessage(100.0e6, 100.0e6 + kTuneMismatchToleranceHz, true, 70.0e6,
                                   6.0e9, false)
                  .empty());
        CHECK(tuneMismatchMessage(100.0e6, 100.0e6 - kTuneMismatchToleranceHz, true, 70.0e6,
                                   6.0e9, false)
                  .empty());
        // One Hz past it fires, either side.
        CHECK(!tuneMismatchMessage(100.0e6, 100.0e6 + kTuneMismatchToleranceHz + 1.0, true,
                                    70.0e6, 6.0e9, false)
                   .empty());
        CHECK(!tuneMismatchMessage(100.0e6, 100.0e6 - kTuneMismatchToleranceHz - 1.0, true,
                                    70.0e6, 6.0e9, false)
                   .empty());
    }

    // --- the exact wording, with a known range ---------------------------------
    // THE MEASURED CASE ITSELF: a B200 (70 MHz - 6 GHz) asked for 7.000 MHz and
    // answered 30.800 MHz. RED WHEN the wording drifts from what was measured
    // and specified - this is the sentence a user actually has to read and act
    // on, not a paraphrase of it.
    {
        const std::string msg =
            tuneMismatchMessage(7.0e6, 30.8e6, true, 70.0e6, 6.0e9, false);
        CHECK(msg ==
              "This radio cannot tune to 7.000 MHz - it answered 30.800 MHz. "
              "Its range is 70.000 MHz to 6.000 GHz.");
    }

    // --- without a range: the shorter wording -----------------------------------
    // The signal generator and the IQ file never call this at all (no source
    // owns a Soapy device to ask), and a Soapy driver that answers no range
    // takes the same path: the range sentence is dropped rather than printing
    // a lie built from a sentinel.
    {
        const std::string msg = tuneMismatchMessage(7.0e6, 30.8e6, false, 0.0, 0.0, false);
        CHECK(msg == "This radio cannot tune to 7.000 MHz - it answered 30.800 MHz.");
    }

    // --- a plugin preset outside the device's range -----------------------------
    // THE WEFAX MEASUREMENT: a preset for 3.853 MHz answered 34.000 MHz. The
    // preset-specific sentence is appended AFTER the range sentence, and only
    // when a mismatch was already found - a preset that lands exactly where it
    // asked gets no lecture about hardware it did not need.
    {
        const std::string msg =
            tuneMismatchMessage(3.853e6, 34.0e6, true, 70.0e6, 6.0e9, true);
        CHECK(msg ==
              "This radio cannot tune to 3.853 MHz - it answered 34.000 MHz. "
              "Its range is 70.000 MHz to 6.000 GHz. "
              "This preset needs a receiver that covers that band.");
        CHECK(tuneMismatchMessage(3.853e6, 3.853e6, true, 70.0e6, 6.0e9, true).empty());
    }

    // --- a plugin preset with no known range ------------------------------------
    {
        const std::string msg = tuneMismatchMessage(3.853e6, 34.0e6, false, 0.0, 0.0, true);
        CHECK(msg ==
              "This radio cannot tune to 3.853 MHz - it answered 34.000 MHz. "
              "This preset needs a receiver that covers that band.");
    }

    // --- rounding of the MHz figures ---------------------------------------------
    // %.3f rounds, so a figure a whisker under a round number must still read
    // as the round number rather than printing a false extra digit's worth of
    // precision the receiver never had.
    {
        const std::string msg =
            tuneMismatchMessage(6999999999.6, 6999999999.6 + 600.0, true, 70.0e6, 6.0e9, false);
        CHECK(msg.find("7.000 GHz") != std::string::npos);
        // Just under the GHz switchover: still three MHz digits, not four.
        const std::string near =
            tuneMismatchMessage(999999999.6, 999999999.6 + 600.0, false, 0.0, 0.0, false);
        CHECK(near.find("1000.000 MHz") != std::string::npos);
    }

    // --- autoPresetIndexOnStart: "we want the user to have to do nothing" -----
    {
        // NO PRESETS AT ALL: nothing to apply, whatever the receiver is doing.
        CHECK(autoPresetIndexOnStart({}, 100.0e6, 0.0, 2.0e6) == -1);
    }
    {
        // ALREADY INSIDE AN AUDIO PRESET: tuned freq (centre + offset) sits
        // inside max(bw/2, 5kHz) of the preset - nothing to do. 162.400 MHz
        // tuned (100.000 MHz device + 62.400 MHz offset - an exaggerated
        // offset only to keep the arithmetic obvious) against a 25 kHz-wide
        // preset AT 162.400 MHz.
        const std::vector<CascadePreset> presets = {audioPreset(162.4e6, 25000.0)};
        CHECK(autoPresetIndexOnStart(presets, 100.0e6, 62.4e6, 2.0e6) == -1);
    }
    {
        // JUST OUTSIDE an audio preset's tolerance: apply preset 0. Tolerance
        // is max(25000/2, 5000) = 12500 Hz; 20 kHz away is outside it.
        const std::vector<CascadePreset> presets = {audioPreset(162.4e6, 25000.0)};
        CHECK(autoPresetIndexOnStart(presets, 100.0e6, 62.42e6, 2.0e6) == 0);
    }
    {
        // A BANDWIDTH OF ZERO ("no preference") still floors at 5 kHz rather
        // than collapsing the tolerance to zero - 4 kHz away counts as
        // inside, 6 kHz away does not.
        const std::vector<CascadePreset> presets = {audioPreset(100.0e6, 0.0)};
        CHECK(autoPresetIndexOnStart(presets, 0.0, 100.004e6, 0.0) == -1);
        CHECK(autoPresetIndexOnStart(presets, 0.0, 100.006e6, 0.0) == 0);
    }
    {
        // INSIDE A BAND PRESET: device centre within half the sample rate of
        // 1090 MHz at 2 MS/s (tolerance 1 MHz) - the ADS-B case itself.
        const std::vector<CascadePreset> presets = {bandPreset(1090.0e6)};
        CHECK(autoPresetIndexOnStart(presets, 1090.5e6, 0.0, 2.0e6) == -1);
    }
    {
        // OUTSIDE a band preset's tolerance: apply preset 0. Device parked at
        // 100 MHz, 1090 MHz band preset at 2 MS/s (tolerance 1 MHz) - 990 MHz
        // away is nowhere near it.
        const std::vector<CascadePreset> presets = {bandPreset(1090.0e6)};
        CHECK(autoPresetIndexOnStart(presets, 100.0e6, 0.0, 2.0e6) == 0);
    }
    {
        // SEVERAL PRESETS, receiver inside the THIRD (index 2): still -1, not
        // "outside the first two so apply preset 0" - any match means the
        // decoder is already listening for this plugin.
        const std::vector<CascadePreset> presets = {
            audioPreset(10.0e6, 10000.0),
            audioPreset(20.0e6, 10000.0),
            audioPreset(30.0e6, 10000.0),
        };
        CHECK(autoPresetIndexOnStart(presets, 30.0e6, 0.0, 0.0) == -1);
        // And truly outside all three: preset 0, not preset 2.
        CHECK(autoPresetIndexOnStart(presets, 99.0e6, 0.0, 0.0) == 0);
    }
    {
        // ZERO DEVICE RATE against a band preset: no source open (or one that
        // has not answered a rate yet) collapses the tolerance to zero rather
        // than crashing or accepting anything as "inside" - so this must
        // still say "apply preset 0" rather than -1, and only an EXACT
        // landing on the preset's own frequency reads as already there.
        const std::vector<CascadePreset> presets = {bandPreset(1090.0e6)};
        CHECK(autoPresetIndexOnStart(presets, 100.0e6, 0.0, 0.0) == 0);
        CHECK(autoPresetIndexOnStart(presets, 1090.0e6, 0.0, 0.0) == -1);
    }

    // --- autoPresetTriggersOnWindowClick: the DECODE-row gesture ---------------
    {
        CascadePreset ps = audioPreset(439.9875e6, 12500.0);
        ps.flags = CASCADE_PRESET_KEEP_TUNED_ON_START | CASCADE_PRESET_FLAT_AUDIO;
        // Already on a declared channel must still apply the required demod settings.
        CHECK(autoPresetIndexOnStart({ps}, 439.9875e6, 0.0, 2.4e6) == 0);
        // A manually tuned UK channel requires no saved preset first.
        CHECK(autoPresetIndexOnStart({ps}, 153.0e6, 350000.0, 2.4e6) == 0);
        cascade::core::UserPreset saved{};
        saved.frequencyHz = 100.0e6;
        const auto candidates = cascade::gui::autoPresetCandidates({saved}, {ps});
        CHECK(!candidates.empty());
        CHECK(candidates.at(0).flags == ps.flags);
        CHECK(candidates.at(0).bandwidthHz == 12500.0);
    }

    {
        // SHOWN BY CLICK: a row pressed while its window was hidden - the
        // gesture this feature exists to catch.
        CHECK(autoPresetTriggersOnWindowClick(true, false) == true);
        // HIDDEN BY CLICK: the same row, pressed while already shown - a
        // close, not a "give me this plugin". RED WHEN this collapses to a
        // bare `clicked`, which would re-apply a preset on every close too.
        CHECK(autoPresetTriggersOnWindowClick(true, true) == false);
        // NO CLICK THIS FRAME, window currently hidden - an ordinary frame
        // nobody touched the row on.
        CHECK(autoPresetTriggersOnWindowClick(false, false) == false);
        // NO CLICK THIS FRAME, window currently shown - covers a
        // restored-at-startup window too: nothing ever calls this without a
        // click, but if it were, "already shown, nobody clicked" must still
        // say no rather than retuning on every frame a window stays open.
        CHECK(autoPresetTriggersOnWindowClick(false, true) == false);
    }

    // --- digitPlaceHz: the ten cells, most significant first ------------------
    {
        CHECK(kFreqDigitCells == 10);
        CHECK(digitPlaceHz(0) == 1.0e9);   // leftmost cell: 1 GHz
        CHECK(digitPlaceHz(1) == 1.0e8);
        CHECK(digitPlaceHz(2) == 1.0e7);
        CHECK(digitPlaceHz(3) == 1.0e6);
        CHECK(digitPlaceHz(4) == 1.0e5);
        CHECK(digitPlaceHz(5) == 1.0e4);
        CHECK(digitPlaceHz(6) == 1.0e3);
        CHECK(digitPlaceHz(7) == 1.0e2);
        CHECK(digitPlaceHz(8) == 1.0e1);
        CHECK(digitPlaceHz(9) == 1.0e0);   // rightmost cell: 1 Hz
        // A decade ladder, most to least significant.
        for (int i = 1; i < kFreqDigitCells; ++i) {
            CHECK(digitPlaceHz(i) == digitPlaceHz(i - 1) / 10.0);
        }
    }

    // --- stepDigit: one step, either way, clamped at 0 Hz ----------------------
    {
        // AN ORDINARY STEP, most and least significant cell alike.
        CHECK(stepDigit(1000.0, 0, true) == 1000.0 + 1.0e9);
        CHECK(stepDigit(1000.0, 9, true) == 1001.0);
        CHECK(stepDigit(1000.0, 9, false) == 999.0);

        // A STEP DOWN BELOW ZERO CLAMPS TO 0 - a tune may never ask the
        // source for a negative centre. RED WHEN this goes negative instead.
        CHECK(stepDigit(0.0, 9, false) == 0.0);
        CHECK(stepDigit(5.0, 6, false) == 0.0);  // 5 Hz down a whole kHz place

        // A STEP UP FROM 999,999,999 INTO THE 1 GHz CELL: the rightmost
        // cell's own step still carries into the next figure - this is plain
        // double arithmetic, not per-digit carrying, so it works the same as
        // any other addition.
        CHECK(stepDigit(999999999.0, 9, true) == 1000000000.0);

        // A STEP UP AT THE TOP CELL has nowhere to clamp - it simply grows.
        CHECK(stepDigit(9000000000.0, 0, true) == 10000000000.0);
    }

    // --- the plate's own pinned size -----------------------------------------
    // Ten 28-unit tubes with nine 6-unit gaps (280 + 54) inside a bezel padded
    // 5 a side, on a plate padded 10 a side: 364 wide - the compact cut the
    // owner asked for ("we don't want to affect the size of the top bar -
    // it's perfect the way we have it"), which app_window.cpp places its
    // second divider from. Top to bottom: 5 of padding, the 12-unit name
    // plate strip, a 4 gap, the bezel (4 + 40 tube + 4 + 30 switch + 4 =
    // 82), a 4 gap, the 9-unit footer and 5 of padding: 121 tall, inside the
    // 160-unit bar the deck has always had. drawToolbar's static_asserts
    // check the plate against its divider and the bar from these two
    // numbers, so a change here shows up here first.
    {
        CHECK_NEAR(kFreqTubeH, 40.0f, 1.0e-4f);
        CHECK_NEAR(kFreqBezelW, 344.0f, 1.0e-4f);
        CHECK_NEAR(kFreqBezelH, 82.0f, 1.0e-4f);
        CHECK_NEAR(kFreqPlateW, 364.0f, 1.0e-4f);
        CHECK_NEAR(kFreqPlateH, 121.0f, 1.0e-4f);
    }

    // --- freqCellLeftX: one column, shared by the tube and its switch ---------
    {
        // Cell 0 sits one plate padding and one bezel padding in from the
        // plate's own left edge: 10 + 5.
        CHECK_NEAR(freqCellLeftX(0.0f, 0, 1.0f), 15.0f, 1.0e-4f);
        // Cell 9 (the last), at scale 1: 15 + 9 * (28 + 6) = 321.
        CHECK_NEAR(freqCellLeftX(0.0f, 9, 1.0f), 321.0f, 1.0e-4f);
        // The whole row translates with the plate's own origin.
        CHECK_NEAR(freqCellLeftX(100.0f, 0, 1.0f), 115.0f, 1.0e-4f);
        // And scales with the bar - every term above times 0.8.
        CHECK_NEAR(freqCellLeftX(0.0f, 9, 0.8f), 256.8f, 1.0e-3f);
        // The last tube ends one bezel padding short of the bezel's right
        // edge, which is one plate padding short of the plate's - the row
        // and the plate agree on where the plate ends.
        CHECK_NEAR(freqCellLeftX(0.0f, 9, 1.0f) + kFreqCellW + kFreqBezelPadX + kFreqPlatePadX,
                   kFreqPlateW, 1.0e-4f);
    }

    // --- tubeRectForCell: the glass, in its column ---------------------------
    {
        // CELL 0 at scale 1: the bezel's top-left (10, 21) plus its own
        // padding (5, 4), kFreqCellW wide and kFreqTubeH tall.
        const FreqRect t0 = tubeRectForCell(0.0f, 0.0f, 0, 1.0f);
        CHECK_NEAR(t0.x0, 15.0f, 1.0e-4f);
        CHECK_NEAR(t0.y0, 25.0f, 1.0e-4f);
        CHECK_NEAR(t0.x1 - t0.x0, kFreqCellW, 1.0e-4f);
        CHECK_NEAR(t0.y1 - t0.y0, kFreqTubeH, 1.0e-4f);
        // CELL 9: the same row, the last column.
        const FreqRect t9 = tubeRectForCell(0.0f, 0.0f, 9, 1.0f);
        CHECK_NEAR(t9.x0, 321.0f, 1.0e-4f);
        CHECK_NEAR(t9.y0, t0.y0, 1.0e-4f);
        // At scale 0.8 everything scales together.
        const FreqRect s9 = tubeRectForCell(0.0f, 0.0f, 9, 0.8f);
        CHECK_NEAR(s9.x0, 256.8f, 1.0e-3f);
        CHECK_NEAR(s9.y0, 25.0f * 0.8f, 1.0e-3f);
        CHECK_NEAR(s9.x1 - s9.x0, kFreqCellW * 0.8f, 1.0e-4f);
        CHECK_NEAR(s9.y1 - s9.y0, kFreqTubeH * 0.8f, 1.0e-4f);
        // The plate's own origin carries through unchanged (396, 20 is where
        // drawToolbar actually puts it at scale 1).
        const FreqRect o0 = tubeRectForCell(396.0f, 20.0f, 0, 1.0f);
        CHECK_NEAR(o0.x0, 396.0f + 15.0f, 1.0e-4f);
        CHECK_NEAR(o0.y0, 20.0f + 25.0f, 1.0e-4f);
    }

    // --- switchRectForCell: the layout fact behind the toggle switches --------
    //
    // An earlier cut of the digit keys got exactly this wrong once (a click on
    // the visible key did nothing; a click elsewhere fired a different cell's
    // key), because the button and the ink beside it were two separate
    // calculations that had drifted apart. switchRectForCell is ONE
    // calculation, called for both the InvisibleButton and the drawing that
    // follows it, so a half's ink and its hit box cannot disagree.
    {
        // CELL 0, UPPER HALF, scale 1: kFreqTubeSwitchGap below the tube's own
        // bottom edge, the full cell width, kFreqSwitchHalfH tall.
        const FreqRect t0 = tubeRectForCell(0.0f, 0.0f, 0, 1.0f);
        const FreqRect r0u = switchRectForCell(0.0f, 0.0f, 0, true, 1.0f);
        CHECK_NEAR(r0u.x0, t0.x0, 1.0e-4f);  // the SAME column as its tube
        CHECK_NEAR(r0u.x1, t0.x1, 1.0e-4f);
        CHECK_NEAR(r0u.y0, t0.y1 + kFreqTubeSwitchGap, 1.0e-4f);
        CHECK_NEAR(r0u.y0, 69.0f, 1.0e-4f);  // 25 + 40 + 4
        CHECK_NEAR(r0u.y1, r0u.y0 + kFreqSwitchHalfH, 1.0e-4f);

        // CELL 0, LOWER HALF: same column, directly beneath - the two tile the
        // whole switch area with NO GAP and NO OVERLAP: the lower half's top
        // edge is exactly the upper half's bottom edge.
        const FreqRect r0l = switchRectForCell(0.0f, 0.0f, 0, false, 1.0f);
        CHECK_NEAR(r0l.x0, r0u.x0, 1.0e-4f);
        CHECK_NEAR(r0l.x1, r0u.x1, 1.0e-4f);
        CHECK_NEAR(r0l.y0, r0u.y1, 1.0e-4f);  // RED WHEN a gap or overlap opens up
        CHECK_NEAR(r0l.y1, r0u.y1 + kFreqSwitchHalfH, 1.0e-4f);
        // The whole switch (both halves) is exactly kFreqSwitchH tall.
        CHECK_NEAR(r0l.y1 - r0u.y0, kFreqSwitchH, 1.0e-4f);
        // ...and ends one bezel padding above the bezel's own foot, which is
        // the plate's foot less the footer and its gap and the bottom padding.
        CHECK_NEAR(r0l.y1 + kFreqBezelPadY, kFreqBezelY + kFreqBezelH, 1.0e-4f);

        // TUBE AND SWITCH SHARE ONE CENTRE LINE: the lever stands directly
        // under the digit it steps.
        CHECK_NEAR((r0u.x0 + r0u.x1) * 0.5f, (t0.x0 + t0.x1) * 0.5f, 1.0e-4f);

        // CELL 9 (the last; "the 10 kHz cell" is cell 5 between these two):
        // same Y as cell 0's halves (the whole row runs at one Y), but the
        // LAST column's X, centred on ITS tube.
        const FreqRect t9 = tubeRectForCell(0.0f, 0.0f, 9, 1.0f);
        const FreqRect r9u = switchRectForCell(0.0f, 0.0f, 9, true, 1.0f);
        const FreqRect r9l = switchRectForCell(0.0f, 0.0f, 9, false, 1.0f);
        CHECK_NEAR(r9u.x0, 321.0f, 1.0e-4f);
        CHECK_NEAR((r9u.x0 + r9u.x1) * 0.5f, (t9.x0 + t9.x1) * 0.5f, 1.0e-4f);
        CHECK_NEAR(r9u.y0, r0u.y0, 1.0e-4f);  // same upper row
        CHECK_NEAR(r9l.y0, r0l.y0, 1.0e-4f);  // same lower row
        CHECK(r9u.x0 > r0u.x0);               // a different column from cell 0
        CHECK_NEAR(r9l.y0, r9u.y1, 1.0e-4f);  // tiles here too - no gap, no overlap

        // AT SCALE 0.8: every one of the above scales together - width,
        // height and both halves' Y all move by the same factor, so a shrunk
        // bar cannot separate a switch's ink from its own hit box either, and
        // the halves still tile with no gap.
        const FreqRect s0u = switchRectForCell(0.0f, 0.0f, 0, true, 0.8f);
        const FreqRect s0l = switchRectForCell(0.0f, 0.0f, 0, false, 0.8f);
        CHECK_NEAR(s0u.x1 - s0u.x0, kFreqCellW * 0.8f, 1.0e-4f);
        CHECK_NEAR(s0u.y1 - s0u.y0, kFreqSwitchHalfH * 0.8f, 1.0e-4f);
        CHECK_NEAR(s0u.y0, 69.0f * 0.8f, 1.0e-4f);
        CHECK_NEAR(s0l.y0, s0u.y1, 1.0e-4f);  // still tiles at scale 0.8
        CHECK_NEAR(s0l.y1 - s0u.y0, kFreqSwitchH * 0.8f, 1.0e-4f);

        // THE PLATE'S OWN ORIGIN CARRIES THROUGH UNCHANGED - a switch on a
        // plate drawn away from (0,0) sits at the plate's origin plus the same
        // offsets measured above, never at those offsets alone.
        const FreqRect o0u = switchRectForCell(396.0f, 20.0f, 0, true, 1.0f);
        CHECK_NEAR(o0u.x0, 396.0f + 15.0f, 1.0e-4f);
        CHECK_NEAR(o0u.y0, 20.0f + 69.0f, 1.0e-4f);
    }

    // --- the meters are on the deck at first launch ---------------------------
    // The owner's complaint on 0.89.0: "on first launch you don't see the
    // sample rate or the frame time meters". The bar a fresh install opens
    // with is kFirstLaunchBarW (1282 client, 25 of cabinet a side), and the
    // old rule wanted kCoreW + 2 meters + 110 of slack - 1320 with the knob's
    // 958-unit cluster - so the meters were dropped until the window was
    // widened. RED WHEN the slack comes back: put the rule's 110 back and
    // the first assertion fails.
    //
    // 0.99.74 CHANGED THE ARITHMETIC, NOT THE PROMISE. The GAIN and SQUELCH dials
    // made the cluster 999 units (888 before), so at scale 1 the meters need a bar
    // of 1313 and the first-launch bar is 1232: the meters are kept on it by
    // drawing the deck smaller (deckScale), 918/999 = 0.919 of its size, instead of
    // being dropped. Every pin below that said "the first-launch bar fits at scale
    // 1" now says "fits at the scale the deck is drawn at".
    {
        std::printf("  the two meters fit the bar a fresh install opens with\n");
        CHECK_NEAR(kDeckCoreW, 999.0f, 1.0e-4f);  // was 888: GAIN and SQUELCH dials, 0.99.74
        CHECK(kDeckMinWindowW == 624);
        CHECK_NEAR(kFirstLaunchBarW, 1232.0f, 1.0e-4f);
        // At full size they no longer fit the first-launch bar...
        CHECK(!metersFitOnBar(kFirstLaunchBarW, kDeckCoreW));
        // ...and do at the scale the deck is drawn at there.
        const cascade::gui::CounterLayout todayLayout{1, true};
        const float firstScale = cascade::gui::deckScale(kFirstLaunchBarW, todayLayout, 0.57f);
        CHECK_NEAR(firstScale, (kFirstLaunchBarW - cascade::gui::kDeckMeterReserve) / kDeckCoreW,
                   1.0e-5f);
        CHECK_NEAR(firstScale, 0.9189f, 1.0e-3f);
        CHECK(cascade::gui::deckMetersFit(kFirstLaunchBarW, todayLayout, firstScale));

        // ...and not at the narrowest window run() allows, where the bar is at
        // most the client less the cabinet's minimum inset: the meters would
        // have to stand on the volume dial.
        const float minBarW = static_cast<float>(kDeckMinWindowW) - 2.0f * 25.0f;
        CHECK(!metersFitOnBar(minBarW, kDeckCoreW));
        CHECK(!metersFitOnBar(static_cast<float>(kDeckMinWindowW), kDeckCoreW));

        // THE EXACT THRESHOLD: the narrowest bar that shows them is the one
        // where the first meter's left edge clears the cluster by exactly
        // kMeterCoreClearance; one unit narrower and they go.
        const float threshold =
            kDeckCoreW + kMeterCoreClearance + 2.0f * kMeterW + kMeterGap + kMeterRightMargin;
        CHECK_NEAR(threshold, 1313.0f, 1.0e-4f);  // was 1202; 999 + 314
        CHECK(metersFitOnBar(threshold, kDeckCoreW));
        CHECK(!metersFitOnBar(threshold - 1.0f, kDeckCoreW));
        // The first-launch bar is NARROWER than the full-size threshold now: that
        // gap is what the scale closes.
        CHECK(threshold > kFirstLaunchBarW);

        // THE FLOAT EDGE (0.99.74): deckScale shrinks the deck until the meters JUST fit, so the
        // cluster as drawn lands exactly on the clearance, and a product a hair over it must
        // still count as fitting - the mute banner asks THIS rule where the middle ends, and
        // "no meters" here while the bar draws them handed it the strip they stand in (the sweep
        // below found it at the enlarged counter, bar 1030). A real overlap is still refused.
        CHECK(metersFitOnBar(1036.0f, 722.0004f));
        CHECK(!metersFitOnBar(1036.0f, 722.002f));

        // NO OVERLAP WITH THE LAST DIAL at that narrowest showing width: the
        // first meter starts at or past the cluster's end plus its clearance,
        // and the second meter keeps the right margin behind it.
        CHECK(meter1XOnBar(threshold) >= kDeckCoreW + kMeterCoreClearance);
        CHECK_NEAR(meter1XOnBar(threshold), kDeckCoreW + kMeterCoreClearance, 1.0e-4f);
        CHECK_NEAR(meter2XOnBar(threshold) - meter1XOnBar(threshold), kMeterW + kMeterGap,
                   1.0e-4f);
        CHECK_NEAR(threshold - (meter2XOnBar(threshold) + kMeterW), kMeterRightMargin, 1.0e-4f);
        // At the first-launch width the meters sit clear of the cluster AS DRAWN
        // there (scaled), never closer than the clearance.
        CHECK(meter1XOnBar(kFirstLaunchBarW) >= kDeckCoreW * firstScale + kMeterCoreClearance - 1.0e-3f);
    }

    // --- THE KNOB ROW: GAIN, SQUELCH, VOLUME (0.99.74) -------------------------------
    // The tester: "I would put these knobs in the order of gain, squelch and volume just as that is
    // the order the signal goes through the system." Three dials of one size, left to right, past the
    // counter's divider, each inside the fixed cluster, the AUTO keys under the first two inside the
    // bar - for every counter layout, because the dials follow the divider the plate pushes right.
    {
        using cascade::gui::CounterLayout;
        std::printf("  the knob row: gain < squelch < volume, one size, all inside the cluster\n");
        CHECK_NEAR(cascade::gui::kDeckKnobR, 22.0f, 1.0e-4f);      // was 26 (the volume dial alone)
        CHECK_NEAR(cascade::gui::kDeckKnobPitch, 72.0f, 1.0e-4f);
        CHECK_NEAR(cascade::gui::kDeckKnobTickR, 1.38f, 1.0e-4f);  // drawBrassKnob's tick arc
        for (const CounterLayout& c : {CounterLayout{1, true}, CounterLayout{1, false},
                                       CounterLayout{2, false}, CounterLayout{2, true}}) {
            const float g = cascade::gui::deckGainCx(c);
            const float s = cascade::gui::deckSquelchCx(c);
            const float v = cascade::gui::deckVolumeCx(c);
            CHECK(g < s && s < v);
            CHECK_NEAR(s - g, cascade::gui::kDeckKnobPitch, 1.0e-4f);
            CHECK_NEAR(v - s, cascade::gui::kDeckKnobPitch, 1.0e-4f);
            // The first dial's tick arc is clear of the counter's divider, and the plate
            // before it; the pitch leaves the tick arcs of neighbours apart (they would
            // touch at 2 * 1.38 * 22 = 60.7).
            const float reach = cascade::gui::kDeckKnobTickR * cascade::gui::kDeckKnobR;
            CHECK(g - reach >= cascade::gui::deckCounterDividerX(c) + 12.0f);
            CHECK(cascade::gui::kDeckKnobPitch - 2.0f * reach >= 10.0f);
            // The last dial's tick arc and its edge pad end inside the cluster, with under a
            // unit to spare (kDeckCoreW is that sum rounded UP to a whole unit).
            const float end = v + reach + cascade::gui::kDeckKnobEdgePad;
            CHECK(end <= cascade::gui::deckCoreW(c) + 1.0e-3f);
            CHECK(cascade::gui::deckCoreW(c) - end < 1.0f);
        }
        // The cluster is the divider at the 1x plate plus the row: 772 + 46 + 144 + 30.36 + 6.
        CHECK_NEAR(cascade::gui::deckCounterDividerX(CounterLayout{1, true}), 772.0f, 1.0e-4f);
        CHECK_NEAR(cascade::gui::deckGainCx(CounterLayout{1, true}), 818.0f, 1.0e-4f);
        CHECK_NEAR(cascade::gui::deckSquelchCx(CounterLayout{1, true}), 890.0f, 1.0e-4f);
        CHECK_NEAR(cascade::gui::deckVolumeCx(CounterLayout{1, true}), 962.0f, 1.0e-4f);
        // Down the bar: caption, dial, reading, key, in that order and inside 160 with the
        // foot rail's room (the static_asserts in tune_control.hpp hold the same at compile
        // time; this holds the numbers a reader sees).
        const float cy = cascade::gui::kDeckKnobCy;
        const float r = cascade::gui::kDeckKnobR;
        CHECK(cascade::gui::kDeckKnobCaptionY + 14.0f < cy - cascade::gui::kDeckKnobTickR * r);
        CHECK(cy + r < cascade::gui::kDeckKnobReadingY);
        CHECK(cascade::gui::kDeckKnobReadingY + 22.4f <= cascade::gui::kDeckAutoKeyY);
        CHECK(cascade::gui::kDeckAutoKeyY + cascade::gui::kDeckAutoKeyH + 3.0f <= cascade::gui::kDeckBarH - 3.0f);
        CHECK_NEAR(cascade::gui::kDeckAutoKeyW, 2.0f * r, 1.0e-4f);
        // THE FLOOR: the cluster at the bar's smallest scale fits the narrowest window run()
        // allows less the cabinet's 54: 0.57 * 998.36 = 569.1 <= 570. (app_window.cpp holds the
        // same with a static_assert on its own copy of the floor.)
        const float rowEnd = cascade::gui::deckVolumeCx(CounterLayout{1, true}) +
                             cascade::gui::kDeckKnobTickR * r + cascade::gui::kDeckKnobEdgePad;
        CHECK_NEAR(rowEnd, 998.36f, 1.0e-3f);
        CHECK(rowEnd * 0.57f <= static_cast<float>(kDeckMinWindowW) - 54.0f);
        // ...and 0.58 would not: the floor is the largest to two places that fits.
        CHECK(rowEnd * 0.58f > static_cast<float>(kDeckMinWindowW) - 54.0f);
        // At the narrowest bar the window allows the deck is drawn at the floor: the cluster
        // is inside it.
        {
            const float bar = static_cast<float>(kDeckMinWindowW) - 54.0f;
            const float s = cascade::gui::deckScale(bar, CounterLayout{1, true}, 0.57f);
            CHECK(s >= 0.57f - 1.0e-6f);
            CHECK(rowEnd * s <= bar + 1.0e-3f);
        }
    }

    // --- THE COUNTER'S SIZE AND ITS SWITCHES (themes, 2026-09-25) -----------------
    // Bench Classic XL doubles the figures and puts the tuner switches away;
    // the user can set either on any theme. Four layouts, and each must (a)
    // leave today's plate exactly as it was, (b) draw its figures genuinely
    // larger rather than the same tube stretched, and (c) keep every deck part
    // - lamps, counter, volume dial and BOTH meters - on the bar a fresh
    // 1280 x 720 window opens with, without one standing on another.
    {
        using cascade::gui::CounterLayout;
        std::printf("  the counter's four layouts: today unchanged, 2x genuinely larger, "
                    "nothing hidden at 1280 x 720\n");
        const CounterLayout today{1, true};
        const CounterLayout bare{1, false};
        const CounterLayout big{2, false};
        const CounterLayout bigSwitched{2, true};

        // (a) TODAY'S PLATE, number for number, and the default layout IS today.
        CHECK_NEAR(cascade::gui::counterPlateW(today), kFreqPlateW, 1.0e-4f);
        CHECK_NEAR(cascade::gui::counterPlateH(today), kFreqPlateH, 1.0e-4f);
        CHECK_NEAR(cascade::gui::counterPlateW(CounterLayout{}), kFreqPlateW, 1.0e-4f);
        for (int i = 0; i < kFreqDigitCells; ++i) {
            const FreqRect a = tubeRectForCell(396.0f, 20.0f, i, 0.8f);
            const FreqRect b = tubeRectForCell(396.0f, 20.0f, i, 0.8f, today);
            CHECK(a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1);
            for (const bool up : {true, false}) {
                const FreqRect c = switchRectForCell(396.0f, 20.0f, i, up, 0.8f);
                const FreqRect d = switchRectForCell(396.0f, 20.0f, i, up, 0.8f, today);
                CHECK(c.x0 == d.x0 && c.y0 == d.y0 && c.x1 == d.x1 && c.y1 == d.y1);
            }
        }
        CHECK_NEAR(cascade::gui::deckCoreW(today), kDeckCoreW, 1.0e-4f);
        CHECK_NEAR(cascade::gui::deckBarH(today), 160.0f, 1.0e-4f);

        // WITHOUT THE SWITCHES the bezel loses exactly the switch area and the
        // gap above it, and nothing else moves.
        CHECK_NEAR(cascade::gui::counterPlateH(bare),
                   kFreqPlateH - kFreqSwitchH - kFreqTubeSwitchGap, 1.0e-4f);
        CHECK_NEAR(cascade::gui::counterPlateW(bare), kFreqPlateW, 1.0e-4f);

        // (b) GENUINELY LARGER: the tube is twice as tall (the figure is sized
        // from the tube's height), wider, and the ten stay in order with the
        // plate's gap between neighbours and inside the bezel and the plate.
        for (const CounterLayout& c : {big, bigSwitched}) {
            const FreqRect t0 = tubeRectForCell(0.0f, 0.0f, 0, 1.0f, c);
            CHECK_NEAR(t0.y1 - t0.y0, 2.0f * kFreqTubeH, 1.0e-4f);
            CHECK(t0.x1 - t0.x0 > kFreqCellW);
            for (int i = 0; i < kFreqDigitCells; ++i) {
                const FreqRect t = tubeRectForCell(0.0f, 0.0f, i, 1.0f, c);
                CHECK(t.x0 >= kFreqPlatePadX);
                CHECK(t.x1 <= cascade::gui::counterPlateW(c) - kFreqPlatePadX);
                CHECK(t.y1 <= cascade::gui::counterPlateH(c));
                if (i > 0) {
                    const FreqRect p = tubeRectForCell(0.0f, 0.0f, i - 1, 1.0f, c);
                    CHECK(t.x0 - p.x1 >= 6.0f - 1.0e-4f);
                }
                if (c.switches) {
                    // The switch halves stand under their own tube, inside the plate.
                    const FreqRect u = switchRectForCell(0.0f, 0.0f, i, true, 1.0f, c);
                    const FreqRect d = switchRectForCell(0.0f, 0.0f, i, false, 1.0f, c);
                    CHECK(u.y0 >= t.y1 + kFreqTubeSwitchGap - 1.0e-4f);
                    CHECK_NEAR(u.y1, d.y0, 1.0e-4f);
                    CHECK(d.y1 <= cascade::gui::counterPlateH(c));
                    CHECK(u.x0 >= t.x0 - 1.0e-4f && u.x1 <= t.x1 + 1.0e-4f);
                }
            }
        }

        // (c) THE DECK AT FIRST LAUNCH, and wider. For every layout: the plate
        // stands inside the bar, clear of the master divider and of the volume
        // dial; the dial stays inside the cluster; the meters are ON the bar
        // and clear of the cluster; and the figures are no smaller than today's.
        //
        // 0.99.74: the meters now fit at the first-launch bar PARTLY THROUGH THE SHRINK for
        // every layout, not only the enlarged ones (the GAIN and SQUELCH dials made today's
        // cluster 999 units, 1313 with the meters against the 1232 bar), so the
        // "figures are no smaller than today's" and "full size" pins below say what is now
        // true: today's 1x counter is drawn at 918/999 = 0.919 of its size at that bar and at
        // full size from 1313; the enlarged one is still larger than today's at the same window.
        for (const float barW : {kFirstLaunchBarW, 1552.0f, 1870.0f}) {
            for (const CounterLayout& c : {today, bare, big, bigSwitched}) {
                const float s = cascade::gui::deckScale(barW, c, 0.57f);
                CHECK(s > 0.0f && s <= 1.0f);
                const float plateL = (cascade::gui::kDeckMasterDividerX + 12.0f) * s;
                const float plateR = plateL + cascade::gui::counterPlateW(c) * s;
                const float plateB = (cascade::gui::kDeckPlateTopY + cascade::gui::counterPlateH(c)) * s;
                CHECK(plateB <= cascade::gui::deckBarH(c) * s + 1.0e-3f);
                // The bar is never drawn taller than today's 160 units: the
                // body below keeps its height whatever the counter wears.
                CHECK(cascade::gui::deckBarH(c) * s <= 160.0f + 1.0e-3f);
                // The FIRST dial's tick arc is clear of the plate; the LAST one's, with its edge
                // pad, is inside the cluster (the three dials since 0.99.74; it was one dial,
                // 26 units out either side of deckVolumeCx).
                const float reach = cascade::gui::kDeckKnobTickR * cascade::gui::kDeckKnobR;
                const float dialL = (cascade::gui::deckGainCx(c) - reach) * s;
                const float dialR = (cascade::gui::deckVolumeCx(c) + reach) * s;
                CHECK(plateR < dialL);
                CHECK(dialR <= cascade::gui::deckCoreW(c) * s);
                const bool meters = cascade::gui::deckMetersFit(barW, c, s);
                if (!meters) {
                    std::printf("  meters dropped at bar %.0f for %dx%s (scale %.3f)\n", barW,
                                c.scale, c.switches ? " with switches" : "", s);
                }
                CHECK(meters);
                CHECK(meter1XOnBar(barW) >= cascade::gui::deckCoreW(c) * s + kMeterCoreClearance - 1.0e-3f);
                const FreqRect t = tubeRectForCell(0.0f, 0.0f, 0, s, c);
                if (c.scale == 2) {
                    // Larger than today's at the SAME window: 1.5 times the figure today's
                    // counter is drawn with at this bar (the old pin was 1.5 times the
                    // unscaled 40, true while today's was drawn at full size here).
                    const float todayS = cascade::gui::deckScale(barW, today, 0.57f);
                    const FreqRect t1 = tubeRectForCell(0.0f, 0.0f, 0, todayS, today);
                    CHECK(t.y1 - t.y0 >= 1.5f * (t1.y1 - t1.y0));
                    // ...and still genuinely large, in absolute terms.
                    CHECK(t.y1 - t.y0 >= 1.5f * kFreqTubeH);
                    // (Classic XL's own layout; with its switches the plate
                    // is drawn to the bar's height instead - see deckScale.)
                    if (barW >= 1552.0f && !c.switches) { CHECK_NEAR(s, 1.0f, 1.0e-4f); }
                } else if (barW >= 1313.0f) {
                    // Room for the 999-unit cluster and both meters (1313): full size, and
                    // figures no smaller than today's.
                    CHECK_NEAR(s, 1.0f, 1.0e-4f);
                    CHECK(t.y1 - t.y0 >= kFreqTubeH - 1.0e-4f);
                } else {
                    // The first-launch bar: shrunk exactly as much as keeps both meters on it
                    // and no more - the figures lose 8%, not a tenth.
                    CHECK_NEAR(s, (barW - cascade::gui::kDeckMeterReserve) / kDeckCoreW, 1.0e-4f);
                    CHECK(t.y1 - t.y0 >= 0.9f * kFreqTubeH);
                }
            }
        }
        // At full size the meters rule is the unscaled one, exactly (an identity at scale 1): it
        // fails at the first-launch bar and just under 1313, and holds from 1313.
        CHECK(cascade::gui::deckMetersFit(kFirstLaunchBarW, today, 1.0f) ==
              metersFitOnBar(kFirstLaunchBarW, kDeckCoreW));
        CHECK(!cascade::gui::deckMetersFit(kFirstLaunchBarW, today, 1.0f));
        CHECK(cascade::gui::deckMetersFit(1312.0f, today, 1.0f) ==
              metersFitOnBar(1312.0f, kDeckCoreW));
        CHECK(!cascade::gui::deckMetersFit(1312.0f, today, 1.0f));
        CHECK(cascade::gui::deckMetersFit(1313.0f, today, 1.0f));
        CHECK_NEAR(cascade::gui::deckScale(1313.0f, today, 0.57f), 1.0f, 1.0e-5f);
        CHECK(cascade::gui::deckScale(1312.0f, today, 0.57f) < 1.0f);
        // The floor holds: however narrow the bar, never under the floor it was given.
        CHECK(cascade::gui::deckScale(300.0f, today, 0.57f) >= 0.57f - 1.0e-6f);
    }

    // --- the mute banner: the middle when there is room, under the counter otherwise
    // Same terms as the meters rule, so the banner cannot be told the middle
    // is free while the meters are standing in it.
    {
        std::printf("  the mute banner takes the middle only when 220 units of it are free\n");
        CHECK_NEAR(kMuteBannerMinW, 220.0f, 1.0e-4f);
        // At first launch the meters are on the bar and the middle between
        // the cluster and the first meter is only a few units wide: the
        // banner falls back under the counter rather than onto a meter.
        CHECK(muteBannerMiddleW(kFirstLaunchBarW, kDeckCoreW) < kMuteBannerMinW);
        CHECK(!muteBannerTakesTheMiddle(kFirstLaunchBarW, kDeckCoreW));
        // Just under the meters threshold there are no meters and the middle
        // runs to the bar's edge: 1312 - 12 - 999 - 12 = 289, enough. (The same
        // 289 as before 0.99.74, at 1201 with the 888-unit cluster: the arithmetic
        // is the cluster's width past the threshold, whatever the cluster is.)
        CHECK(muteBannerTakesTheMiddle(1312.0f, kDeckCoreW));
        CHECK_NEAR(muteBannerMiddleW(1312.0f, kDeckCoreW), 289.0f, 1.0e-4f);
        // A wide bar with the meters on it: the strip runs from the cluster
        // plus 12 (1011) to the first meter less one meter gap (barW - 318),
        // and takes the middle again once that reaches 220 - at 1549 exactly
        // (1438 with the 888-unit cluster: 111 more).
        CHECK(!muteBannerTakesTheMiddle(1548.0f, kDeckCoreW));
        CHECK(muteBannerTakesTheMiddle(1549.0f, kDeckCoreW));
        CHECK_NEAR(muteBannerMiddleW(1549.0f, kDeckCoreW), 220.0f, 1.0e-4f);
        CHECK(metersFitOnBar(1549.0f, kDeckCoreW));
        // The narrowest window: no meters, no room in the middle.
        CHECK(!muteBannerTakesTheMiddle(static_cast<float>(kDeckMinWindowW) - 50.0f,
                                        kDeckCoreW));
    }

    // --- the mute banner, wherever the middle is taken: never on a part of the deck ------
    // REPAIR ROUNDS (2026-09-25): the fallback was a fixed point on the counter's
    // own switch row and footer; then a place the banner was CLIPPED to, which
    // cut its "Stop plugin" key away. Every bar width from below the narrowest
    // window to a 2400-px one, all four counter layouts, three sentence lengths
    // and a short and a long key label: the key lies WHOLE inside its place and
    // the bar, is lettered at 13 px or more, and neither it nor the words touch
    // the transport, the master cluster, the counter plate, the volume dial or
    // the meters. (tests/test_mute_banner.cpp does the same with every
    // catalogue's real widths in every theme's typeface.)
    {
        std::printf("  the mute banner's key is whole, readable and on no part of the deck\n");
        using cascade::gui::CounterLayout;
        using cascade::gui::layoutMuteBanner;
        using cascade::gui::MuteBannerLayout;
        struct Box {
            float x0, y0, x1, y1;
        };
        const auto hit = [](const Box& a, const Box& b) {
            return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
        };
        const auto within = [](const Box& a, const Box& o) {
            return a.x0 >= o.x0 - 0.01f && a.y0 >= o.y0 - 0.01f && a.x1 <= o.x1 + 0.01f &&
                   a.y1 <= o.y1 + 0.01f;
        };
        const float lineH = 17.0f;
        const float padX = 8.0f;
        const float gap = 8.0f;
        const float meterH = 66.0f + lineH * 2.0f + 8.0f;
        // The banner at the sizes the application measures it at (17 px down to
        // 13), its widths here in proportion - the real, non-proportional ones
        // are test_mute_banner's.
        const auto sized = [&](float wordsW, float keyLabelW,
                               cascade::gui::MuteBannerSize* out) {
            float px[cascade::gui::kMuteBannerMaxSizes];
            const int n = cascade::gui::muteBannerSizes(lineH, px, cascade::gui::kMuteBannerMaxSizes);
            for (int i = 0; i < n; ++i) {
                out[i] = {px[i], wordsW * px[i] / lineH, keyLabelW * px[i] / lineH};
            }
            return n;
        };
        cascade::gui::MuteBannerSize sz[cascade::gui::kMuteBannerMaxSizes];
        int placed = 0;
        int bySlot[3] = {0, 0, 0};
        for (const CounterLayout layout : {CounterLayout{1, true}, CounterLayout{1, false},
                                           CounterLayout{2, false}, CounterLayout{2, true}}) {
            for (float barW = static_cast<float>(kDeckMinWindowW) - 50.0f; barW <= 2400.0f;
                 barW += 7.0f) {
                // 0.57, the floor app_window.cpp's kBarMinScale has had since 0.99.74 (0.62
                // before: the GAIN and SQUELCH dials made the cluster wider, and the floor
                // that keeps it inside the narrowest window fell with it).
                const float s = cascade::gui::deckScale(barW, layout, 0.57f);
                const float coreW = cascade::gui::deckCoreW(layout);
                const bool meters = cascade::gui::deckMetersFit(barW, layout, s);
                const float plateW = cascade::gui::counterPlateW(layout);
                const float plateH = cascade::gui::counterPlateH(layout);
                const float gainCx = cascade::gui::deckGainCx(layout);
                const float volCx = cascade::gui::deckVolumeCx(layout);
                const Box bar{0.0f, 0.0f, barW, cascade::gui::deckBarH(layout) * s};
                std::vector<Box> parts = {
                    {28.0f * s, 39.0f * s, 120.0f * s, 131.0f * s},     // the transport
                    {150.0f * s, 50.0f * s, 378.0f * s, 140.0f * s},    // MASTER, lamps, words
                    {396.0f * s, 20.0f * s, (396.0f + plateW) * s,      // the counter plate
                     (20.0f + plateH) * s},
                    // THE KNOB ROW (0.99.74): the three dials with their captions above and
                    // their AUTO keys and lamp strips below, one box a cell (half the pitch)
                    // either side of the outer dials' centres.
                    {(gainCx - 0.5f * cascade::gui::kDeckKnobPitch) * s,
                     cascade::gui::kDeckKnobCaptionY * s,
                     (volCx + 0.5f * cascade::gui::kDeckKnobPitch) * s,
                     (cascade::gui::kDeckAutoKeyY + cascade::gui::kDeckAutoKeyH) * s + 4.0f},
                };
                {
                    // The bias tee key under the lamp row, where it would stand.
                    const cascade::gui::FreqRect bk = cascade::gui::deckBiasKeyArea();
                    parts.push_back({bk.x0 * s, bk.y0 * s, bk.x1 * s, bk.y1 * s});
                }
                if (meters) {
                    // THE METERS AS drawToolbar DRAWS THEM: every measurement scaled with the
                    // deck (it was drawn in bar pixels once, and this model with it), face and
                    // gaps and margin, the top 28 units down - which is a bar pixel count only
                    // at scale 1. At the first-launch bar the deck is drawn at 0.92 (the
                    // enlarged counters at 0.77) and the faces stand correspondingly higher: a
                    // banner placed above "28 px" lies across them. (0.99.74.)
                    const float mw = kMeterW * s;
                    const float m2x = barW - kMeterRightMargin * s - mw;
                    const float m1x = m2x - kMeterGap * s - mw;
                    parts.push_back({m1x, 28.0f * s, m2x + mw, 28.0f * s + (meterH - 74.0f) + 74.0f * s});
                }
                for (const float wordsW : {120.0f, 277.0f, 560.0f}) {
                    for (const float keyLabelW : {70.0f, 135.0f}) {
                        const int nz = sized(wordsW, keyLabelW, sz);
                        // coreScaled TRUE FOR EVERY LAYOUT since 0.99.74: the 1x deck is drawn
                        // smaller than full size at the first-launch bar too (the meters), so
                        // "the cluster as drawn" is coreW * s whatever the counter.
                        const MuteBannerLayout l = layoutMuteBanner(
                            barW, s, coreW, true, meters, sz, nz, padX, gap);
                        ++placed;
                        ++bySlot[l.slot];
                        const Box place{l.x0, l.y0, l.x1, l.y1};
                        const Box key{l.keyX, l.keyY, l.keyX + l.keyW, l.keyY + l.keyH};
                        const Box words{l.wordsX, l.wordsY, l.wordsX + l.wordsDrawnW,
                                        l.wordsY + l.wordsPx};
                        const bool keyWhole = within(key, place) && within(key, bar);
                        const bool readable =
                            l.px >= 13.0f - 1.0e-3f && l.keyH >= 13.0f - 1.0e-3f &&
                            (l.wordsDrawnW <= 0.0f ||
                             (l.wordsPx >= 13.0f - 1.0e-3f && l.wordsPx <= l.px + 1.0e-3f));
                        const bool wordsIn = l.wordsDrawnW <= 0.0f || within(words, place);
                        bool clear = !(l.wordsDrawnW > 0.0f && hit(words, key));
                        for (const Box& part : parts) {
                            clear = clear && !hit(key, part) &&
                                    !(l.wordsDrawnW > 0.0f && hit(words, part));
                        }
                        if (!keyWhole || !readable || !wordsIn || !clear) {
                            std::printf("    layout %dx%s bar %.0f words %.0f key %.0f: slot %d "
                                        "key (%.1f,%.1f)-(%.1f,%.1f) %.1f px%s%s%s%s\n",
                                        layout.scale, layout.switches ? "+sw" : "", barW, wordsW,
                                        keyLabelW, l.slot, key.x0, key.y0, key.x1, key.y1,
                                        l.px, keyWhole ? "" : " CLIPPED",
                                        readable ? "" : " TOO SMALL",
                                        wordsIn ? "" : " WORDS OUT", clear ? "" : " ON A PART");
                        }
                        CHECK(keyWhole);
                        CHECK(readable);
                        CHECK(wordsIn);
                        CHECK(clear);
                        // A banner the middle holds is drawn there whole, at full size.
                        if (l.slot == 0) {
                            CHECK_NEAR(l.px, lineH, 1.0e-6f);
                            CHECK(l.wordsWhole);
                        }
                    }
                }
            }
        }
        std::printf("    %d placements: %d middle, %d over the meters, %d at the master head\n",
                    placed, bySlot[0], bySlot[1], bySlot[2]);
        // All three places are exercised, or the sweep proves less than it says.
        CHECK(bySlot[0] > 0 && bySlot[1] > 0 && bySlot[2] > 0);

        // TODAY AT 1920 x 1080 (a 1870 bar): the middle, exactly where it always
        // went - the words one item spacing past (cluster end + 12, 62). It was 1600 x 1000 (a
        // 1552 bar) until 0.99.74: the two extra dials made the cluster 999 units, the middle
        // between it and the meters is 111 narrower, and a one-decoder English banner (302 units
        // with its key) needs a bar of about 1631 to be given it.
        {
            const CounterLayout today{1, true};
            const int nz = sized(200.0f, 70.0f, sz);
            const MuteBannerLayout l =
                layoutMuteBanner(1870.0f, 1.0f, cascade::gui::deckCoreW(today), false,
                                 metersFitOnBar(1870.0f, kDeckCoreW), sz, nz, padX, gap);
            CHECK(l.slot == 0);
            CHECK_NEAR(l.wordsX, kDeckCoreW + cascade::gui::kMuteBannerEdgeClearance + gap, 1.0e-4f);
            CHECK_NEAR(l.wordsY, 62.0f, 1.0e-4f);
            CHECK_NEAR(l.keyX, l.wordsX + 200.0f + gap, 1.0e-4f);
            // ...and at 1600 x 1000 it is not given the middle any more, and is still whole and
            // clear of the meters (the sweep above holds the rest).
            const MuteBannerLayout narrower =
                layoutMuteBanner(1552.0f, 1.0f, cascade::gui::deckCoreW(today), true,
                                 metersFitOnBar(1552.0f, kDeckCoreW), sz, nz, padX, gap);
            CHECK(narrower.slot != 0);
        }
        // TODAY AT FIRST LAUNCH (1232), one decoder named in English (about 200
        // px of words, a 70-px key): not the middle, and the key at FULL size. The deck is
        // drawn at the scale that keeps both meters on this bar (0.919, since 0.99.74), and the
        // banner is measured against the cluster as drawn.
        {
            const CounterLayout today{1, true};
            const int nz = sized(200.0f, 70.0f, sz);
            const float firstScale = cascade::gui::deckScale(kFirstLaunchBarW, today, 0.57f);
            const MuteBannerLayout l = layoutMuteBanner(
                kFirstLaunchBarW, firstScale, cascade::gui::deckCoreW(today), true,
                cascade::gui::deckMetersFit(kFirstLaunchBarW, today, firstScale), sz, nz, padX, gap);
            CHECK(l.slot != 0);
            CHECK_NEAR(l.px, lineH, 1.0e-6f);
            CHECK(l.wordsWhole);
        }
    }

    // --- deviceScanAllowed: no device scan while a radio is open ---------------
    // THE 0.90.0 FIELD FAULT (NESDR SMArt v5, 2026-09-09): the tester opened
    // the Source section with the radio streaming, the child-process scan's
    // probe reset the dongle from outside, and twelve seconds later our next
    // control call died on a lock libusb had freed. RED WHEN the deviceOpen
    // term is dropped: the first assertion below then answers true.
    {
        std::printf("  the device scan waits for the radio to close\n");
        // A RADIO IS OPEN: refused, whatever else is going on.
        CHECK(!deviceScanAllowed(true, false, false));
        CHECK(!deviceScanAllowed(true, true, false));
        CHECK(!deviceScanAllowed(true, false, true));
        CHECK(!deviceScanAllowed(true, true, true));
        // NO RADIO, nothing in flight: the ordinary first scan.
        CHECK(deviceScanAllowed(false, false, false));
        // NO RADIO but a scan already running: one at a time (a second would
        // race its result into the same list).
        CHECK(!deviceScanAllowed(false, true, false));
        // NO RADIO INSTALLED YET but an open resolving on its worker: the
        // device is about to be open, and Device::make is inside the driver
        // stack right now.
        CHECK(!deviceScanAllowed(false, false, true));
    }

    // --- autoReopenDue: reopen once after an absorbed driver fault -------------
    {
        std::printf("  a driver fault reopens the radio once, never a wedged one\n");
        CHECK(asValue<double>(kSoapyReopenHoldoffSec) == 60.0);

        // THE FIELD CASE: dead by an absorbed fault, not wedged, nothing in
        // flight, never attempted - due now.
        CHECK(autoReopenDue(true, false, false, false, 176.0, -1.0));

        // NOT DEAD BY A FAULT: nothing to recover from. RED WHEN the function
        // ignores its first argument.
        CHECK(!autoReopenDue(false, false, false, false, 176.0, -1.0));

        // WEDGED: a thread of ours is still parked inside the module, and a
        // reopen would put a second one beside it. Never - even when every
        // other condition says yes. RED WHEN the abandonment term is dropped.
        CHECK(!autoReopenDue(true, true, false, false, 176.0, -1.0));
        CHECK(!autoReopenDue(true, true, false, false, 1000.0, 0.0));

        // AN OPEN OR A SCAN IN FLIGHT: wait for it (the reopen itself is an
        // open in flight, so this is also what stops it doubling).
        CHECK(!autoReopenDue(true, false, true, false, 176.0, -1.0));
        CHECK(!autoReopenDue(true, false, false, true, 176.0, -1.0));

        // THE HOLD-OFF. An attempt at t=100 holds every attempt off until
        // t=160 exactly; 159.999 is still inside it. RED WHEN the comparison
        // becomes <= or the hold-off is dropped.
        CHECK(!autoReopenDue(true, false, false, false, 100.0, 100.0));
        CHECK(!autoReopenDue(true, false, false, false, 159.999, 100.0));
        CHECK(autoReopenDue(true, false, false, false, 160.0, 100.0));
        CHECK(autoReopenDue(true, false, false, false, 1000.0, 100.0));

        // "NEVER ATTEMPTED" is any negative stamp, and an attempt at t=0 is a
        // real attempt (the first frame is not special).
        CHECK(autoReopenDue(true, false, false, false, 0.0, -1.0));
        CHECK(autoReopenDue(true, false, false, false, 0.5, -0.5));
        CHECK(!autoReopenDue(true, false, false, false, 30.0, 0.0));
    }

    // -----------------------------------------------------------------------
    // PREFER THE NATIVE DRIVER: which saved radio gets taken over, and which
    // must not be.
    //
    // The rule decides, without asking any hardware, whether a config that
    // says "SoapySDR, driver=rtlsdr" should be answered with FoxSDR's own
    // RTL-SDR driver instead. It gets that wrong in two directions and both
    // are bad in a way the user cannot diagnose: refusing to upgrade leaves
    // them on the libusb path every crash report in this product's first
    // month came from, and upgrading too eagerly hands them a DIFFERENT
    // DONGLE than the one they saved - a different antenna on a different
    // band, with nothing on screen to say so.
    // -----------------------------------------------------------------------
    {
        using cascade::gui::preferNativeFor;
        using cascade::source::NativeDeviceInfo;

        const std::vector<NativeDeviceInfo> two = {
            {"rtlsdr", "RTL2838UHIDIR (serial 00000001)", "serial=00000001"},
            {"rtlsdr", "NESDR SMArt v5 (serial 00000002)", "serial=00000002"},
        };
        const std::vector<NativeDeviceInfo> none;
        const std::vector<NativeDeviceInfo> hack = {
            {"hackrf", "HackRF One (serial 0000000000000000457863c82e1a51df)",
             "serial=0000000000000000457863c82e1a51df"},
        };

        // THE CASE THIS EXISTS FOR: a saved Soapy RTL-SDR with a serial, and
        // the same serial on the bus natively. RED WHEN the rule is removed.
        {
            const auto got = preferNativeFor("soapy", "driver=rtlsdr, serial=00000002", two);
            CHECK(got.has_value());
            CHECK(got->driver == "rtlsdr");
            CHECK(got->args == "serial=00000002");
        }

        // THE SECOND DONGLE IS NOT THE FIRST ONE. A saved serial that is not
        // on the bus gets NOTHING - never the other dongle. This is the check
        // that a "return the first row of that driver" shortcut fails.
        CHECK(!preferNativeFor("soapy", "driver=rtlsdr, serial=00000099", two).has_value());

        // NO SERIAL SAVED names no particular dongle, so the first row of
        // that driver is the honest answer to it. Every hand-written config
        // and most Soapy enumerations look like this.
        {
            const auto got = preferNativeFor("soapy", "driver=rtlsdr", two);
            CHECK(got.has_value());
            CHECK(got->args == "serial=00000001");
        }
        // ...and with nothing on the bus, still nothing.
        CHECK(!preferNativeFor("soapy", "driver=rtlsdr", none).has_value());

        // A DRIVER WE DO NOT DRIVE OURSELVES IS LEFT ALONE. The owner's B200
        // is the case that must never be touched.
        CHECK(!preferNativeFor("soapy", "driver=uhd, serial=3218C7A", two).has_value());
        CHECK(!preferNativeFor("soapy", "driver=lime", two).has_value());
        CHECK(!preferNativeFor("soapy", "", two).has_value());
        // ...and a driver we DO drive with no row of that driver on the bus is
        // still nothing: the Airspy key is known from 0.92.0, but this list
        // holds two RTL-SDRs.
        CHECK(!preferNativeFor("soapy", "driver=airspy", two).has_value());

        // A SAVED NATIVE DEVICE IS ALREADY NATIVE, and the generator and the
        // IQ file are not radios. Only "soapy" is upgraded.
        CHECK(!preferNativeFor("rtlsdr", "driver=rtlsdr, serial=00000001", two).has_value());
        CHECK(!preferNativeFor("siggen", "driver=rtlsdr", two).has_value());
        CHECK(!preferNativeFor("file", "driver=rtlsdr", two).has_value());

        // THE DRIVER KEY IS MATCHED CASE-INSENSITIVELY: a hand-edited
        // "driver=RTLSDR" is the same radio.
        CHECK(preferNativeFor("soapy", "driver=RTLSDR, serial=00000001", two).has_value());

        // A SAVED RTL-SDR MUST NOT BE ANSWERED WITH A HACKRF, which is what a
        // rule that matched on serial alone (or on nothing) would do.
        CHECK(!preferNativeFor("soapy", "driver=rtlsdr", hack).has_value());

        // HACKRF SERIALS ARE MATCHED BY SUFFIX, either way round, because
        // every tool that prints one prints the tail and HackRfSource::open
        // itself takes a suffix. A rule stricter than the driver's own would
        // point at a device the driver then refuses.
        {
            const auto got = preferNativeFor("soapy", "driver=hackrf, serial=457863c82e1a51df",
                                             hack);
            CHECK(got.has_value());
            CHECK(got->driver == "hackrf");
        }
        {
            // ...and the case the enumerated form is the short one.
            const std::vector<NativeDeviceInfo> shortForm = {
                {"hackrf", "HackRF One (serial 457863C82E1A51DF)", "serial=457863C82E1A51DF"},
            };
            CHECK(preferNativeFor("soapy",
                                  "driver=hackrf, serial=0000000000000000457863c82e1a51df",
                                  shortForm)
                      .has_value());
        }
        // A suffix that is not a suffix is still no match.
        CHECK(!preferNativeFor("soapy", "driver=hackrf, serial=deadbeef", hack).has_value());

        // --- THE TWO AIRSPYS (0.92.0) --------------------------------------
        //
        // The same rule, and it has to cover them for the same reason: an
        // Airspy owner who has been reaching their radio through SoapyAirspy
        // has "driver=airspy, serial=..." saved, and nobody is going to
        // reopen the Source section to switch over. What is NEW here is that
        // there are now two Airspy driver keys that look alike and are not
        // interchangeable - an R2 is not an HF+, they are different USB ids,
        // different hardware and different bands - so the key has to be
        // matched exactly and not by prefix.
        const std::vector<NativeDeviceInfo> airspys = {
            {"airspy", "Airspy R2 (serial 644866c83f1a51df)", "serial=644866c83f1a51df"},
            {"airspy", "Airspy Mini (serial 91d066dc2f5a41e3)", "serial=91d066dc2f5a41e3"},
        };
        const std::vector<NativeDeviceInfo> hfs = {
            {"airspyhf", "Airspy HF+ Discovery (serial 0123456789abcdef)",
             "serial=0123456789abcdef"},
        };

        // THE CASE THIS EXISTS FOR, for the R2/Mini. RED before the airspy
        // key was added to the rule: preferNativeFor returned nothing.
        {
            const auto got = preferNativeFor("soapy", "driver=airspy, serial=91d066dc2f5a41e3",
                                             airspys);
            CHECK(got.has_value());
            CHECK(got->driver == "airspy");
            CHECK(got->args == "serial=91d066dc2f5a41e3");
        }
        // SoapyAirspy builds its serial out of the 64-bit value the firmware
        // reports and prints it in UPPER-case hex; enumeration here lower-
        // cases it. Same radio, and the match is case-insensitive.
        CHECK(preferNativeFor("soapy", "driver=airspy, serial=644866C83F1A51DF", airspys)
                  .has_value());
        // The second Airspy is not the first one.
        CHECK(!preferNativeFor("soapy", "driver=airspy, serial=1111111111111111", airspys)
                  .has_value());
        // No serial saved names no particular radio: the first row answers it.
        {
            const auto got = preferNativeFor("soapy", "driver=airspy", airspys);
            CHECK(got.has_value());
            CHECK(got->args == "serial=644866c83f1a51df");
        }

        // AN R2 MUST NOT BE ANSWERED WITH AN HF+, OR THE OTHER WAY ROUND, and
        // this is the check a prefix match on the driver key would fail:
        // "airspy" is a prefix of "airspyhf".
        CHECK(!preferNativeFor("soapy", "driver=airspy", hfs).has_value());
        CHECK(!preferNativeFor("soapy", "driver=airspyhf", airspys).has_value());

        // THE HF+, whose saved serial may carry the USB string Windows
        // reports ("AIRSPYHF SN:0123456789ABCDEF") while the enumerated row
        // carries the sixteen hex digits every other tool prints. Both sides
        // go through airspyhf's normalisedSerial, which is what
        // AirspyHfSource::open itself matches on - a rule stricter than the
        // driver's would point at a device the driver then refuses.
        {
            const auto got = preferNativeFor("soapy", "driver=airspyhf, serial=0123456789ABCDEF",
                                             hfs);
            CHECK(got.has_value());
            CHECK(got->driver == "airspyhf");
            CHECK(got->args == "serial=0123456789abcdef");
        }
        CHECK(preferNativeFor("soapy", "driver=airspyhf, serial=AIRSPYHF SN:0123456789ABCDEF",
                              hfs)
                  .has_value());
        CHECK(!preferNativeFor("soapy", "driver=airspyhf, serial=fedcba9876543210", hfs)
                  .has_value());
        {
            const auto got = preferNativeFor("soapy", "driver=airspyhf", hfs);
            CHECK(got.has_value());
            CHECK(got->args == "serial=0123456789abcdef");
        }
        // A SAVED NATIVE AIRSPY IS ALREADY NATIVE.
        CHECK(!preferNativeFor("airspy", "driver=airspy", airspys).has_value());
        CHECK(!preferNativeFor("airspyhf", "driver=airspyhf", hfs).has_value());

        // --- THE THREE ADDED IN 0.93.0, AND THE NAME PROBLEM THEY BROUGHT ---
        //
        // The rule compared the saved `driver=` STRAIGHT against our own
        // driver key until now, and that worked only because SoapyRTLSDR,
        // SoapyHackRF and the two Airspy modules happen to publish exactly
        // the words we chose. Two of the three new ones do not:
        //
        //   SoapyMiri publishes driver=miri, our key is "mirisdr"
        //   SoapySDDC publishes driver=sddc, our key is "rx888"
        //
        // The module's spelling is what is in the user's saved config and is
        // not ours to choose, so gui::nativeKeyForSoapyDriver translates. RED
        // before it existed: every check in this block returned nothing,
        // because no native row has driver == "miri" or "sddc".
        const std::vector<NativeDeviceInfo> rsps = {
            {"sdrplay", "SDRplay RSP1A (serial 1811003EFB)", "serial=1811003EFB"},
            {"sdrplay", "SDRplay RSPdx (serial 2002000ABC)", "serial=2002000ABC"},
        };
        const std::vector<NativeDeviceInfo> mirics = {
            // No serial, which is the ORDINARY case for this family: most of
            // these devices are television sticks with no USB serial string
            // at all, so "index=N" is what enumeration emits.
            {"mirisdr", "Mirics MSi2500 (index 0)", "index=0"},
        };
        const std::vector<NativeDeviceInfo> rx888s = {
            {"rx888", "RX888 mk2 (serial SDDC0012)", "serial=SDDC0012"},
        };

        // SDRplay: the one of the three whose Soapy name IS our key, checked
        // anyway so the translation table cannot lose a row it needs.
        {
            const auto got = preferNativeFor("soapy", "driver=sdrplay, serial=2002000ABC", rsps);
            CHECK(got.has_value());
            CHECK(got->driver == "sdrplay");
            CHECK(got->args == "serial=2002000ABC");
        }
        // SoapySDRPlay3 prints the RSP serial as the service gives it, in
        // upper case; the match is case-insensitive either way round.
        CHECK(preferNativeFor("soapy", "driver=sdrplay, serial=1811003efb", rsps).has_value());
        CHECK(!preferNativeFor("soapy", "driver=sdrplay, serial=9999999999", rsps).has_value());
        {
            const auto got = preferNativeFor("soapy", "driver=sdrplay", rsps);
            CHECK(got.has_value());
            CHECK(got->args == "serial=1811003EFB");
        }

        // SoapyMiri -> our Mirics driver. With no serial on either side this
        // is the "first row of that driver" path, and that path is the whole
        // rule for this family rather than a fallback within it.
        {
            const auto got = preferNativeFor("soapy", "driver=miri", mirics);
            CHECK(got.has_value());
            CHECK(got->driver == "mirisdr");
            CHECK(got->args == "index=0");
        }
        // A saved serial that no row carries is still no match: an empty
        // enumerated serial must never satisfy a saved one, or every stick
        // would answer every request.
        CHECK(!preferNativeFor("soapy", "driver=miri, serial=12345678", mirics).has_value());

        // SoapySDDC -> our RX888 driver.
        {
            const auto got = preferNativeFor("soapy", "driver=sddc, serial=SDDC0012", rx888s);
            CHECK(got.has_value());
            CHECK(got->driver == "rx888");
            CHECK(got->args == "serial=SDDC0012");
        }
        CHECK(preferNativeFor("soapy", "driver=sddc", rx888s).has_value());
        CHECK(!preferNativeFor("soapy", "driver=sddc, serial=SDDC9999", rx888s).has_value());

        // AND NO CROSS-ANSWERING. A saved Mirics must not be answered with an
        // RSP even though the early RSP1 and RSP2 ARE Mirics devices: one is
        // driven through the SDRplay service and the other over the bare
        // MSi2500, and they are not interchangeable at the driver.
        CHECK(!preferNativeFor("soapy", "driver=miri", rsps).has_value());
        CHECK(!preferNativeFor("soapy", "driver=sdrplay", mirics).has_value());
        CHECK(!preferNativeFor("soapy", "driver=sddc", mirics).has_value());

        // A SAVED NATIVE ONE OF THE THREE IS ALREADY NATIVE.
        CHECK(!preferNativeFor("sdrplay", "driver=sdrplay", rsps).has_value());
        CHECK(!preferNativeFor("mirisdr", "driver=miri", mirics).has_value());
        CHECK(!preferNativeFor("rx888", "driver=sddc", rx888s).has_value());

        // THE PLUTO IS DELIBERATELY OUTSIDE THIS RULE, and that is a decision
        // rather than an omission. SoapyPlutoSDR addresses a board by URI and
        // has no serial to compare, so answering a saved Soapy Pluto with our
        // row would be a guess wearing a match's clothes - and this row is
        // not a discovery in the first place.
        const std::vector<NativeDeviceInfo> plutos = {
            {"pluto", "ADALM-Pluto (network)", "uri=ip:192.168.2.1"},
        };
        CHECK(!preferNativeFor("soapy", "driver=plutosdr", plutos).has_value());
        CHECK(!preferNativeFor("soapy", "driver=pluto", plutos).has_value());
    }

    // -----------------------------------------------------------------------
    // WHICH KINDS ARE NATIVE, asked of the one list that decides it.
    //
    // isNativeSourceKind gates the config restore, the web remote's device
    // match and the remembered-radio rule, and getting it wrong does not fail
    // to compile - it makes one driver quietly unrestorable while every other
    // one works, which is the failure mode the list was centralised for.
    // -----------------------------------------------------------------------
    {
        using cascade::gui::isNativeSourceKind;
        // One per driver, so a failure names the one that was dropped.
        CHECK(isNativeSourceKind("rtlsdr"));
        CHECK(isNativeSourceKind("hackrf"));
        CHECK(isNativeSourceKind("airspy"));
        CHECK(isNativeSourceKind("airspyhf"));
        CHECK(isNativeSourceKind("sdrplay"));
        CHECK(isNativeSourceKind("mirisdr"));
        CHECK(isNativeSourceKind("rx888"));
        CHECK(isNativeSourceKind("pluto"));
        // The rtl_tcp client (0.99.70): our own driver, reached over TCP.
        CHECK(isNativeSourceKind("rtltcp"));
        CHECK(!isNativeSourceKind("rtl_tcp"));
        CHECK(!isNativeSourceKind("rtltcp "));
        // NOT native, and each for its own reason: two are sources that are
        // not radios, one is the vendor path, and the last three are the
        // SoapySDR module names for three of the eight above - which are
        // exactly the near-misses the translation table introduced.
        CHECK(!isNativeSourceKind("siggen"));
        CHECK(!isNativeSourceKind("file"));
        CHECK(!isNativeSourceKind("soapy"));
        CHECK(!isNativeSourceKind("miri"));
        CHECK(!isNativeSourceKind("sddc"));
        CHECK(!isNativeSourceKind("plutosdr"));
        CHECK(!isNativeSourceKind(""));
        // Exact spelling, never a fold: the config store compares the same way.
        CHECK(!isNativeSourceKind("RTLSDR"));

        // ...and the translation itself, both directions of wrongness.
        using cascade::gui::nativeKeyForSoapyDriver;
        CHECK(nativeKeyForSoapyDriver("miri") == "mirisdr");
        CHECK(nativeKeyForSoapyDriver("sddc") == "rx888");
        CHECK(nativeKeyForSoapyDriver("sdrplay") == "sdrplay");
        CHECK(nativeKeyForSoapyDriver("rtlsdr") == "rtlsdr");
        CHECK(nativeKeyForSoapyDriver("airspyhf") == "airspyhf");
        // A driver we do not drive maps to nothing, which is what leaves the
        // owner's B200 alone.
        CHECK(nativeKeyForSoapyDriver("uhd").empty());
        CHECK(nativeKeyForSoapyDriver("lime").empty());
        CHECK(nativeKeyForSoapyDriver("plutosdr").empty());
        // And OUR key is not a Soapy driver name for the two that differ: a
        // table that mapped both spellings would make "mirisdr" a Soapy
        // driver, which no module publishes.
        CHECK(nativeKeyForSoapyDriver("mirisdr").empty());
        CHECK(nativeKeyForSoapyDriver("rx888").empty());
    }

    // -----------------------------------------------------------------------
    // THE ONE ERROR THE PREFER-NATIVE OPEN FALLS BACK ON, pinned to the
    // sentence RtlSdrSource actually produces.
    //
    // A dongle whose tuner the native driver cannot identify (or an E4000 with
    // a SoapySDR route) is not one it opens, and a user was reaching it through
    // SoapySDR before 0.91.0. The fallback is what stops the prefer-native
    // rule taking their radio away - and it is matched on a SUBSTRING of the
    // driver's message, so this check is what stops a re-wording from
    // silently turning the fallback off with nothing going red.
    // -----------------------------------------------------------------------
    {
        using cascade::gui::nativeOpenShouldFallBack;
        // The two sentences RtlSdrSource's bring-up fails with for a tuner it
        // does not drive (core/rtl_tuner_case.hpp, which the driver takes them
        // from; test_rtlsdr_tuner_id holds the driver to them): matched whole,
        // in English and in the language in force. The one for a tuner nobody
        // could name also carries the marker.
        namespace rt = cascade::core::rtltuner;
        for (const rt::Case c : {rt::Case::NotIdentified, rt::Case::E4000LeftToFallback}) {
            const std::string real = rt::english(c);
            CHECK(nativeOpenShouldFallBack(real));
            CHECK(nativeOpenShouldFallBack(rt::sentence(c)));
        }
        CHECK(std::string(rt::english(rt::Case::NotIdentified)).find(cascade::gui::kTunerUnsupportedMarker) != std::string::npos);
        // ...and a sentence carrying only the marker, as the engine tests' stand-in drivers write it.
        CHECK(nativeOpenShouldFallBack("this dongle's tuner is not one this driver supports yet"));

        // Everything else is a real failure and must NOT be papered over by
        // silently opening a different driver: an unplugged dongle, a busy
        // one, a dead one. Falling back on these would turn a clear message
        // into two confusing ones.
        CHECK(!nativeOpenShouldFallBack("the radio did not answer its first register write"));
        CHECK(!nativeOpenShouldFallBack("no RTL-SDR matched serial=00000009"));
        CHECK(!nativeOpenShouldFallBack(""));
        CHECK(!nativeOpenShouldFallBack("the demodulator would not initialise: timeout"));
    }

    // -----------------------------------------------------------------------
    // A GAIN IS LETTERED IN ITS OWN UNIT, or it is a wrong number in a wrong
    // one.
    //
    // Until 0.92.0 every consumer of source::GainInfo printed "%.1f dB",
    // because every gain FoxSDR had was decibels. The native Airspy R2/Mini's
    // five are not - LNA, MIXER and VGA are the R820T's register steps,
    // LINEARITY and SENSITIVITY are libairspy table indices - so the Source
    // section showed "LNA 7.0 dB" for step 7: a figure nothing measured, in a
    // unit the radio does not use, which reads as a measurement and so is
    // worse than either error alone.
    //
    // THESE FOUR FUNCTIONS ARE THE ONLY PROOF THE STEPS CASE RENDERS AT ALL.
    // There is no Airspy on this bench, so the panel, the card, the knob and
    // the browser cannot be looked at with one attached; what can be pinned
    // is that each of them asks, and what each of them gets back.
    // -----------------------------------------------------------------------
    {
        using cascade::gui::formatGain;
        using cascade::gui::formatGainValue;
        using cascade::gui::gainSliderFormat;
        using cascade::gui::gainUnitWire;
        using cascade::source::GainUnit;

        // DECIBELS: exactly what these four call sites printed before any of
        // this existed, character for character - an RTL-SDR's "TUNER 30 dB"
        // on the RECEIVER card, the sliders' tenths, the wire's "dB".
        CHECK(formatGainValue(30.0, GainUnit::Decibels) == "30 dB");
        CHECK(formatGainValue(0.0, GainUnit::Decibels) == "0 dB");
        CHECK(formatGainValue(-12.0, GainUnit::Decibels) == "-12 dB");
        CHECK(formatGain("TUNER", 30.0, GainUnit::Decibels) == "TUNER 30 dB");
        CHECK(std::string(gainSliderFormat(GainUnit::Decibels)) == "%.1f dB");
        CHECK(std::string(gainUnitWire(GainUnit::Decibels)) == "dB");

        // STEPS: an index, printed as an index, with no unit at all - because
        // the honest thing to put after a register position is nothing.
        CHECK(formatGainValue(7.0, GainUnit::Steps) == "7");
        CHECK(formatGainValue(0.0, GainUnit::Steps) == "0");
        CHECK(formatGain("LNA", 7.0, GainUnit::Steps) == "LNA 7");
        CHECK(formatGain("LINEARITY", 12.0, GainUnit::Steps) == "LINEARITY 12");
        CHECK(std::string(gainSliderFormat(GainUnit::Steps)) == "%.0f");
        CHECK(std::string(gainUnitWire(GainUnit::Steps)) == "step");

        // ...and the defect itself, stated as the thing that must never come
        // back: no "dB" and no decimal anywhere in a step's rendering, in the
        // readout or in the slider's format string.
        CHECK(formatGain("LNA", 7.0, GainUnit::Steps).find("dB") == std::string::npos);
        CHECK(formatGain("LNA", 7.0, GainUnit::Steps).find('.') == std::string::npos);
        CHECK(std::string(gainSliderFormat(GainUnit::Steps)).find("dB") == std::string::npos);

        // A DRIVER THAT SAYS NOTHING IS SAYING DECIBELS. Every driver but the
        // Airspy R2/Mini leaves the field alone, so the default is what keeps
        // four radios rendering exactly as they did.
        cascade::source::GainInfo silent;
        silent.name = "VGA";
        CHECK(silent.unit == GainUnit::Decibels);
        CHECK(formatGain(silent.name, 16.0, silent.unit) == "VGA 16 dB");

        // THE WORD BACK (API 0.3, the GAINS list's detail): each unit's wire
        // word reads back as that unit, and a word an engine that predates the
        // token would leave - empty - is decibels, as every gain was.
        using cascade::gui::gainUnitFromWire;
        CHECK(gainUnitFromWire(gainUnitWire(GainUnit::Decibels)) == GainUnit::Decibels);
        CHECK(gainUnitFromWire(gainUnitWire(GainUnit::Steps)) == GainUnit::Steps);
        CHECK(gainUnitFromWire("") == GainUnit::Decibels);
        CHECK(gainUnitFromWire(nullptr) == GainUnit::Decibels);
        CHECK(gainUnitFromWire("dB") == GainUnit::Decibels);
    }

    // --- joinMuteNamesInto: the engine's per-pass publish writes the mute's
    // subject (FoxReceiverState::audioMutedBy) into a fixed buffer ------------
    {
        using cascade::gui::joinMuteNames;
        using cascade::gui::joinMuteNamesInto;
        const std::vector<std::string> names = {"ADS-B", "AIS", "ACARS", "POCSAG"};
        char buf[128];
        // The same words and joins as the string form, for none to four names.
        for (std::size_t n = 0; n <= names.size(); ++n) {
            const std::vector<std::string> some(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(n));
            std::memset(buf, 'Z', sizeof(buf));
            joinMuteNamesInto(buf, sizeof(buf), some);
            CHECK(std::string(buf) == joinMuteNames(some));
        }
        // Cut on a whole character when the room is short, always terminated,
        // and nothing written past the room given.
        std::memset(buf, 'Z', sizeof(buf));
        joinMuteNamesInto(buf, 8, names);  // "ADS-B, A..." cut to 7 bytes
        CHECK(std::string(buf) == "ADS-B, ");
        CHECK(buf[8] == 'Z');
        std::memset(buf, 'Z', sizeof(buf));
        joinMuteNamesInto(buf, 4, {"a\xC3\xA9"});  // "a" and a two-byte e-acute: three bytes
        CHECK(std::string(buf) == "a\xC3\xA9");
        std::memset(buf, 'Z', sizeof(buf));
        joinMuteNamesInto(buf, 3, {"a\xC3\xA9"});  // room for two: the acute would be split
        CHECK(std::string(buf) == "a");
        std::memset(buf, 'Z', sizeof(buf));
        joinMuteNamesInto(buf, 0, names);  // no room: no write
        CHECK(buf[0] == 'Z');
        joinMuteNamesInto(nullptr, 8, names);  // no buffer: no crash
    }

    // --- rememberedSourceAfterFailedOpen / sourceToSave ----------------------
    //
    // THE CONFIG FORGETTING THE RADIO AFTER ONE SESSION WITHOUT IT. Reported
    // from a live profile: a second copy of FoxSDR held the dongle, the
    // restore logged "the saved radio (rtlsdr, rtlsdr) did not reopen", the
    // session ran on the generator - and the exit save wrote sourceKind
    // "siggen" with both args slots empty, so the next start had no radio to
    // try and nothing said why. Everything below is that sequence, with no
    // window, no pipeline and no dongle.
    {
        using cascade::gui::RememberedSource;
        using cascade::gui::rememberedSourceAfterFailedOpen;
        using cascade::gui::SavedSource;
        using cascade::gui::sourceToSave;

        // THE REPORTED CASE ITSELF, end to end. The config named a native
        // RTL-SDR; the restore could not open it; the generator is what is
        // running at exit - and what goes back into the file is the radio.
        const RememberedSource keep =
            rememberedSourceAfterFailedOpen("rtlsdr", "driver=rtlsdr", "serial=00000001",
                                            "", 2400000.0);
        CHECK(keep.valid());
        CHECK(keep.kind == "rtlsdr");
        CHECK(keep.nativeArgs == "serial=00000001");
        // BOTH SLOTS TRAVEL: the Soapy args are what the prefer-native rule
        // reads on the next launch and what the unsupported-tuner fallback
        // needs, so dropping them here would make the failed session the one
        // that quietly removed the fallback.
        CHECK(keep.soapyArgs == "driver=rtlsdr");
        CHECK(keep.sampleRateHz == 2400000.0);

        CHECK(keep.filePath.empty());  // a radio is not a file

        const SavedSource saved = sourceToSave("siggen", "", "", "",
                                               2000000.0 /* the generator's fixed rate */, keep);
        CHECK(saved.kind == "rtlsdr");
        CHECK(saved.nativeArgs == "serial=00000001");
        CHECK(saved.soapyArgs == "driver=rtlsdr");
        // ...AND NOT THE GENERATOR'S 2 MS/s, which is not a rate the user ever
        // chose for their radio.
        CHECK(saved.sampleRateHz == 2400000.0);

        // A SAVED SOAPY DEVICE, the other half of the same case: a B200, a
        // LimeSDR, anything reached through a vendor module.
        const RememberedSource soapyKeep =
            rememberedSourceAfterFailedOpen("soapy", "driver=uhd,serial=ABC123", "", "", 8000000.0);
        CHECK(soapyKeep.valid());
        CHECK(sourceToSave("siggen", "", "", "", 2000000.0, soapyKeep).kind == "soapy");
        CHECK(sourceToSave("siggen", "", "", "", 2000000.0, soapyKeep).soapyArgs ==
              "driver=uhd,serial=ABC123");

        // --- AND THE SAVED I/Q FILE, WHICH WAS THE ONE SOURCE STILL BEING
        // FORGOTTEN. 0.93.0 fixed the radio and said so in as many words: a
        // saved file whose drive is unplugged, whose folder has been renamed
        // or whose recording has been moved fell back to the generator with
        // the path dropped as well, so the next start had neither the file
        // nor any sign there had been one. It is remembered on exactly the
        // same terms.
        const RememberedSource fileKeep = rememberedSourceAfterFailedOpen(
            "file", "driver=rtlsdr", "serial=00000001", "D:\\recordings\\noaa.wav", 1024000.0);
        CHECK(fileKeep.valid());
        CHECK(fileKeep.kind == "file");
        CHECK(fileKeep.filePath == "D:\\recordings\\noaa.wav");
        CHECK(fileKeep.sampleRateHz == 1024000.0);
        // THE ARGS SLOTS RIDE THROUGH UNTOUCHED. They belong to a radio the
        // user opened at some point before choosing this file, and a session
        // that could not open the file has learned nothing about the radio -
        // blanking them here would make the missing file take the dongle with
        // it.
        CHECK(fileKeep.soapyArgs == "driver=rtlsdr");
        CHECK(fileKeep.nativeArgs == "serial=00000001");

        const SavedSource savedFile = sourceToSave("siggen", "", "", "", 2000000.0, fileKeep);
        CHECK(savedFile.kind == "file");
        CHECK(savedFile.filePath == "D:\\recordings\\noaa.wav");
        CHECK(savedFile.soapyArgs == "driver=rtlsdr");
        CHECK(savedFile.nativeArgs == "serial=00000001");
        // ...and not the generator's rate, for the same reason a radio's is
        // not: a file plays at its own.
        CHECK(savedFile.sampleRateHz == 1024000.0);

        // NOTHING IS REMEMBERED FOR THE GENERATOR, for a kind whose own args
        // slot is empty - it names no particular device - or for a file with
        // no path, which names no particular recording.
        CHECK(!rememberedSourceAfterFailedOpen("siggen", "", "", "", 2000000.0).valid());
        CHECK(!rememberedSourceAfterFailedOpen("file", "", "", "", 2000000.0).valid());
        CHECK(!rememberedSourceAfterFailedOpen("rtlsdr", "driver=rtlsdr", "", "", 2400000.0)
                   .valid());
        CHECK(!rememberedSourceAfterFailedOpen("soapy", "", "serial=00000001", "", 2400000.0)
                   .valid());
        // A PATH IS NOT ENOUGH ON ITS OWN. Every config that ever played a
        // file carries iqFilePath for the box to show; only a config whose
        // KIND is "file" was actually listening to it, and remembering the
        // path under a radio's kind would reopen a recording the user had
        // moved on from.
        CHECK(!rememberedSourceAfterFailedOpen("siggen", "", "", "D:\\recordings\\noaa.wav",
                                               2000000.0)
                   .valid());
        CHECK(rememberedSourceAfterFailedOpen("rtlsdr", "", "serial=00000001",
                                              "D:\\recordings\\noaa.wav", 2400000.0)
                  .filePath.empty());
        // A rate that was never recorded is not written back as if it had been.
        CHECK(rememberedSourceAfterFailedOpen("hackrf", "", "serial=0000ABCD", "", 0.0)
                  .sampleRateHz == 0.0);

        // WHAT THE PANEL CALLS A REMEMBERED RECORDING: its own name. The
        // preview is one combo wide and a capture lives several folders down
        // a drive, so the folders stay in the error line and the name is what
        // identifies the file.
        using cascade::gui::fileNameOf;
        CHECK(fileNameOf("D:\\recordings\\noaa-19.wav") == "noaa-19.wav");
        // Forward slashes too: a config can be hand-written or carried from
        // another machine, and Windows opens either spelling.
        CHECK(fileNameOf("D:/recordings/noaa-19.wav") == "noaa-19.wav");
        CHECK(fileNameOf("C:\\iq/mixed\\seps.raw") == "seps.raw");
        // A bare name is already a name.
        CHECK(fileNameOf("capture.wav") == "capture.wav");
        CHECK(fileNameOf("").empty());
        // A path that ends in a separator names no file, so the whole string
        // comes back: an odd-looking label says more than a blank one, and
        // the preview must never fall back to showing the generator.
        CHECK(fileNameOf("D:\\recordings\\") == "D:\\recordings\\");

        // A DELIBERATE CHOICE STILL OVERWRITES. Nothing remembered at all:
        // whatever is live is what is saved, which is every session that
        // restored cleanly.
        const SavedSource plain =
            sourceToSave("airspyhf", "", "serial=DEADBEEF", "", 768000.0, RememberedSource{});
        CHECK(plain.kind == "airspyhf");
        CHECK(plain.nativeArgs == "serial=DEADBEEF");
        CHECK(plain.sampleRateHz == 768000.0);

        // ...AND A REMEMBERED RADIO NEVER OUTLIVES AN OPEN ONE. The clearing
        // happens where the user acts (selectSource, a successful open); this
        // gate is the second lock on the same door, because a config naming a
        // radio the user had just switched away from would be a worse bug than
        // the one this exists to fix.
        const SavedSource live = sourceToSave("soapy", "driver=uhd", "", "", 8000000.0, keep);
        CHECK(live.kind == "soapy");
        CHECK(live.soapyArgs == "driver=uhd");
        CHECK(live.nativeArgs.empty());
        CHECK(sourceToSave("file", "", "", "C:\\iq\\live.wav", 1000000.0, keep).kind == "file");

        // A REMEMBERED FILE IS SUPERSEDED THE SAME WAY, and the path that
        // travels is the live one. The user opened a radio, or another file:
        // either way the session has a source of its own and the remembered
        // one is history.
        const SavedSource overFile =
            sourceToSave("rtlsdr", "", "serial=0000AAAA", "C:\\iq\\live.wav", 2400000.0, fileKeep);
        CHECK(overFile.kind == "rtlsdr");
        CHECK(overFile.filePath == "C:\\iq\\live.wav");
        CHECK(overFile.sampleRateHz == 2400000.0);
        // THE PATH THE SESSION HAS IS KEPT WHEN A RADIO IS WHAT IS
        // REMEMBERED. iqFilePath is the box's own memory and has nothing to
        // do with which source is saved; a remembered radio must not blank it.
        CHECK(sourceToSave("siggen", "", "", "C:\\iq\\live.wav", 2000000.0, keep).filePath ==
              "C:\\iq\\live.wav");

        // THE NATIVE KIND LIST, pinned here because the rule above keys on it:
        // a driver missing from it would not fail to compile, it would quietly
        // make that radio the one kind the config still forgets.
        CHECK(cascade::gui::isNativeSourceKind("rtlsdr"));
        CHECK(cascade::gui::isNativeSourceKind("hackrf"));
        CHECK(cascade::gui::isNativeSourceKind("airspy"));
        CHECK(cascade::gui::isNativeSourceKind("airspyhf"));
        CHECK(!cascade::gui::isNativeSourceKind("soapy"));
        CHECK(!cascade::gui::isNativeSourceKind("siggen"));
        CHECK(!cascade::gui::isNativeSourceKind("file"));
    }

    // --- THE FREQUENCY DISPLAY STYLE (GitHub issue #1) -----------------------
    //
    // WHY THE NUMBERS ARE PINNED RATHER THAN THE LOOK. Nobody can assert "the
    // neon digit is easier to read" from a test, so what is asserted is the
    // three things that make it so - the figure's size relative to its cell,
    // whether a glow is drawn, and the colours - each against the value the
    // style was designed with. A later edit that makes the neon figure Nixie-
    // sized, or drops its glow, or paints the plain style on a grey ground,
    // fails here rather than shipping as a style that no longer stands out.
    //
    // The Nixie set is the one that matters most: it is a TRANSCRIPTION of
    // what the plate has drawn since 0.88.0, so any drift in it is a change
    // to the default face of the application, which this feature promised not
    // to make.
    {
        using cascade::gui::kTunerStyleCount;
        using cascade::gui::kTunerStyleLabels;
        using cascade::gui::kTunerStyleNames;
        using cascade::gui::TunerCellPaint;
        using cascade::gui::tunerCellPaint;
        using cascade::gui::TunerStyle;
        using cascade::gui::tunerStyleFromName;
        using cascade::gui::tunerStyleName;

        // THE NAME IS THE CONFIG VOCABULARY, and an unknown one falls back to
        // the default rather than to nothing. The file is user-editable, so
        // "neno" must leave the deck looking like itself.
        CHECK(tunerStyleFromName("nixie") == TunerStyle::Nixie);
        CHECK(tunerStyleFromName("neon") == TunerStyle::Neon);
        CHECK(tunerStyleFromName("plain") == TunerStyle::Plain);
        CHECK(tunerStyleFromName("") == TunerStyle::Nixie);
        CHECK(tunerStyleFromName("neno") == TunerStyle::Nixie);
        CHECK(tunerStyleFromName("NEON") == TunerStyle::Nixie);
        CHECK(tunerStyleFromName("nixie ") == TunerStyle::Nixie);

        // Round trip, both ways, so the name written to the file is a name
        // the loader will accept.
        CHECK(std::string(tunerStyleName(TunerStyle::Nixie)) == "nixie");
        CHECK(std::string(tunerStyleName(TunerStyle::Neon)) == "neon");
        CHECK(std::string(tunerStyleName(TunerStyle::Plain)) == "plain");
        for (int i = 0; i < kTunerStyleCount; ++i) {
            CHECK(std::string(tunerStyleName(tunerStyleFromName(kTunerStyleNames[i]))) ==
                  kTunerStyleNames[i]);
            // The picker's own two lists: one entry per style, none empty.
            CHECK(kTunerStyleNames[i] != nullptr && kTunerStyleNames[i][0] != '\0');
            CHECK(kTunerStyleLabels[i] != nullptr && kTunerStyleLabels[i][0] != '\0');
        }
        // The first entry is the DEFAULT, because the picker's index 0 and the
        // fallback have to be the same style or a fresh config would select
        // something the file does not say.
        CHECK(std::string(kTunerStyleNames[0]) == "nixie");

        // THE NIXIE SET - transcribed from drawNixieTube, not chosen.
        const TunerCellPaint nixie = tunerCellPaint(TunerStyle::Nixie);
        CHECK(nixie.digitFrac == 0.635f);
        CHECK(nixie.glowLayers == 2);
        CHECK(nixie.glowSpread == 3.0f);
        CHECK(nixie.haloUnits == 10.0f);
        CHECK(nixie.digitRgb == 0xffb347u);
        CHECK(nixie.digitAlpha == 255u);
        CHECK(nixie.dimAlpha == 96u);
        CHECK(nixie.glowRgb == 0xff8a1fu);
        CHECK(nixie.glowAlpha == 70u);
        CHECK(nixie.cellRgb == 0x050403u);
        CHECK(nixie.glassFurniture);

        const TunerCellPaint neon = tunerCellPaint(TunerStyle::Neon);
        CHECK(neon.digitFrac == 0.84f);
        CHECK(neon.glowLayers == 3);
        CHECK(neon.glowSpread == 4.5f);
        CHECK(neon.haloUnits == 7.0f);
        CHECK(neon.digitRgb == 0xd6feffu);
        CHECK(neon.digitAlpha == 255u);
        CHECK(neon.dimAlpha == 70u);
        CHECK(neon.glowRgb == 0x00d0ffu);
        CHECK(neon.glowAlpha == 90u);
        CHECK(neon.cellRgb == 0x04070au);
        CHECK(!neon.glassFurniture);

        const TunerCellPaint plain = tunerCellPaint(TunerStyle::Plain);
        CHECK(plain.digitFrac == 0.84f);
        CHECK(plain.glowLayers == 0);
        CHECK(plain.glowSpread == 0.0f);
        CHECK(plain.haloUnits == 0.0f);
        CHECK(plain.digitRgb == 0xffffffu);
        CHECK(plain.digitAlpha == 255u);
        CHECK(plain.dimAlpha == 80u);
        CHECK(plain.glowAlpha == 0u);
        CHECK(plain.cellRgb == 0x000000u);
        CHECK(!plain.glassFurniture);

        // THE PROPERTIES THE REQUEST ACTUALLY ASKED FOR, asserted as
        // relations rather than as numbers, so they survive a deliberate
        // retune of any single value above:
        //
        //   both new styles letter a MARKEDLY BIGGER figure than the Nixie
        //   (a third again, at least) - that is what "easier to read" meant;
        CHECK(neon.digitFrac >= nixie.digitFrac * 1.3f);
        CHECK(plain.digitFrac >= nixie.digitFrac * 1.3f);
        //   the figure still FITS its cell, which a fraction of 1.0 or more
        //   would not - the glyph box is the font's requested size;
        CHECK(neon.digitFrac < 1.0f);
        CHECK(plain.digitFrac < 1.0f);
        //   neither new style carries the glass, because the glass is the
        //   decoration the request offered to trade away;
        CHECK(!neon.glassFurniture);
        CHECK(!plain.glassFurniture);
        //   neon GLOWS and plain does not, which is the whole difference
        //   between the two new choices;
        CHECK(neon.glowLayers > 0 && neon.glowAlpha > 0u);
        CHECK(plain.glowLayers == 0 && plain.glowAlpha == 0u);
        //   and every style's cell is NEAR BLACK while its figure is bright,
        //   measured as the sum of the three channels rather than by eye.
        const auto channelSum = [](unsigned rgb) {
            return static_cast<int>((rgb >> 16) & 0xFFu) +
                   static_cast<int>((rgb >> 8) & 0xFFu) + static_cast<int>(rgb & 0xFFu);
        };
        for (const TunerCellPaint& p : {nixie, neon, plain}) {
            CHECK(channelSum(p.cellRgb) <= 60);
            CHECK(channelSum(p.digitRgb) >= 400);
            // A leading zero is dimmer than a live figure in every style -
            // the deck's own rule that the zeros ahead of the first
            // significant digit carry no value.
            CHECK(p.dimAlpha < p.digitAlpha);
        }
    }

    // --- radioCanTune: the Airband add row's range rule (0.99.66) -------------
    //
    // The rule a refused tune is judged by, applied to a frequency offered to a
    // list: above 0 Hz at the radio and, when the radio publishes a range,
    // inside it - the ends included - and nothing is known about a radio that
    // published none.
    {
        using cascade::gui::radioCanTune;
        // An RTL-SDR's R820T2: 24 MHz to 1766 MHz.
        const double lo = 24.0e6;
        const double hi = 1766.0e6;
        CHECK(radioCanTune(121.5e6, true, lo, hi));       // inside
        CHECK(radioCanTune(lo, true, lo, hi));            // the ends are in
        CHECK(radioCanTune(hi, true, lo, hi));
        CHECK(!radioCanTune(7.1e6, true, lo, hi));        // below: the 7.1 MHz of issue 2
        CHECK(!radioCanTune(lo - 1.0, true, lo, hi));
        CHECK(!radioCanTune(hi + 1.0, true, lo, hi));     // above
        CHECK(!radioCanTune(2.4e9, true, lo, hi));
        // No published range: anything above 0 Hz, nothing else.
        CHECK(radioCanTune(7.1e6, false, 0.0, 0.0));
        CHECK(radioCanTune(121.5e6, false, lo, hi));      // a range given but not published
        CHECK(radioCanTune(7.1e6, true, hi, lo));         // an upside-down range is no range
        CHECK(radioCanTune(7.1e6, true, 100.0e6, 100.0e6));
        // Never at or below 0 Hz, nor a number that is not one - a converter
        // whose LO is above the air frequency asks the radio for a negative.
        CHECK(!radioCanTune(0.0, false, 0.0, 0.0));
        CHECK(!radioCanTune(-5.0e6, false, 0.0, 0.0));
        CHECK(!radioCanTune(-5.0e6, true, lo, hi));
        CHECK(!radioCanTune(std::nan(""), false, 0.0, 0.0));
        CHECK(!radioCanTune(std::numeric_limits<double>::infinity(), false, 0.0, 0.0));
    }

    // --- parseMhz: a typed frequency is a whole number of hertz (0.99.66 review) ---
    //
    // 128.050 times 1e6 is 128050000.00000001 as a double. The monitor takes one
    // channel per EXACT frequency (airbandWanted), so a row typed as 128.050 played
    // beside an airport's or a CSV's 128050000 as a second strip. Every channel of
    // the 25 kHz raster of the civil airband, 118.000 to 137.000 MHz, is typed in
    // and must come back as the integer number of hertz it names.
    {
        using cascade::gui::parseMhz;
        int rows = 0;
        int notWhole = 0;
        int different = 0;
        char firstBad[32] = "";
        for (int k = 0; k <= 760; ++k) {
            const long long khz = 118000 + 25LL * k;
            char text[32];
            std::snprintf(text, sizeof(text), "%lld.%03lld", khz / 1000, khz % 1000);
            const double mhz = static_cast<double>(khz) / 1000.0;
            double hz = -1.0;
            const bool ok = parseMhz(text, hz);
            ++rows;
            CHECK(ok);
            const bool whole = std::isfinite(hz) && hz == std::floor(hz);
            const bool same = hz == static_cast<double>(std::llround(mhz * 1.0e6)) &&
                              hz == static_cast<double>(khz * 1000);
            if (!whole) { ++notWhole; }
            if (!same) { ++different; }
            if ((!whole || !same) && firstBad[0] == '\0') { std::snprintf(firstBad, sizeof(firstBad), "%s", text); }
        }
        std::printf("  parseMhz over the 25 kHz raster: %d rows, %d not whole hertz, %d different from "
                    "llround(mhz*1e6)%s%s\n",
                    rows, notWhole, different, firstBad[0] != '\0' ? ", first " : "", firstBad);
        CHECK(rows == 761);
        CHECK(notWhole == 0);
        CHECK(different == 0);

        double hz = 0.0;
        // The case the review named, and a decimal comma and spaces round it.
        CHECK(parseMhz("128.050", hz) && hz == 128050000.0);
        CHECK(parseMhz(" 128,050 ", hz) && hz == 128050000.0);
        CHECK(parseMhz("121.5", hz) && hz == 121500000.0);
        CHECK(parseMhz("121.500", hz) && hz == 121500000.0);
        // Below the raster's step: the hertz it rounds to. 6 decimals is a hertz.
        CHECK(parseMhz("121.500001", hz) && hz == 121500001.0);
        CHECK(parseMhz("121.5000004", hz) && hz == 121500000.0);
        CHECK(parseMhz("9999.999999", hz) && hz == 9999999999.0);

        // What is refused, unchanged: no figure, text that is not one, nothing above the
        // counter's largest frequency, and a figure that rounds to 0 Hz.
        for (const char* bad : {"", " ", ".", "abc", "121.5x", "1e3", "-5", "+5", "0", "0.0", "0.0000001",
                                "1.2.3", "10000", "9999.9999999", "121.5 MHz"}) {
            double out = 123.0;
            CHECK(!parseMhz(bad, out));
            CHECK(out == 123.0);   // a refusal leaves the answer alone
        }
    }

    // --- the preset field: what a chosen group puts in it (0.99.66 review) ---------
    //
    // The keys act on the field TRIMMED (airbandPresetName); choosing a group in the list
    // copies its name there. A group stored with spaces round it, or longer than the field,
    // used to leave Export CSV and Remove preset dead or acting on the OLD name.
    {
        using cascade::gui::presetFieldText;
        using cascade::gui::trimPresetName;
        // Fits: as it is.
        CHECK(presetFieldText("Marine", 128) == "Marine");
        CHECK(presetFieldText("KORD Chicago O'Hare International Airport", 128) ==
              "KORD Chicago O'Hare International Airport");
        // Trims: what the keys will read, not the stored spaces.
        CHECK(presetFieldText("  Marine \t", 128) == "Marine");
        CHECK(presetFieldText("\r\nTower Zone 2 ", 128) == "Tower Zone 2");
        // A name in another script is not cut - only ASCII blanks are trimmed (an
        // ideographic space, E3 80 80, is part of the name).
        CHECK(presetFieldText("  Th\xC3\xA9\xC3\xA2tre  ", 128) == "Th\xC3\xA9\xC3\xA2tre");
        CHECK(presetFieldText("\xE3\x80\x80X", 128) == "\xE3\x80\x80X");
        // Nothing but blanks, or nothing: nothing to put (the keys read "Manual").
        CHECK(presetFieldText("   ", 128).empty());
        CHECK(presetFieldText("", 128).empty());
        // The boundary: the field's last byte is the terminator, so 127 bytes fit 128 and
        // 128 do not.
        CHECK(presetFieldText(std::string(127, 'x'), 128) == std::string(127, 'x'));
        CHECK(presetFieldText(std::string(128, 'x'), 128).empty());
        // Too long: nothing is copied - not the first 127 bytes, not the old text.
        CHECK(presetFieldText(std::string(300, 'y'), 128).empty());
        // Too long as stored, short enough once trimmed: the trimmed name goes in.
        CHECK(presetFieldText("  " + std::string(126, 'z') + "  ", 128) == std::string(126, 'z'));
        // The same boundary at the OLD field size shows why it was enlarged: a 64-byte name
        // did not fit 64.
        CHECK(presetFieldText(std::string(64, 'q'), 64).empty());
        CHECK(presetFieldText(std::string(64, 'q'), 128) == std::string(64, 'q'));
        // What the keys read of the field is what the list showed: for every name that goes in,
        // trimming it again changes nothing, and it is the group's own trimmed name.
        for (const char* g : {"Marine", "  Marine ", "Tower Zone 2", "\tA\t", "Caf\xC3\xA9 "}) {
            const std::string f = presetFieldText(g, 128);
            CHECK(!f.empty());
            CHECK(trimPresetName(f) == f);
            CHECK(f == trimPresetName(g));
        }
    }

    // DRIVE FIXES 5, ITEM 9: a preset that cannot land on an I/Q file is said, not silently ignored.
    {
        using cascade::gui::fileTuneMissed;
        CHECK(fileTuneMissed(true, 406.025e6, 406.037e6, 0.0));        // the beacon channel 12 kHz from where the file was recorded
        CHECK(fileTuneMissed(true, 99.9e6, 1691.0e6, 0.0));             // GOES LRIT against a VHF recording
        CHECK(!fileTuneMissed(true, 406.0365e6, 406.037e6, 0.0));       // inside 1 kHz: it landed
        CHECK(!fileTuneMissed(true, 406.025e6, 406.037e6, 40000.0));    // a 40 kHz preset is lit within half its width
        CHECK(!fileTuneMissed(false, 99.9e6, 1691.0e6, 0.0));           // a radio is the radio's own refusal's business
        CHECK(!fileTuneMissed(true, 99.9e6, 0.0, 0.0));                 // a preset with no frequency asks for nothing
    }

    // LANE KM2 (0.99.121): THE FIGURES ARE THE DIAL'S. The radio is told the centre; the person typed the dial, which is the centre plus the program's tuning offset
    // (7.100 MHz typed with the offset at 0.300 MHz is 6.800 MHz at the radio). On the owner's RTL-SDR the refusal read "cannot tune to 6.800 MHz" for a typed 7.1, 20 of 20.
    {
        using cascade::gui::tuneGapMessage;
        using cascade::gui::tuneMismatchMessage;
        using cascade::gui::tuneRefusedMessage;
        constexpr double kOff = 0.3e6;
        // refused, below the range: the request, the range's two ends and the nearest edge are all the dial's; the judgment is still the centre's
        const std::string r = tuneRefusedMessage(6.8e6, true, 24.0e6, 1766.0e6, false, kOff);
        CHECK(r == "This radio cannot tune to 7.100 MHz - it stayed where it was. Its range is 24.300 MHz to 1.766 GHz. The nearest it can tune is 24.300 MHz.");
        CHECK(r.find("6.800") == std::string::npos);
        // judged on the centre: a dial of 7.1 whose centre IS inside is no refusal, and a dial inside the range whose centre falls out of it IS one
        CHECK(tuneRefusedMessage(100.0e6, true, 24.0e6, 1766.0e6, false, kOff).empty());
        CHECK(tuneRefusedMessage(23.9e6, true, 24.0e6, 1766.0e6, false, kOff).find("cannot tune to 24.200 MHz") != std::string::npos);   // a dial of 24.2 is above the range's 24.0 but its centre 23.9 is not
        // above the range: the top edge, shifted
        const std::string up = tuneRefusedMessage(1800.0e6, true, 24.0e6, 1766.0e6, false, kOff);
        CHECK(up.find("cannot tune to 1.800 GHz") != std::string::npos);
        CHECK(up.find("The nearest it can tune is 1.766 GHz.") != std::string::npos);
        // a negative offset (the VFO below the centre) shifts the other way
        CHECK(tuneRefusedMessage(6.8e6, true, 24.0e6, 1766.0e6, false, -kOff).find("cannot tune to 6.500 MHz - it stayed where it was. Its range is 23.700 MHz to ") != std::string::npos);
        // no offset: the sentence is exactly what it was
        CHECK(tuneRefusedMessage(6.8e6, true, 24.0e6, 1766.0e6, false) == tuneRefusedMessage(6.8e6, true, 24.0e6, 1766.0e6, false, 0.0));
        CHECK(tuneRefusedMessage(6.8e6, true, 24.0e6, 1766.0e6, false).find("cannot tune to 6.800 MHz") != std::string::npos);
        // the plugin preset sentence still follows
        CHECK(tuneRefusedMessage(6.8e6, true, 24.0e6, 1766.0e6, true, kOff).find("The nearest it can tune is 24.300 MHz. This preset needs") != std::string::npos);

        // answered somewhere else: both figures and the range are the dial's; the tolerance is judged on the centre
        const std::string m = tuneMismatchMessage(6.8e6, 30.0e6, true, 24.0e6, 1766.0e6, false, kOff);
        CHECK(m == "This radio cannot tune to 7.100 MHz - it answered 30.300 MHz. Its range is 24.300 MHz to 1.766 GHz.");
        CHECK(tuneMismatchMessage(100.0e6, 100.0001e6, true, 24.0e6, 1766.0e6, false, kOff).empty());   // within tolerance: silent whatever the offset
        CHECK(tuneMismatchMessage(6.8e6, 30.0e6, false, 0.0, 0.0, false, kOff) == "This radio cannot tune to 7.100 MHz - it answered 30.300 MHz.");
        CHECK(tuneMismatchMessage(6.8e6, 30.0e6, true, 24.0e6, 1766.0e6, false).find("cannot tune to 6.800 MHz - it answered 30.000 MHz") != std::string::npos);   // no offset: as before

        // a gap in the range (the E4000's 1.09 GHz request, 0.3 MHz offset)
        const std::string g = tuneGapMessage(1090.0e6, true, 975.0e6, 1300.0e6, false, kOff);
        CHECK(g == "This radio cannot tune to 1.090 GHz - it stayed where it was. Its tuner has a gap from 975.300 MHz to 1.300 GHz. The nearest it can tune is 975.300 MHz.");
        CHECK(tuneGapMessage(1000.0e6, true, 975.0e6, 1300.0e6, false, kOff).find("cannot tune to 1.000 GHz") != std::string::npos);
        CHECK(tuneGapMessage(975.0e6, true, 975.0e6, 1300.0e6, false, kOff).empty());   // an edge is tunable
    }

    // LANE KM3 (0.99.121, round 3): EVERY SENTENCE OF A REFUSAL IS SAID IN THE WINDOW'S LANGUAGE, numbers unchanged. In a German window a typed 7.1 MHz read "This radio cannot tune to 7.100 MHz -
    // it stayed where it was. Its range is 24.300 MHz to 1.766 GHz. Die naechste einstellbare Frequenz ist 24.300 MHz." (the front was joined from English literals and no catalogue could hold it).
    // A made-up catalogue ("zz-km3", ASCII, the translation of each sentence is its English with the words changed, the %s places in the same order) stands for a real one: the keys are
    // looked up exactly as a real catalogue's would be, and the figures come from the same code that prints them in English.
    {
        using cascade::gui::tuneGapMessage;
        using cascade::gui::tuneMismatchMessage;
        using cascade::gui::tuneRefusedMessage;
        constexpr double kOff = 0.3e6;
        const std::string en_r = tuneRefusedMessage(6.8e6, true, 24.0e6, 1766.0e6, true, kOff);
        const std::string en_m = tuneMismatchMessage(6.8e6, 30.0e6, true, 24.0e6, 1766.0e6, true, kOff);
        const std::string en_g = tuneGapMessage(1090.0e6, true, 975.0e6, 1300.0e6, true, kOff);
        const char* const catalogue =
            "{\"code\":\"zz-km3\",\"name\":\"Zed\",\"englishName\":\"Zed KM3\",\"machine\":true,\"strings\":{"
            "\"This radio cannot tune to %s - it answered %s.\":\"Zed radio nie moze %s - zed odpowiedzial %s.\","
            "\"This radio cannot tune to %s - it stayed where it was.\":\"Zed radio nie moze %s - zed zostal.\","
            "\"Its range is %s to %s.\":\"Zed zakres %s do %s.\","
            "\"Its tuner has a gap from %s to %s.\":\"Zed tuner ma luke od %s do %s.\","
            "\" The nearest it can tune is %s.\":\" Zed najblizsza %s.\","
            "\"This preset needs a receiver that covers that band.\":\"Zed preset potrzebuje pasma.\"}}";
        std::string err;
        CHECK(cascade::i18n::addCatalogue(catalogue, &err));
        CHECK(cascade::i18n::setLanguage("zz-km3") == "zz-km3");
        const std::string zz_r = tuneRefusedMessage(6.8e6, true, 24.0e6, 1766.0e6, true, kOff);
        const std::string zz_m = tuneMismatchMessage(6.8e6, 30.0e6, true, 24.0e6, 1766.0e6, true, kOff);
        const std::string zz_g = tuneGapMessage(1090.0e6, true, 975.0e6, 1300.0e6, true, kOff);
        std::printf("      %s\n      %s\n      %s\n", zz_r.c_str(), zz_m.c_str(), zz_g.c_str());
        CHECK(zz_r == "Zed radio nie moze 7.100 MHz - zed zostal. Zed zakres 24.300 MHz do 1.766 GHz. Zed najblizsza 24.300 MHz. Zed preset potrzebuje pasma.");
        CHECK(zz_m == "Zed radio nie moze 7.100 MHz - zed odpowiedzial 30.300 MHz. Zed zakres 24.300 MHz do 1.766 GHz. Zed preset potrzebuje pasma.");
        CHECK(zz_g == "Zed radio nie moze 1.090 GHz - zed zostal. Zed tuner ma luke od 975.300 MHz do 1.300 GHz. Zed najblizsza 975.300 MHz. Zed preset potrzebuje pasma.");
        CHECK(zz_r.find("This radio") == std::string::npos && zz_r.find("Its range") == std::string::npos && zz_m.find("it answered") == std::string::npos && zz_g.find("tuner has a gap") == std::string::npos);
        // the optional sentences are still optional: no range, no preset
        CHECK(tuneMismatchMessage(6.8e6, 30.0e6, false, 0.0, 0.0, false, kOff) == "Zed radio nie moze 7.100 MHz - zed odpowiedzial 30.300 MHz.");
        // what leaves the machine is English again (reports carry English whatever the window shows)
        CHECK(cascade::i18n::englishOf(zz_r) == en_r);
        CHECK(cascade::i18n::englishOf(zz_m) == en_m);
        CHECK(cascade::i18n::englishOf(zz_g) == en_g);
        // with English back in force the very same calls give the English of before
        CHECK(cascade::i18n::setLanguage("en") == "en");
        CHECK(tuneRefusedMessage(6.8e6, true, 24.0e6, 1766.0e6, true, kOff) == en_r);
        CHECK(en_r == "This radio cannot tune to 7.100 MHz - it stayed where it was. Its range is 24.300 MHz to 1.766 GHz. The nearest it can tune is 24.300 MHz. This preset needs a receiver that covers that band.");
        CHECK(en_m == "This radio cannot tune to 7.100 MHz - it answered 30.300 MHz. Its range is 24.300 MHz to 1.766 GHz. This preset needs a receiver that covers that band.");
        CHECK(en_g == "This radio cannot tune to 1.090 GHz - it stayed where it was. Its tuner has a gap from 975.300 MHz to 1.300 GHz. The nearest it can tune is 975.300 MHz. This preset needs a receiver that covers that band.");
    }

    // LANE LT1 (0.99.121, round 3): THE SHIPPED GERMAN AND POLISH CATALOGUES SAY THE WHOLE REFUSAL, in the words of the sentence that joins them (" The nearest it can tune is %s." was already
    // translated; the four sentences before it are the round-3 keys). The made-up catalogue above proves the lookup; this proves a real language reads as one message: 7.100 MHz asked of a radio
    // that covers 24.300 MHz to 1.766 GHz and stayed where it was. The two lines are printed so that a person who reads the language can read them.
    {
        using cascade::gui::tuneRefusedMessage;
        const std::string en = tuneRefusedMessage(7.1e6, true, 24.3e6, 1766.0e6, false);
        CHECK(en == "This radio cannot tune to 7.100 MHz - it stayed where it was. Its range is 24.300 MHz to 1.766 GHz. The nearest it can tune is 24.300 MHz.");
        CHECK(cascade::i18n::setLanguage("de") == "de");
        const std::string de = tuneRefusedMessage(7.1e6, true, 24.3e6, 1766.0e6, false);
        CHECK(cascade::i18n::setLanguage("pl") == "pl");
        const std::string pl = tuneRefusedMessage(7.1e6, true, 24.3e6, 1766.0e6, false);
        std::printf("      de: %s\n      pl: %s\n", de.c_str(), pl.c_str());
        CHECK(de == "Dieser Empfänger lässt sich nicht auf 7.100 MHz abstimmen - er blieb, wo er war. Sein Bereich reicht von 24.300 MHz bis 1.766 GHz. Die nächste einstellbare Frequenz ist 24.300 MHz.");
        CHECK(pl == "To radio nie może dostroić się do 7.100 MHz - zostało tam, gdzie było. Jego zakres to od 24.300 MHz do 1.766 GHz. Najbliższa częstotliwość, na jaką można się dostroić, to 24.300 MHz.");
        CHECK(cascade::i18n::setLanguage("en") == "en");
    }

    return testSummary("test_tune_control");
}
