// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// TEXT THAT MUST CROSS A FIXED FIELD OF THE ENGINE API (FoxListItem::detail holds 159 bytes, and the API header does not change). A field is filled in one of three ways, by what it carries:
//
//   a SENTENCE or a line of words      copyListSentence: cut between two characters and ending "...", so that it is seen to be cut.
//   a PATH or an id WITH a whole fact  the engine cuts it as it always has (between two characters); the reader asks listTextMayBeCut and reads the fact.
//   a PATH with no whole value beside  copyWholeOrNothing: the whole of it, or nothing. A cut path is a different path.
//
// A cut between two characters leaves the field SHORT of full - a character is up to four bytes - so "is it full?" is not "was it cut?".
//
// Allocation-free. Engine-clean: the standard library and utf8_text.hpp only.
#pragma once

#include <cstddef>
#include <cstring>

#include "core/utf8_text.hpp"

namespace cascade::core {

// True when the field may hold less than was meant for it: anything within the width of one character of full.
template <std::size_t N>
inline bool listTextMayBeCut(const char (&field)[N]) {
    static_assert(N > 4, "too small for the test to mean anything");
    const void* nul = std::memchr(field, '\0', N);
    const std::size_t length = nul != nullptr ? static_cast<std::size_t>(static_cast<const char*>(nul) - field) : N;
    return length + 4 >= N;
}

template <std::size_t N>
inline void copyListSentence(char (&dst)[N], const char* src) {
    static_assert(N > 4, "no room for a cut sentence");
    if (src == nullptr) { src = ""; }
    const std::size_t length = std::strlen(src);
    if (length < N) {
        std::memcpy(dst, src, length + 1);
        return;
    }
    const std::size_t keep = utf8Floor(src, N - 4);
    std::memcpy(dst, src, keep);
    std::memcpy(dst + keep, "...", 4);
}

template <std::size_t N>
inline void copyWholeOrNothing(char (&dst)[N], const char* src) {
    if (src == nullptr) { src = ""; }
    const std::size_t length = std::strlen(src);
    if (length >= N) {
        dst[0] = '\0';
        return;
    }
    std::memcpy(dst, src, length + 1);
}

}  // namespace cascade::core
