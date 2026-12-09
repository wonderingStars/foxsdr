// test_list_text.cpp - text that must cross a fixed field of the engine API (core/list_text.hpp). What the engine's lists and the windows' readers do with it is held by test_engine_api_03, test_slint_host_extend,
// test_slint_host_patch and test_slint_radio_mix_host.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/list_text.hpp"
#include "core/utf8_text.hpp"
#include "test_check.hpp"

#include <cstdio>
#include <cstring>
#include <string>

using cascade::core::copyListSentence;
using cascade::core::copyWholeOrNothing;
using cascade::core::listTextMayBeCut;

namespace {

// No character of `s` is split: every lead byte is followed by as many continuation bytes as it promises, and none stands alone.
bool wholeCharacters(const char* s) {
    for (std::size_t i = 0; s[i] != '\0';) {
        const auto c = static_cast<unsigned char>(s[i]);
        const std::size_t want = c < 0x80 ? 1 : (c >= 0xC0 && c < 0xE0) ? 2 : (c >= 0xE0 && c < 0xF0) ? 3 : (c >= 0xF0 && c < 0xF8) ? 4 : 0;
        if (want == 0) { return false; }
        for (std::size_t k = 1; k < want; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0u) != 0x80u) { return false; }
        }
        i += want;
    }
    return true;
}

void sentences() {
    char f[160];
    copyListSentence(f, "short");
    CHECK(std::string(f) == "short" && !listTextMayBeCut(f));
    copyListSentence(f, nullptr);
    CHECK(f[0] == '\0' && !listTextMayBeCut(f));
    copyListSentence(f, std::string(159, 'a').c_str());   // it fits exactly: not marked
    CHECK(std::string(f) == std::string(159, 'a'));
    CHECK(listTextMayBeCut(f));                           // ...and a reader that cannot know asks the fact, which says the same
    copyListSentence(f, std::string(160, 'a').c_str());   // one too many
    CHECK(std::string(f) == std::string(156, 'a') + "...");
    CHECK(listTextMayBeCut(f));
    // two, three and four byte characters at every offset around the cut: marked, never split, never longer than the field
    for (const char* ch : {"\xc3\xa9", "\xe2\x82\xac", "\xf0\x9f\x93\xbb"}) {
        for (std::size_t lead = 150; lead <= 160; ++lead) {
            const std::string text = std::string(lead, 'a') + ch + std::string(40, 'b');
            copyListSentence(f, text.c_str());
            const std::string got = f;
            CHECK(got.size() >= 153 && got.size() <= 159);
            CHECK(got.substr(got.size() - 3) == "...");
            CHECK(wholeCharacters(f));
            CHECK(text.compare(0, got.size() - 3, got, 0, got.size() - 3) == 0);   // what is shown is the beginning of the sentence
            CHECK(listTextMayBeCut(f));
        }
    }
}

// The engine's older cut (formatUtf8: between two characters, no mark) is seen by listTextMayBeCut whatever the character at the cut.
void anUnmarkedCutIsSeen() {
    char f[160];
    for (const char* ch : {"a", "\xc3\xa9", "\xe2\x82\xac", "\xf0\x9f\x93\xbb"}) {
        for (std::size_t lead = 150; lead <= 170; ++lead) {
            const std::string text = std::string(lead, 'a') + ch + std::string(40, 'b');
            cascade::core::formatUtf8(f, sizeof(f), "%s", text.c_str());
            CHECK(std::strlen(f) < text.size());   // cut
            CHECK(listTextMayBeCut(f));
        }
    }
    cascade::core::formatUtf8(f, sizeof(f), "%s", std::string(155, 'a').c_str());
    CHECK(!listTextMayBeCut(f));
}

void paths() {
    char f[160];
    copyWholeOrNothing(f, "C:/recordings/take.wav");
    CHECK(std::string(f) == "C:/recordings/take.wav");
    const std::string full(159, 'p');
    copyWholeOrNothing(f, full.c_str());
    CHECK(std::string(f) == full);
    copyWholeOrNothing(f, (full + "q").c_str());
    CHECK(f[0] == '\0');
    copyWholeOrNothing(f, nullptr);
    CHECK(f[0] == '\0');
}

}  // namespace

int main() {
    sentences();
    anUnmarkedCutIsSeen();
    paths();
    std::printf("test_list_text\n");
    return testSummary("test_list_text");
}
