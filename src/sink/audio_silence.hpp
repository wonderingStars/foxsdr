// audio_silence.hpp - THE SWITCH THAT SENDS ALL SOUND NOWHERE (lane E24, 2026-12-01).
//
// With the environment variable FOXSDR_CI_NULL_AUDIO set to exactly "1" this program opens no sound output at all: the
// receiver's sink becomes the null output (sink/null_output.hpp), and the window's signal tone and spoken readout
// (slint/lanek_audio.cpp) make nothing. The tests and the build service set it, so that no test run can be heard,
// whatever volume a settings file says or fails to say. (Before this the build service set the variable and only one
// test read it: the program did not.)
//
// IT IS IN RELEASED BUILDS TOO, because the tests drive the very program that ships. That is safe in one direction
// only, and it is the only direction there is: the variable can take sound away and can never add it, send anything,
// or change a setting or a file. Nothing sets it on a person's computer; if something did, the log says in its sound
// line that the output is the null one.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdlib>
#include <cstring>

namespace cascade::sink {

inline constexpr const char* kNullAudioEnv = "FOXSDR_CI_NULL_AUDIO";

// The sink's "host API" while the switch is on: it is what the log line and openedHostApi() say.
inline constexpr const char* kNullAudioApi = "null output";

// Read at each open, not remembered.
inline bool nullAudioRequested() {
    const char* v = std::getenv(kNullAudioEnv);
    return v != nullptr && std::strcmp(v, "1") == 0;
}

}  // namespace cascade::sink
