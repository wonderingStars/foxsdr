// screenlook_logic.hpp - WHAT THE SCREEN REMEMBERS OF THE SPECTRUM AND WATERFALL CHOICES: the trace mode, the colour map, the waterfall's speed, its time stamps, the trace's shape, the peak
// labels, the band zoom and the Tune step; and (lane UB1) the radio type picked under "Network radios" on the SYSTEM page.
//
// WHY (a tester, 0.99.117: "my settings are lost"). All eight lived in local variables of main.cpp, so every restart put them back to their defaults while the mode, the passband and the squelch
// (the engine's settings) came back.
//
// WHERE THEY ARE SAVED: in the interface half of the settings, as one text, AppConfig::screenLook. A key of its own rather than an entry in the 3D views' text (view3d), because that text is
// dropped whole past 2,048 bytes and twelve saved layouts already take most of it. An older version ignores a key it does not know. The range (Automatic / Manual) is not here: it has its own
// field, waterfallRangeMode, which the classic window shares.
//
// THE TEXT: `trace=2;map=11;speed=3;stamps=1;shape=2;peaks=2;step=25000;netkind=hpsdr2;zoom=near:200000`. Reading is lenient (an unknown key or a number out of range is skipped and the default stays).
// `zoom` is written last and takes the rest of the text, because a band's name is the user's band plan's own words.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace foxsdr::slintscreen {

constexpr int kTraceModeCount = 5;     // normal, peak hold, average, persistence, min hold
constexpr int kStampModeCount = 3;     // age, UTC, local
constexpr int kTraceShapeCount = 3;    // line, filled, bars
constexpr int kPeakChoiceCount = 4;    // off, 3, 5, 8

struct ScreenChoices {
    int traceMode = 1;                 // peak hold: what the window starts with
    int palette = 0;
    int speed = 0;
    int stamps = 0;
    int shape = 0;
    int peaks = 0;
    double tuneStepHz = 10000.0;
    std::string zoom;                  // the Band zoom pick: "" the full span, "band:<name>", "near:<width in Hz>" (zoomKeyOfBand / zoomKeyAroundTuned)
    std::string netKind;               // "Network radios": the picked type by its id (slintlanel::sourceKinds), "" none picked. By id, not by row: the list gains rows.
    bool operator==(const ScreenChoices&) const = default;
};

std::string screenChoicesText(const ScreenChoices& c);
// `defaults` is what a missing, unknown or out-of-range value keeps.
ScreenChoices parseScreenChoices(const std::string& text, const ScreenChoices& defaults);

// The Band zoom pick as it is kept: by what it names, not by its place in the list (the list's bands change with the tuning and the band plan).
std::string zoomKeyOfBand(const std::string& name);
std::string zoomKeyAroundTuned(double widthHz);
// The place of `saved` among the list's keys (keys[0] is the full span, ""); -1 when the list does not offer it now, or when there is nothing to put back.
int zoomChoiceOf(const std::vector<std::string>& keys, const std::string& saved);

// PUTTING THE SAVED BAND ZOOM BACK, ONCE. The list of bands and the radio's span are known only once there is a spectrum (a restored radio opens on a worker, and the receiver may not be
// started at once), so the host asks, from the first spectrum on, until the list offers the saved pick: for about ten seconds from that first ask. It stops for good the moment the user
// touches the picture's zoom (cancel).
class ZoomRestore {
public:
    static constexpr long kWindowTicks = 300;
    void arm(const std::string& saved) { saved_ = saved; first_ = -1; }
    bool pending() const { return !saved_.empty(); }
    void cancel() { saved_.clear(); }
    // The index to apply now, or -1 (not yet, or nothing to do). An index is given once.
    int due(long tick, const std::vector<std::string>& keys);

private:
    std::string saved_;
    long first_ = -1;   // the tick of the first ask
};

}  // namespace foxsdr::slintscreen
