// plain_error.cpp - see plain_error.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/plain_error.hpp"

#include <cctype>
#include <cstring>
#include <vector>

#include "core/health_events.hpp"
#include "core/hpsdr_words.hpp"
#include "core/i18n.hpp"
#include "core/source_fallback.hpp"
#include "core/utf8_text.hpp"

namespace cascade::core::plainerr {

using cascade::i18n::tr;

namespace {

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isAlpha(char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0 && static_cast<unsigned char>(c) < 0x80; }
bool isHex(char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; }

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
    }
    return out;
}

// `s` with every bracketed part - round or square, nested - taken out. An unmatched opening bracket hides nothing.
std::string outsideBrackets(std::string_view s) {
    std::string out;
    std::size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (c == '(' || c == '[') {
            const char close = c == '(' ? ')' : ']';
            int depth = 0;
            std::size_t j = i;
            for (; j < s.size(); ++j) {
                if (s[j] == c) { ++depth; }
                if (s[j] == close && --depth == 0) { break; }
            }
            if (j < s.size()) {
                out += ' ';
                i = j + 1;
                continue;
            }
        }
        out += c;
        ++i;
    }
    return out;
}

// The length of a NUMERIC placeholder at s[i] - %d %i %u %x %X, with flags, width and an l / ll / z, or {:x} - and 0 when there is none. %s is not one: it carries
// a name or a reason, which is judged where it is written.
std::size_t numericSpecAt(std::string_view s, std::size_t i) {
    if (i >= s.size() || s[i] != '%') { return 0; }
    std::size_t j = i + 1;
    while (j < s.size() && (isDigit(s[j]) || s[j] == '-' || s[j] == '+' || s[j] == '#' || s[j] == '.' || s[j] == '*')) { ++j; }
    while (j < s.size() && (s[j] == 'l' || s[j] == 'z' || s[j] == 'h')) { ++j; }
    if (j < s.size() && (s[j] == 'd' || s[j] == 'i' || s[j] == 'u' || s[j] == 'x' || s[j] == 'X')) { return j + 1 - i; }
    return 0;
}

// The words of `s` (ASCII letters, with the apostrophe and the underscore), lower-cased, numeric placeholders and %s left out.
std::vector<std::string> wordsOf(std::string_view s) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '%') {
            const std::size_t n = numericSpecAt(s, i);
            if (n != 0) {
                i += n;
                continue;
            }
            if (i + 1 < s.size() && s[i + 1] == 's') {
                i += 2;
                continue;
            }
        }
        if (isAlpha(s[i])) {
            std::string w;
            while (i < s.size() && (isAlpha(s[i]) || isDigit(s[i]) || s[i] == '\'' || s[i] == '_')) { w += s[i++]; }
            out.push_back(lower(w));
            continue;
        }
        if (isDigit(s[i])) {  // a number, "0x80070005" and "04B4" with it: not a word
            while (i < s.size() && (isAlpha(s[i]) || isDigit(s[i]))) { ++i; }
            continue;
        }
        ++i;
    }
    return out;
}

// A number, or a numeric placeholder, written straight after a word that introduces a code: "error 31", "status: %d", "HTTP -1", "HRESULT 0x...".
bool codeAfterCodeWord(std::string_view s) {
    const std::string low = lower(s);
    static const char* const kWords[] = {"error", "code", "status", "rc", "errno", "hresult", "result", "http"};
    for (const char* w : kWords) {
        const std::string word = w;
        std::size_t at = 0;
        while ((at = low.find(word, at)) != std::string::npos) {
            const bool starts = at == 0 || !isAlpha(low[at - 1]);
            std::size_t j = at + word.size();
            at = j;
            if (!starts || (j < low.size() && isAlpha(low[j]))) { continue; }
            while (j < low.size() && (low[j] == ' ' || low[j] == ':' || low[j] == '=' || low[j] == '#')) { ++j; }
            if (j >= low.size()) { continue; }
            if (isDigit(low[j]) || (low[j] == '-' && j + 1 < low.size() && (isDigit(low[j + 1]) || low[j + 1] == '%')) || numericSpecAt(s, j) != 0) {
                return true;
            }
        }
    }
    return false;
}

// "0x" followed by four or more hex digits or by a placeholder.
bool hexCode(std::string_view s) {
    for (std::size_t i = 0; i + 2 < s.size(); ++i) {
        if (s[i] != '0' || (s[i + 1] != 'x' && s[i + 1] != 'X')) { continue; }
        if (s[i + 2] == '%') { return true; }
        std::size_t n = 0;
        while (i + 2 + n < s.size() && isHex(s[i + 2 + n])) { ++n; }
        if (n >= 4) { return true; }
    }
    return false;
}

// A programmer's constant: capitals, digits and underscores, holding ERR or FAIL, or starting E_ ("LIBUSB_ERROR_IO", "E_FAIL"). An environment variable a person is
// told to set (UHD_IMAGES_DIR) is neither.
bool errorConstant(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size()) {
        if (!(s[i] >= 'A' && s[i] <= 'Z')) {
            ++i;
            continue;
        }
        std::size_t j = i;
        bool underscore = false, lowerCase = false;
        while (j < s.size() && (isAlpha(s[j]) || isDigit(s[j]) || s[j] == '_')) {
            if (s[j] == '_') { underscore = true; }
            if (s[j] >= 'a' && s[j] <= 'z') { lowerCase = true; }
            ++j;
        }
        const std::string_view w = s.substr(i, j - i);
        if (underscore && !lowerCase && (w.find("ERR") != std::string_view::npos || w.find("FAIL") != std::string_view::npos || w.substr(0, 2) == "E_")) {
            return true;
        }
        i = j;
    }
    return false;
}

// What a person is told to DO for each class of failure (core/health_events.hpp classifyRadioOpen reads the class off the driver's words).
const char* adviceFor(health::RadioReason why) {
    switch (why) {
        case health::RadioReason::Busy:
            return tr("Another program, or another FoxSDR window, is using the radio. Close it, then pick the radio again.");
        case health::RadioReason::Driver:
            return tr("A driver or a program the radio needs is missing or is not running. Open the Radio setup page to see what to install, then pick the radio again.");
        case health::RadioReason::Bind:
            return tr("The radio is plugged in, but its driver or permission is not set up for FoxSDR. Open the Radio setup page to fix it, then pick the radio again.");
        case health::RadioReason::Absent:
            return tr("FoxSDR cannot find the radio. Plug it in, straight into the computer and not through a hub, then pick it again.");
        case health::RadioReason::Timeout:
            return tr("The radio did not answer in time. Unplug it, wait a few seconds, plug it back in, then pick it again.");
        case health::RadioReason::Vendor:
            return tr("The radio maker's own software reported a problem. Restart the computer, then pick the radio again.");
        case health::RadioReason::Rate:
            return tr("The radio does not accept that sample rate. Choose another sample rate in the Source section.");
        case health::RadioReason::Control:
        case health::RadioReason::Other:
            break;
    }
    return tr("The radio stopped answering properly. Unplug it, plug it back in, then pick it again. If it keeps happening, use Report a problem.");
}

std::string trimmed(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '.')) { s.pop_back(); }
    return s;
}

}  // namespace

std::string bareCodeProblem(std::string_view sentence) {
    const std::string out = outsideBrackets(sentence);
    if (codeAfterCodeWord(out)) { return "a code outside brackets: say what happened and what to do, and put the code in brackets"; }
    if (hexCode(out)) { return "a hexadecimal code outside brackets"; }
    if (errorConstant(out)) { return "a programmer's error constant outside brackets"; }
    // NOTHING BUT A CODE: a number is there (anywhere, brackets and all) and every word outside the brackets only says that something failed.
    bool number = false;
    for (std::size_t i = 0; i < sentence.size(); ++i) {
        if (numericSpecAt(sentence, i) != 0 || isDigit(sentence[i])) {
            number = true;
            break;
        }
    }
    if (!number) { return {}; }
    static const char* const kFiller[] = {"error", "errors", "failed", "failure", "fail", "code", "status", "rc", "errno", "result", "windows", "win32", "hresult", "unknown", "an", "the"};
    const std::vector<std::string> words = wordsOf(out);
    bool onlyFiller = !words.empty();
    for (const std::string& w : words) {
        bool filler = false;
        for (const char* f : kFiller) { filler = filler || w == f; }
        onlyFiller = onlyFiller && filler;
    }
    if (onlyFiller) { return "only a code: no word says what failed"; }
    return {};
}

bool isDeveloperText(std::string_view text) {
    if (text.empty()) { return false; }
    if (!bareCodeProblem(text).empty()) { return true; }
    const std::string low = lower(text);
    // Words only a programmer knows. Each is taken from the sentences the drivers really write (src/usb, src/source).
    static const char* const kJargon[] = {
        "windows error",  "errno",           "libusb",           "usbfs",           "winusb_",           "winusb:",        "ioctl",
        "control transfer", "bulk read",     "bulk write",       "bulk transfer",   "bulk endpoint",     "bulk stream",    "isochronous",
        "endpoint",       "register",        "i2c",              "demodulator",     "firmware load",     "setupapi",       "hresult",
        "alternate setting", "transport",    "descriptor",       "pll",             "()",                "sdrplay_api_",   "uhd error",
        "runtimeerror",   "lookuperror",     "std::"};
    for (const char* j : kJargon) {
        if (low.find(j) != std::string::npos) { return true; }
    }
    return false;
}

namespace {

// THE HPSDR SENTENCES IN THE PERSON'S LANGUAGE (lane HL1; core/hpsdr_words.hpp). The source and the engine write them in English; here the English is matched against
// its own format and the gaps' words are put into the translated format, in order.
bool matchGaps(const std::string& text, const std::string& format, std::vector<std::string>& gaps) {
    std::vector<std::string> pieces(1);
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format[i] == '%' && i + 1 < format.size() && (format[i + 1] == 's' || format[i + 1] == 'd')) {
            pieces.emplace_back();
            ++i;
        } else {
            pieces.back() += format[i];
        }
    }
    gaps.clear();
    if (pieces.size() == 1) { return text == pieces[0]; }
    if (text.rfind(pieces[0], 0) != 0) { return false; }
    std::size_t at = pieces[0].size();
    for (std::size_t p = 1; p < pieces.size(); ++p) {
        const bool last = p + 1 == pieces.size();
        std::size_t next = std::string::npos;
        if (!last) {
            next = text.find(pieces[p], at);
        } else if (text.size() >= at + pieces[p].size() && text.compare(text.size() - pieces[p].size(), pieces[p].size(), pieces[p]) == 0) {
            next = text.size() - pieces[p].size();
        }
        if (next == std::string::npos) { return false; }
        gaps.push_back(text.substr(at, next - at));
        at = next + pieces[p].size();
    }
    return true;
}

std::string fillGaps(const std::string& format, const std::vector<std::string>& gaps) {
    std::string out;
    std::size_t used = 0;
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format[i] == '%' && i + 1 < format.size() && (format[i + 1] == 's' || format[i + 1] == 'd') && used < gaps.size()) {
            out += gaps[used++];
            ++i;
        } else {
            out += format[i];
        }
    }
    return out;
}

// True, and `out` the sentence in the language in force, when `text` is one of the HPSDR sentences.
bool hpsdrSentence(const std::string& text, std::string& out) {
    namespace words = cascade::core::hpsdrwords;
    std::vector<std::string> gaps;
    for (const char* const format : {words::kNoAnswerSearch, words::kNoAnswerAt, words::kInUse, words::kSeveral, words::kNoData, words::kStopped, words::kCancelled, words::kTooShort, words::kNotHl2}) {
        if (matchGaps(text, format, gaps)) {
            out = fillGaps(tr(format), gaps);
            return true;
        }
    }
    return false;
}

// The same for a setting the protocol 1 source refused (lane HF1). Not part of hpsdrSentence: that one also says whether a radio did not open or stopped.
bool hpsdrRefusal(const std::string& text, std::string& out) {
    namespace words = cascade::core::hpsdrwords;
    for (const char* const sentence : {words::kLnaRange, words::kAttenRange, words::kNoGainControl, words::kOnlyLna, words::kOnlyAtten, words::kTunesRedPitaya, words::kTunesHl2,
                                       words::kTunesAtMost, words::kRatesRedPitaya, words::kRatesHpsdr, words::kNotSentLna, words::kNotSentAtten, words::kNotSentRate, words::kNotSentFrequency}) {
        if (text == sentence) {
            out = tr(sentence);
            return true;
        }
    }
    return false;
}

// KNOWN RADIO PROBLEMS (lane RF1). Failures a person met with no word of what to do: a driver's line in English only, or the general "open the Radio setup page"
// for a thing that page does not cover. Each is known by the driver's own words (which stay as they are: logs, reports and the classifier read them) and gets a
// sentence of its own; the driver's words follow whole in "(Details: ...)". `cut`: the text came through the Patch page's 160-byte list line and may end early.
struct Known {
    std::string advice;
    std::string details;
};

bool knownRadioProblem(const std::string& text, bool cut, Known& out) {
    const auto has = [&](const char* part) { return text.find(part) != std::string::npos; };
    out.details = text;
    // THE SDRPLAY SERVICE: the driver's line is followed by a sentence for the state of the service (source/sdrplay_service.cpp), already in the person's language.
    static const char kDidNotAnswer[] = "the SDRplay service did not answer: ";
    static const char kCheck[] = ". Check that the SDRplay API service is running.";
    if (const std::size_t head = text.find(kDidNotAnswer); head != std::string::npos) {
        const std::size_t check = text.find(kCheck, head);
        if (check == std::string::npos) { return false; }
        out.details = text.substr(0, check);
        if (cut) {
            out.advice = tr("The SDRplay service did not answer. Select this radio in the Source section of the receiver to see what is wrong with the service and how to fix it.");
            return true;
        }
        const std::size_t tail = check + sizeof(kCheck) - 1;
        if (tail + 1 >= text.size()) { return false; }   // no state to say (not Windows)
        out.advice = trimmed(text.substr(tail + 1));
        const auto ends = [&](const char* mark) { const std::size_t n = std::strlen(mark); return out.advice.size() >= n && out.advice.compare(out.advice.size() - n, n, mark) == 0; };
        if (!ends(".") && !ends("ã")) { out.advice += '.'; }   // the stand-in sentence strips a final full stop
        return true;
    }
    if (has("SDRplay SelectDevice failed: ")) {
        out.advice = tr("The SDRplay service would not give FoxSDR this RSP. Another program, or another radio in FoxSDR, may be using it; a Mirics MSi2500 stick can be listed both as an SDRplay radio and as a Mirics radio, so use only one of the two. Close the other one, then pick the radio again. If nothing else is using it, restart the SDRplay API service.");
        return true;
    }
    // "bound to WinUSB" is the Windows build's wording (usb/usb_device.hpp kBindHint): Zadig is Windows advice only.
    if (has("no Mirics MSi2500 device found (is it plugged in, and bound to WinUSB?)")) {
        out.advice = tr("FoxSDR found no Mirics radio it can open. Plug it in, then give it the WinUSB driver: run Zadig (from zadig.akeo.ie), tick Options -> List All Devices, select the radio, choose WinUSB and click Replace Driver. If the SDRplay API is installed and lists this stick as an RSP1, pick that radio instead and leave its driver alone.");
        return true;
    }
    if (has("no RX888 found (is it plugged in, and bound to WinUSB?)")) {
        out.advice = tr("FoxSDR found no RX888 it can open. Plug it into a USB 3 port, then give it the WinUSB driver: run Zadig (from zadig.akeo.ie), tick Options -> List All Devices, select the RX888, choose WinUSB and click Replace Driver. It appears twice, first as (04B4:00F3) and then, once FoxSDR has loaded its firmware, as (04B4:00F1), so do this for both.");
        return true;
    }
    if (has("the RX888 took the firmware but did not come back as a radio")) {
        out.advice = tr("The RX888 took its firmware but did not come back. Windows may not have given its second USB identity (04B4:00F1) the WinUSB driver: run Zadig again (from zadig.akeo.ie), tick Options -> List All Devices, select it, choose WinUSB and click Replace Driver, then pick the RX888 again.");
        return true;
    }
    if (has("the RX888 is still in its bootloader after the firmware was sent") || has("the FX3 bootloader refused the firmware")) {
        out.advice = tr("The RX888 did not take its firmware. Unplug it, plug it back in, then pick it again. If it still fails, use Zadig to check that both of its USB identities (04B4:00F3 and 04B4:00F1) have the WinUSB driver.");
        return true;
    }
    // THE SOUND CARD: what Windows said is in the card's sentence (source/soundcard_source.cpp windowsRefusal).
    if (has("the card ") && has("E_ACCESSDENIED 0x80070005")) {
        out.advice = tr("Windows is refusing microphone access, so this sound input cannot be opened. In Windows Settings, open Privacy & security, then Microphone, switch on Microphone access, Let apps access your microphone and Let desktop apps access your microphone, then open the sound card again.");
        return true;
    }
    // Lane KM1 (row 44): "Invalid device" with no Windows code (a card whose host API keeps none, or one that reported 0): the same plain advice, on Windows only.
#ifdef _WIN32
    if (has("the card ") && (has("(Windows code 0x") || has(": Invalid device"))) {
#else
    if (has("the card ") && has("(Windows code 0x")) {
#endif
        out.advice = tr("Windows would not open this sound input. Close other programs that use it, check that Windows lets desktop programs use the microphone (Windows Settings, then Privacy & security, then Microphone), and try again.");
        return true;
    }
    return false;
}

std::string withDetails(const Known& known) { return known.advice + " " + formatText(tr("(Details: %s)"), known.details.c_str()); }

}  // namespace

std::string plainSourceLine(const std::string& line) {
    if (line.empty()) { return line; }
    std::string said;
    if (hpsdrSentence(line, said) || hpsdrRefusal(line, said)) { return said; }
    static const char kDidNotOpen[] = " did not open";
    if (cascade::gui::standInSentence(line)) {
        const std::size_t at = line.find(kDidNotOpen);
        const std::string wanted = line.substr(0, at);
        const std::size_t from = at + sizeof(kDidNotOpen) - 1;
        const std::size_t to = line.size() - std::string(cascade::gui::kStandInTail).size();
        std::string why = from < to ? line.substr(from, to - from) : std::string();
        if (why.rfind(": ", 0) == 0) { why.erase(0, 2); }
        const bool hpsdr = hpsdrSentence(why, said);
        if (hpsdr || wanted == cascade::core::hpsdrwords::kTheRadio) {
            const std::string who = wanted == cascade::core::hpsdrwords::kTheRadio ? std::string(tr(cascade::core::hpsdrwords::kTheRadio)) : wanted;
            return formatText(tr("%s did not open: %s. The receiver is running on the signal generator."), who.c_str(), (hpsdr ? said : why).c_str());
        }
        Known known;
        if (knownRadioProblem(why, false, known)) {
            return formatText(tr("%s did not open: %s. The receiver is running on the signal generator."), wanted.c_str(), withDetails(known).c_str());
        }
        if (!isDeveloperText(why)) { return line; }
        const std::string advice = adviceFor(health::classifyRadioOpen("", why));
        // The tail is source_fallback.hpp's own, kept whole: the status bar knows a stand-in by it.
        return wanted + kDidNotOpen + ". " + advice + " " + formatText(tr("(Details: %s)"), why.c_str()) + cascade::gui::kStandInTail;
    }
    Known known;
    if (knownRadioProblem(line, false, known)) { return withDetails(known); }
    if (!isDeveloperText(line)) { return line; }
    return std::string(adviceFor(health::classifyRadioOpen("", line))) + " " + formatText(tr("(Details: %s)"), line.c_str());
}

std::string plainPatchNote(const std::string& note) {
    // The list line holds 159 bytes (FoxListItem::detail); one that full, or a character short of it, was cut.
    Known known;
    return knownRadioProblem(note, note.size() >= 156, known) ? withDetails(known) : note;
}

bool isHpsdrSentence(const std::string& text) {
    std::string said;
    return hpsdrSentence(text, said);
}

bool isHpsdrStandIn(const std::string& line) {
    if (!cascade::gui::standInSentence(line)) { return false; }
    static const std::string kDid = " did not open: ";
    const std::size_t at = line.find(kDid);
    if (at == std::string::npos) { return false; }
    const std::size_t from = at + kDid.size(), to = line.size() - std::string(cascade::gui::kStandInTail).size();
    return line.substr(0, at) == cascade::core::hpsdrwords::kTheRadio || (from < to && isHpsdrSentence(line.substr(from, to - from)));
}

bool hpsdrNoAnswerAtHost(const std::string& english, std::string& host) {
    std::vector<std::string> gaps;
    if (!matchGaps(english, cascade::core::hpsdrwords::kNoAnswerAt, gaps) || gaps.size() != 1) { return false; }
    host = gaps[0];
    return true;
}

std::string plainStoppedText(const std::string& reason) {
    std::string said;
    if (hpsdrSentence(reason, said)) { return said; }
    if (!isDeveloperText(reason)) { return reason; }
    const std::string kept = trimmed(reason);
    return std::string(adviceFor(health::classifyRadioOpen("", kept))) + " " + formatText(tr("(Details: %s)"), kept.c_str());
}

}  // namespace cascade::core::plainerr
