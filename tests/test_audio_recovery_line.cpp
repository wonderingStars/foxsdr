// The audio watchdog's line when it has brought the sound back (0.99.118 fix week, cause 10).
//
// THE FIELD: 64 `audio` issue reports (a fixed sentence: "the sound output stopped and the watchdog restarted it") from about 40 installs, and nothing in them
// said WHICH kind of stop it was - a device that was renumbered or gone, a rate the device refused, no memory. The log lines that did were often outside the
// report's tail (39 of 64). Engine::applyAudioOpenResult now writes one line at the moment the watchdog's re-open worked:
//   audio: the output was restarted by the watchdog - host API <word>, <n> opens were refused, the last with error code <number>
// The host API is a word of the closed list (core/health_events.hpp audioApiWord), the rest are numbers: NEVER a device's name (the operating system hands back
// labels like "Headset (Alice's AirPods Pro)") and never the library's message text.
//
// This pins the line, and the two counters AudioOut keeps for it (a refused open is counted; the count is taken and starts again).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <string>

#include "sink/audio_out.hpp"
#include "test_check.hpp"

using cascade::sink::AudioOut;
using cascade::sink::audioRecoveryLine;

int main() {
    // The line: fixed words and numbers.
    CHECK(audioRecoveryLine("MME", 0, 0) == "audio: the output was restarted by the watchdog - host API mme, no open was refused");
    CHECK(audioRecoveryLine("Windows WASAPI", 3, -9996) ==
          "audio: the output was restarted by the watchdog - host API wasapi, 3 opens were refused, the last with error code -9996");
    CHECK(audioRecoveryLine("ALSA", 1, -9985) ==
          "audio: the output was restarted by the watchdog - host API alsa, 1 open was refused, the last with error code -9985");
    CHECK(audioRecoveryLine("Windows DirectSound", 2, -9999).find("host API dsound") != std::string::npos);
    CHECK(audioRecoveryLine("", 1, 0).find("host API none") != std::string::npos);   // nothing open: the closed list's own word

    // A host API name that is not one of ours - or one that carries a person's name - is a word of the list, not itself.
    {
        const std::string line = audioRecoveryLine("Headset (Alice's AirPods Pro)", 2, -9996);
        CHECK(line.find("Alice") == std::string::npos && line.find("AirPods") == std::string::npos && line.find("Headset") == std::string::npos);
        CHECK(line.find("host API ") != std::string::npos);
    }

    // THE REFUSED PICK'S LINE (0.99.119): the same rule - a word of the closed list and a number, and what became of the sound.
    {
        using cascade::core::health::AudioApi;
        CHECK(cascade::sink::audioRefusedPickLine(AudioApi::Wasapi, -9997) ==
              "audio: the chosen output was refused (host API wasapi, error -9997); the previous output keeps playing");
        CHECK(cascade::sink::audioRefusedPickLine(AudioApi::None, 0) ==
              "audio: the chosen output was refused (host API none, error 0); the previous output keeps playing");
    }

    // The counters: every refused open is counted (the sound output is the null one under the test harness; a device that cannot exist is refused the same
    // way on every machine), the count is taken and starts again, and a refusal that is not PortAudio's carries no error number.
    {
        AudioOut out;
        CHECK(out.takeRefusedOpens() == 0u);
        CHECK(out.lastOpenErrorCode() == 0);
        CHECK(!out.open(1 << 20, 48000.0));
        CHECK(!out.open(1 << 20, 48000.0));
        CHECK(out.lastOpenErrorCode() == 0);
        CHECK(out.takeRefusedOpens() == 2u);
        CHECK(out.takeRefusedOpens() == 0u);
        CHECK(!out.open(-1, 48000.0, 3));   // an unusable layout: refused, counted
        CHECK(out.takeRefusedOpens() == 1u);
    }
    return testSummary("test_audio_recovery_line");
}
