// silent_audio.hpp - NO TEST MAKES A SOUND (lane E24, 2026-12-01).
//
// The standing rule was that no test run makes a sound on the person's computer, and nothing enforced it: the window's
// drive runner wrote settings with no volume (so the program's own 0.5 applied) and the program did not read the one
// variable the harness set. This header is the in-process half of the guarantee. Including it (every test that includes
// test_check.hpp does) sets FOXSDR_CI_NULL_AUDIO=1 in the test's own environment before main() runs, so:
//   * a sink the test opens itself, or an Engine it builds in-process, is the NULL OUTPUT (src/sink/null_output.hpp):
//     no sound device is opened at all;
//   * every program the test starts inherits the variable and does the same.
// The ctest half is cmake/NoOutsideReports.cmake, which puts the same variable on every registered test (so a test that
// includes neither this header nor test_check.hpp is covered too).
//
// A TEST WHOSE SUBJECT IS THE REAL SOUND OUTPUT says so by calling foxsdrTestUsesRealSoundOutput("why") first thing.
// It must then hand a real stream nothing but silence (write zeros, write nothing, or set the volume to 0).
// tests/test_silent_audio.cpp holds the list of the files that may call it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdio>
#include <cstdlib>

namespace foxsdr_test_audio {

inline constexpr const char* kNullAudioEnv = "FOXSDR_CI_NULL_AUDIO";

// nullptr removes the variable. On Windows _putenv_s changes both the C runtime's copy (what getenv reads) and the
// process's own block (what a child inherits).
inline void setNullAudioEnv(const char* value) {
#if defined(_WIN32)
    _putenv_s(kNullAudioEnv, value != nullptr ? value : "");
#else
    if (value != nullptr) {
        ::setenv(kNullAudioEnv, value, 1);
    } else {
        ::unsetenv(kNullAudioEnv);
    }
#endif
}

inline const bool kSilencedAtStart = (setNullAudioEnv("1"), true);

}  // namespace foxsdr_test_audio

// THE ONE WAY OUT. `why` is printed, so a test log says which runs reached the real sound system and why.
inline void foxsdrTestUsesRealSoundOutput(const char* why) {
    foxsdr_test_audio::setNullAudioEnv(nullptr);
    std::printf("real sound output (silence only): %s\n", why);
}
