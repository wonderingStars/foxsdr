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
#include <cstdio>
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
    // `allowedDrivers`: when not empty, only radios of these driver keys are used ("rtlsdr", "uhd"): a TEST RUN's seam (FOXSDR_FIRST_SOUND_DRIVERS, honoured only in a
    // bounded or test run, never on a person's profile) so a second radio on the desk can be tried alone. `traceDir`: when not empty, every frame the scan sees is written
    // there (trace.txt, trace.bin: frequencies are in it), again only in a bounded or test run.
    FirstSoundHost(Io io, Band band, std::vector<std::string> allowedDrivers = {}, std::string traceDir = {});

    void tick(const FoxReceiverState& state, double nowS);
    // Before the first tick: "look for stations again" with the radio that is open (Controller::lookAgain).
    void lookAgain() { controller_.lookAgain(); }
    void playTheOpenRadio() { controller_.playTheOpenRadio(); }
    void countPicksFromNow() { controller_.countPicksFromNow(); }
    // The settings folder: where the answer is noted, when the search was owed there (setup_flow.hpp).
    void rememberAnswerIn(const std::string& settingsDir) { answerDir_ = settingsDir; }
    bool countsPicksFromNow() const { return controller_.countsPicksFromNow(); }

    bool finished() const { return controller_.finished(); }
    Result result() const { return controller_.result(); }
    const Controller& controller() const { return controller_; }
    // The one line to show now ("" none): from the end until the person tunes somewhere else, or kLineS seconds.
    const std::string& line() const { return line_; }
    std::string refusal() const { return controller_.refusal(); }
    ~FirstSoundHost();
    FirstSoundHost(const FirstSoundHost&) = delete;
    FirstSoundHost& operator=(const FirstSoundHost&) = delete;
    static constexpr double kLineS = 90.0;

private:
    struct Radios {
        std::string native;   // SELECT_SOURCE's text for the first native radio that hears FM (an RTL-SDR before the others)
        std::string soapy;    // ... and for the first SoapySDR one that may
    };
    Radios firstRadios();
    bool allowed(const std::string& driverKey) const;
    void readRange(View& v);
    void send(const Action& action);

    Io io_;
    Controller controller_;
    std::vector<float> bins_;
    std::uint64_t seq_ = 0;
    std::string radioId_;
    std::string soapyId_;
    double radioLookS_ = -1.0;
    std::vector<std::string> allowedDrivers_;
    std::string traceDir_;
    std::FILE* traceTxt_ = nullptr;
    std::FILE* traceBin_ = nullptr;
    std::string line_;
    bool ended_ = false;
    void answered();
    std::string answerDir_;
    bool watching_ = false;         // ended with no answer: watching for the person's own hand
    std::uint64_t picks_ = 0;       // sources chosen, as last read
    std::uint32_t device_ = 0;      // the radio's open flags when the dial was last noted...
    double leftHz_ = 0.0;           // ...and where the dial was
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
