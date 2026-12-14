// test_auto_gain_note.cpp - the sentence the program says when a radio will not put back the remembered automatic gain (lane KM1, 0.99.121, ledger row 58).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/auto_gain_note.hpp"
#include "test_check.hpp"

using namespace cascade::core::autogainnote;

int main() {
    CHECK(sentence(false) == "This radio has no automatic gain, so it stays on manual gain.");
    CHECK(sentence(true) == "The radio did not accept automatic gain, so it stays on manual gain.");
    CHECK(sentence(true) != sentence(false));
    // two sentences, neither of which names a radio, a serial or an address
    CHECK(sentence(false).find("serial") == std::string::npos && sentence(true).find("serial") == std::string::npos);
    // added to an empty line, to a line that has a notice, and only once
    CHECK(addedTo("", "X.") == "X.");
    CHECK(addedTo("Sample rate coerced.", "X.") == "Sample rate coerced. X.");
    CHECK(addedTo("Sample rate coerced. X.", "X.") == "Sample rate coerced. X.");
    CHECK(addedTo("note", "") == "note");
    return testSummary("test_auto_gain_note");
}
