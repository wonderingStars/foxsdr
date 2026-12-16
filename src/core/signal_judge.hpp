// signal_judge.hpp - "IS THE RADIO HEARING ANYTHING?" (lane NS1, 0.99.121). One pure answer for first sound and for the first-run setup's radio check.
//
// WHAT IT ANSWERS: given the spectrum frames of a look across a band (one frame per centre the radio was tuned to), is there ANY real signal above the floor anywhere in
// it? Not "is there a full FM broadcast station" (first sound's own, stricter question, core/first_sound.hpp scoreFrame): any signal wide enough to be one. A radio that
// answers yes is receiving; a radio that answers no, after a second look, has no antenna, a broken antenna lead or a dead input.
//
// HOW (measured on a real RTL-SDR with nothing on its antenna input, 12 looks of 13 centres, 2026-12-14):
//   1. Each frame is read against its OWN floor (the 20th percentile of its middle, so a band full of stations still has one).
//   2. THE RADIO'S OWN ARTEFACTS ARE TAKEN OUT. A radio's spurs and filter shape sit at the same OFFSET FROM ITS CENTRE whatever it is tuned to (the RTL-SDR here has a
//      40 kHz wide hump, 10 to 17 dB high, 404 kHz above its centre, in every frame). A station sits at one FREQUENCY, so it moves across offsets from step to step. With
//      six or more centres the 25th percentile over the centres, per offset, is the radio's background and is subtracted. With fewer, no background is known: only a
//      signal stronger than kLoneStepMinDb counts (the hump above is 17 dB), and the answer says so (backgroundKnown = false).
//   3. A signal is a run of kWindowHz where at least kWindowFraction of the bins stand kBinAboveDb over the background-free floor and the run's mean power stands
//      kSignalMinDb over it. A narrow spur, however high, is not one.
// On the 156 real noise-only centres no run passed even the width test (margin: a station 8, 10 or 25 dB over the floor, added to the same frames, is found every time in the test; the decision threshold is a 6 dB mean).
//
// WHAT IT DOES NOT DO: tune, open or read a radio, log, or know about FM. The caller gives it frames and a band to judge within (or none), and reads the answer. The same
// frame geometry (bin count and span) is required for every step of one look; a frame of another geometry is ignored.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_SIGNAL_JUDGE_HPP
#define CASCADE_CORE_SIGNAL_JUDGE_HPP

#include <cstddef>
#include <vector>

namespace cascade::core::signal {

struct Finding {
    bool heard = false;            // some real signal stands above the floor somewhere in the look
    double hz = 0.0;               // the middle of the strongest one (absolute frequency), when heard
    double aboveFloorDb = 0.0;     // how far its mean power stands above the background-free floor
    double widthHz = 0.0;          // how wide it is where it stands 3 dB or more above the floor
    bool backgroundKnown = false;  // false: fewer than kMinStepsForBackground frames were given, so only a strong signal is believed
    std::size_t steps = 0;         // frames judged
};

// WHAT WAS HEARD AT ONE FREQUENCY (SignalLook::at).
struct Place {
    bool judged = false;   // a frame of the look covered it
    bool heard = false;    // and something stands above the floor there
};

class SignalLook {
public:
    static constexpr std::size_t kMinStepsForBackground = 6;
    static constexpr double kWindowHz = 25000.0;       // a signal is at least this wide
    static constexpr double kWindowFraction = 0.70;    // of its bins ...
    static constexpr double kBinAboveDb = 4.0;         // ... stand this far over the floor
    static constexpr double kSignalMinDb = 6.0;        // and its mean power stands this far over it
    static constexpr double kLoneStepMinDb = 20.0;     // with no background known: stronger than any artefact measured (17 dB)
    static constexpr double kUsableHalf = 0.40;        // of the span: the middle of a capture, where its filters have not rolled off
    static constexpr double kDcHalfHz = 6000.0;        // the radio's own centre spike

    // One averaged frame (dB, lowest frequency first, covering centreHz +- spanHz/2). Non-finite bins are read as the floor.
    void addStep(const float* binsDb, std::size_t n, double centreHz, double spanHz);
    // The answer for every step added so far. Cheap enough to ask after each step.
    Finding finding() const;
    // Is there anything AT this frequency? The softer rule, for "may the radio go back to where somebody was listening": one window wide, within kPlaceSlackHz of it,
    // and kSignalMinDb even with no background known (a wrong yes leaves a person where they were; a wrong no takes a weak station from them).
    Place at(double hz) const;
    static constexpr double kPlaceSlackHz = 10000.0;
    std::size_t steps() const { return entries_.size(); }
    void clear();

private:
    std::vector<float> background() const;   // the radio's own background per offset; zeros with too few steps
    struct Entry {
        double centreHz = 0.0;
        std::vector<float> rel;   // dB over this frame's own floor
    };
    std::vector<Entry> entries_;
    std::size_t n_ = 0;
    double spanHz_ = 0.0;
};

// One look at one frame, for a caller that has only one: the same judge with no background known. `heard` is true only for a signal stronger than kLoneStepMinDb.
Finding judgeFrame(const float* binsDb, std::size_t n, double centreHz, double spanHz);

}  // namespace cascade::core::signal

#endif  // CASCADE_CORE_SIGNAL_JUDGE_HPP
