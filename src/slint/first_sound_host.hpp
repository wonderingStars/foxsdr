// first_sound_host.hpp - where core/first_sound.hpp meets the engine's command table (FI4). It reads what any window reads (the state, the DEVICES and
// SAMPLE_RATES lists, the facts, the newest spectrum frame) and sends the commands a person's own keys send. No Slint and no engine headers: the window hands it
// three functions, and tests/test_slint_first_sound.cpp hands it a real engine's.
//
// NOTHING ABOUT A FREQUENCY IS LOGGED: the log travels in problem reports, which never carry a tuned frequency. The log says how it ended and how long it took.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "core/first_sound.hpp"
#include "foxsdr_api.h"
#include "kit_logic.hpp"

namespace foxsdr::slintfirst {

class FirstSoundHost {
public:
    struct Io {
        foxsdr::slintkit::TableReader* table = nullptr;   // radio 1's lists and the facts
        std::function<void(const FoxCommand&)> submit;
        // read_spectrum's contract: FOXAPI_OK and a frame newer than sinceSeq, else nothing written
        std::function<std::int32_t(std::uint64_t sinceSeq, FoxSpectrumInfo& info, float* bins, std::uint32_t cap)> spectrum;
    };
    FirstSoundHost(Io io, cascade::core::firstsound::Band band);

    void tick(const FoxReceiverState& state, double nowS);

    bool finished() const { return controller_.finished(); }
    cascade::core::firstsound::Result result() const { return controller_.result(); }
    const cascade::core::firstsound::Controller& controller() const { return controller_; }
    // The one line to show now ("" none): from the end until the person tunes somewhere else, or kLineS seconds.
    const std::string& line() const { return line_; }
    static constexpr double kLineS = 90.0;

private:
    std::string firstRadioId();
    void send(const cascade::core::firstsound::Action& action);

    Io io_;
    cascade::core::firstsound::Controller controller_;
    std::vector<float> bins_;
    std::uint64_t seq_ = 0;
    std::string radioId_;
    double radioLookS_ = -1.0;
    std::string line_;
    bool ended_ = false;
    double endedS_ = 0.0;
    double settledHz_ = 0.0;   // where the dial came to rest under the line
};

}  // namespace foxsdr::slintfirst
