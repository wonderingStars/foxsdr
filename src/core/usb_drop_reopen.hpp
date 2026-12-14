// usb_drop_reopen.hpp - A USB RADIO THAT DROPPED OFF THE BUS AND CAME BACK IS OPENED AGAIN, A FEW TIMES AND NO MORE.
//
// A native driver whose transport fails latches deviceDead and nothing more: the radio stayed dead until the person picked it again,
// although Windows often lists it again seconds later. The engine now opens it again when it returns (Engine::pollUsbDropReopen).
// This header holds what it may open and how often, apart from the engine so that the rules read in one place:
//
//   - only a radio our own USB drivers open. SoapySDR has its own rule (autoReopenDue, core/tune_control.hpp) and condemns a driver
//     that faulted; SDRplay's radios belong to its service; a network radio has not "dropped off USB".
//   - ONE attempt for each return of the radio.
//   - at least kUsbDropHoldoffSec between two attempts (the SoapySDR rule's minute). A return inside it is waited out, not lost.
//   - at most kUsbDropMaxReopens attempts inside kUsbDropWindowSec. After that the radio stays closed and the person is told what
//     usually helps: a radio that drops every few seconds is a port, a cable or a power fault that reopening cannot mend.
//
// The person choosing a source - the same radio included - clears the count: that is a new start.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace cascade::core {

inline bool usbDropReopenKind(const std::string& kind) {
    return kind == "rtlsdr" || kind == "hackrf" || kind == "airspy" || kind == "hydrasdr" || kind == "airspyhf" || kind == "mirisdr" ||
           kind == "rx888";
}

// THE RTL-SDR DRIVER HAS ITS OWN RE-OPEN (rtlsdr_source.cpp: three stream restarts, then at most two re-opens in a window) AND RUNS IT FIRST. What it latches dead
// afterwards is the radio it could not bring back, and it says where it was: "reading samples" or "starting the stream" are the two places that recovery ends. A
// radio dead for either of those reasons may still be listed on the bus (the driver gave up on a radio that reopened and did not answer, or that kept dropping), and
// then no USB arrival will ever come for it: the engine looks at the bus once and reopens it, as for the other native radios (0.99.121, lane UB1). Anything else the
// driver latches is not that: a stop the person asked for ("reconnecting the radio") and a reader thread that was abandoned ("stopping the reader thread": the radio
// is condemned for the life of the process and no reopen can take it) are left as they were.
inline bool rtlSdrOwnRecoveryEnded(const std::string& faultedWhile) {
    return faultedWhile == "reading samples" || faultedWhile == "starting the stream";
}

inline constexpr double kUsbDropHoldoffSec = 60.0;
inline constexpr double kUsbDropWindowSec = 600.0;
inline constexpr int kUsbDropMaxReopens = 3;

// When the automatic attempts were made (seconds on the engine's clock), newest last.
class UsbDropHistory {
public:
    // No more attempts for now: the cap's worth of them all lie inside the window.
    bool exhausted(double nowSec) const { return count_ == kUsbDropMaxReopens && nowSec - at_[0] < kUsbDropWindowSec; }
    bool heldOff(double nowSec) const { return count_ > 0 && nowSec - at_[static_cast<std::size_t>(count_ - 1)] < kUsbDropHoldoffSec; }
    void note(double nowSec) {
        if (count_ == kUsbDropMaxReopens) {
            for (std::size_t i = 1; i < at_.size(); ++i) { at_[i - 1] = at_[i]; }
            --count_;
        }
        at_[static_cast<std::size_t>(count_++)] = nowSec;
    }
    void clear() { count_ = 0; }

private:
    std::array<double, kUsbDropMaxReopens> at_{};
    int count_ = 0;
};

// One receiver's dropped radio: what it was, how it was set, and where the waiting stands.
struct UsbDrop {
    bool waiting = false;       // it dropped, and the receiver is still on it (or on the generator after an attempt that failed)
    bool arrived = false;       // something has arrived on the bus since the drop, or since the last attempt
    bool stalled = false;       // it stopped sending samples and the bus still listed it: no arrival will ever come, so it is not waited for (0.99.120)
    unsigned long long handledGen = ~0ull;   // the source change the drop was seen on: one drop is handled once
    std::string kind;
    std::string args;
    std::string label;          // the model, for the log
    int row = -1;               // its row in the source list
    double rateHz = 0.0;
    std::optional<double> centreHz;   // on the air
    std::vector<std::string> gainNames;
    std::vector<float> gainsDb;
    bool agc = false;
    std::string antenna;
    bool restart = false;       // it was playing
    bool stopped = false;       // the person pressed Stop since the receiver was last started: a stop on a faulted pipeline leaves its latch up, so the latch alone is not "playing"
    UsbDropHistory history;
    std::string historyFor;     // the radio the history belongs to (kind and args)

    // The person chose something: nothing is waited for and the count starts again.
    void clear() {
        waiting = false;
        arrived = false;
        stalled = false;
        stopped = false;
        history.clear();
    }
};

}  // namespace cascade::core
