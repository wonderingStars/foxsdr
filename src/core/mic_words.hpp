// mic_words.hpp - what the Transmit page says when no microphone opens (lane RF1). The audio layer gives no reason there (sink/audio_in.cpp returns only "not open"), so the
// sentence names the two things a person can check.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_MIC_WORDS_HPP
#define CASCADE_CORE_MIC_WORDS_HPP

#include "core/i18n.hpp"

namespace cascade::core {

#ifdef _WIN32
inline constexpr const char* kNoMicrophone = FOX_TR_NOOP("no microphone could be opened. Check that one is connected, and that Windows lets desktop programs use it (Windows Settings, then Privacy & security, then Microphone).");
#else
inline constexpr const char* kNoMicrophone = FOX_TR_NOOP("no microphone could be opened");
#endif

}  // namespace cascade::core

#endif  // CASCADE_CORE_MIC_WORDS_HPP
