// plain_error.hpp - NO BARE CODES. Two rules and one rewrite (FI10, "plain-language errors everywhere", 0.99.118).
//
// WHY. A radio that will not open says why in the driver's own words: "the demodulator's I2C repeater would not switch on", "a control transfer failed (Windows
// error 31)". Those words are what a bug report and the failure classifier need, and they are not what a person needs, who needs to know what happened and what
// to do about it. The drivers hold several hundred such sentences, their tests and the classifier read them, and none of them is in a translation catalogue. So
// the driver's words stay exactly as they are, and the ONE place they meet the screen puts a plain sentence in front of them and keeps them, whole, in brackets
// after it ("Details: ..."). Logs, reports, the engine's facts and the classifier see the unchanged text.
//
//   bareCodeProblem()  THE BUILD GATE (tests/test_plain_errors.cpp scans src/ with it): a sentence that is only a code, or carries a code outside brackets.
//   isDeveloperText()  THE DISPLAY RULE: does this text need the plain sentence in front of it?
//   plainSourceLine()  the receiver's error line as a window shows it.
//   plainStoppedText() the "Device stopped" card's reason as a window shows it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PLAIN_ERROR_HPP
#define CASCADE_CORE_PLAIN_ERROR_HPP

#include <string>
#include <string_view>

namespace cascade::core::plainerr {

// "" when `sentence` is acceptable; otherwise what is wrong with it, in English (for the test's message). A code may appear INSIDE brackets, round or square.
// Two faults are found:
//   a code outside brackets: "error 31", "error %d", "HRESULT 0x80070005", "LIBUSB_ERROR_IO";
//   nothing but a code: "Error %d", "failed (%lu)" - no word says WHAT failed.
// What it cannot find, and a person must: a sentence that says what happened but not what to do.
std::string bareCodeProblem(std::string_view sentence);

// True when `text` is a developer's text: it fails bareCodeProblem, or it names a thing only a programmer knows (a transfer, a register, an endpoint, a Windows
// call, a Windows error number even in brackets, ...). A sentence a driver already wrote for a person ("another program is using the radio...") is not.
bool isDeveloperText(std::string_view text);

// The receiver's error line (fact.status.sourceError) as the window shows it.
//   * "<radio> did not open: <driver's words>. The receiver is running on the signal generator."  with developer words: "<radio> did not open. <what to do>
//     (Details: <driver's words>) The receiver is running on the signal generator."  (the same tail, so core/source_fallback.hpp standInSentence still holds)
//   * any other developer text (a refused control): "<what to do> (Details: <the text>)"
//   * anything else, including "": unchanged.
std::string plainSourceLine(const std::string& line);

// The reason on the "Device stopped" card (fact.status.deviceFault), the same rule: "<what to do> (Details: <reason>)", or the reason unchanged.
std::string plainStoppedText(const std::string& reason);

// A Patch page radio's error line (the list entry's detail) as the window shows it: one of the radio problems this file knows (plain_error.cpp, knownRadioProblem)
// gets its sentence and the line in "(Details: ...)"; every other note is unchanged.
std::string plainPatchNote(const std::string& note);

// True when `text` is one of the HPSDR sentences (core/hpsdr_words.hpp), which are written for the person and shown whole (lane HL1).
bool isHpsdrSentence(const std::string& text);
// True when `line` is the "<radio> did not open: ..." sentence of an HPSDR radio, the generator running in its place.
bool isHpsdrStandIn(const std::string& line);
// (lane HF1) True when `english` is the "no HPSDR radio answered at <address>" sentence (core/hpsdr_words.hpp, kNoAnswerAt); `host` is then that address.
bool hpsdrNoAnswerAtHost(const std::string& english, std::string& host);

}  // namespace cascade::core::plainerr

#endif  // CASCADE_CORE_PLAIN_ERROR_HPP
