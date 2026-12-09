// first_sound_host.hpp - where core/first_sound.hpp meets the engine's command table (FI4). It reads what any window reads (the state, the DEVICES and
// SAMPLE_RATES lists, the facts, the newest spectrum frame) and sends the commands a person's own keys send. BOTH WINDOWS USE IT (0.99.119; it was the new
// window's own file until then). No Slint, no ImGui and no engine headers: a window hands it four functions, and the tests hand it a real engine's.
//
// NOTHING ABOUT A FREQUENCY IS LOGGED: the log travels in problem reports, which never carry a tuned frequency. The log says how it ended and how long it took.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_FIRST_SOUND_HOST_HPP
#define CASCADE_CORE_FIRST_SOUND_HOST_HPP

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/first_sound.hpp"
#include "foxsdr_api.h"

namespace cascade::core::firstsound {

class FirstSoundHost {
public:
    struct Io {
        // read_list's contract over radio 1's lists, and a fact's whole text (false: no such fact)
        std::function<std::int32_t(std::uint32_t list, std::uint32_t index, FoxListItem* out)> readList;
        std::function<bool(const std::string& key, std::string& out)> fact;
        std::function<void(const FoxCommand&)> submit;
        // read_spectrum's contract: FOXAPI_OK and a frame newer than sinceSeq, else nothing written
        std::function<std::int32_t(std::uint64_t sinceSeq, FoxSpectrumInfo& info, float* bins, std::uint32_t cap)> spectrum;
    };
    FirstSoundHost(Io io, Band band);

    void tick(const FoxReceiverState& state, double nowS);

    bool finished() const { return controller_.finished(); }
    Result result() const { return controller_.result(); }
    const Controller& controller() const { return controller_; }
    // The one line to show now ("" none): from the end until the person tunes somewhere else, or kLineS seconds.
    const std::string& line() const { return line_; }
    static constexpr double kLineS = 90.0;

private:
    std::string firstRadioId();
    void send(const Action& action);

    Io io_;
    Controller controller_;
    std::vector<float> bins_;
    std::uint64_t seq_ = 0;
    std::string radioId_;
    double radioLookS_ = -1.0;
    std::string line_;
    bool ended_ = false;
    double endedS_ = 0.0;
    double settledHz_ = 0.0;   // where the dial came to rest under the line
};

// Io::spectrum answered from a frame the window has ALREADY read and kept (the old window reads the spectrum in one place only), so nothing is read twice.
// `frame` is the whole frame and `seq` its sequence (0: none kept). More bins than `cap` are reduced as the table reduces them, to the maximum of each group,
// so a narrow carrier survives.
std::int32_t keptFrameSpectrum(const std::vector<float>& frame, std::uint64_t seq, double centreHz, double spanHz, std::uint64_t sinceSeq, FoxSpectrumInfo& info,
                               float* bins, std::uint32_t cap);

// WHAT A WINDOW CALLS, once, when the engine has published (a couple of frames in). `start` is what the window knows (its testRun and optIn are filled here,
// from `configPath` and the environment, so the two windows cannot differ); the adapter when first sound runs on this start, null when it does not.
std::unique_ptr<FirstSoundHost> startFirstSound(Startup start, const std::string& configPath, FirstSoundHost::Io io);

}  // namespace cascade::core::firstsound

#endif  // CASCADE_CORE_FIRST_SOUND_HOST_HPP
