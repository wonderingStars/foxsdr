// FI10: PLAIN-LANGUAGE ERRORS. No user-facing string may be a bare code, and a driver's developer words never reach the screen without a plain sentence in front.
//
// Three parts:
//   1. the gate's rule (core/plain_error.hpp bareCodeProblem) on example sentences;
//   2. the display rewrite on the real driver sentences;
//   3. THE BUILD GATE: every translation key (tr, trId, FOX_TR_NOOP, @tr) and every English literal handed straight to an error setter in src/ must pass the
//      rule. A new bare code fails here, with the file and the string.
//
//   test_plain_errors [repo-root]
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "core/hpsdr_words.hpp"
#include "core/plain_error.hpp"
#include "core/i18n.hpp"
#include "core/source_fallback.hpp"
#include "plain_error_scan.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
namespace pe = cascade::core::plainerr;

namespace {

void expectBare(const char* s) {
    ++g_checksRun;
    if (pe::bareCodeProblem(s).empty()) {
        ++g_checksFailed;
        std::printf("FAIL the rule passed a bare code: \"%s\"\n", s);
    }
}

void expectFine(const char* s) {
    ++g_checksRun;
    const std::string why = pe::bareCodeProblem(s);
    if (!why.empty()) {
        ++g_checksFailed;
        std::printf("FAIL the rule refused a plain sentence: \"%s\" (%s)\n", s, why.c_str());
    }
}

void testRule() {
    // bare codes
    expectBare("error 31");
    expectBare("Error %d");
    expectBare("error code %lu");
    expectBare("failed (%d)");
    expectBare("Failed: error -9");
    expectBare("The radio could not be opened, error 31.");
    expectBare("the call returned status %d");
    expectBare("LIBUSB_ERROR_IO");
    expectBare("Opening failed with E_FAIL.");
    expectBare("0x80070005");
    expectBare("The installer stopped: HRESULT 0x%08X");
    expectBare("errno 13");
    // a code in brackets after words that say what happened is allowed
    expectFine("Windows would not run the restart (error %lu).");
    expectFine("The new window could not be started (Windows error %lu). You are back in the Legacy window.");
    expectFine("the map server answered with an error (HTTP %d)");
    expectFine("The radio could not be opened. Unplug it and plug it back in. (Windows error 31)");
    // numbers that are not codes
    expectFine("%d installed, %d failed");
    expectFine("%d items timed, %d failed.");
    expectFine("0 to 60. A shorter transmission is not kept.");
    expectFine("%d min %d s left");
    expectFine("FAIL");
    expectFine("Failed");
    expectFine("failed: %s");
    expectFine("Set UHD_IMAGES_DIR to an images directory.");
    expectFine("Drop frames with CRC errors");
    expectFine("It is a USB ID 04B4:00F3 device.");
    expectFine("");
    expectFine("%d");
}

void testDeveloperText() {
    CHECK(pe::isDeveloperText("a control transfer failed (Windows error 31)"));
    CHECK(pe::isDeveloperText("the demodulator's I2C repeater would not switch on"));
    CHECK(pe::isDeveloperText("the radio did not answer its first register write"));
    CHECK(pe::isDeveloperText("the radio's bulk endpoint would not start: queueing a bulk read failed (Windows error 1117)"));
    CHECK(pe::isDeveloperText("WinUsb_ResetPipe failed (Windows error 5)"));
    CHECK(pe::isDeveloperText("error 31"));
    CHECK(!pe::isDeveloperText("Another program is using the radio. Close it, then pick the radio again."));
    CHECK(!pe::isDeveloperText("no scanned device matches those arguments; rescan and try again"));
    CHECK(!pe::isDeveloperText("SDRplay radios need the SDRplay API from sdrplay.com, version 3.x - install it and restart FoxSDR."));
    CHECK(!pe::isDeveloperText(""));
}

// What the line a window shows must hold: the radio, a thing to do, the driver's words whole and in brackets, the stand-in tail.
void testDisplayOpenFailure() {
    const std::string raw = cascade::gui::radioNotOpenedSentence("RTL-SDR Blog V4", "a control transfer failed (Windows error 31)");
    const std::string shown = pe::plainSourceLine(raw);
    std::printf("      shown: %s\n", shown.c_str());
    CHECK(shown.rfind("RTL-SDR Blog V4 did not open", 0) == 0);
    CHECK(shown.find("(Details: a control transfer failed (Windows error 31))") != std::string::npos);
    CHECK(shown.find("plug it back in") != std::string::npos);
    CHECK(cascade::gui::standInSentence(shown));  // the status bar still knows the generator stands in
    CHECK(pe::bareCodeProblem(shown).empty());

    // each class of failure gets its own thing to do
    const auto advice = [](const char* why) { return pe::plainSourceLine(cascade::gui::radioNotOpenedSentence("R", why)); };
    CHECK(advice("opening the radio failed (Windows error 32)").find("Another program") != std::string::npos);   // busy
    CHECK(advice("opening the radio failed (Windows error 5)").find("Radio setup page") != std::string::npos);   // bind
    CHECK(advice("a bulk read failed (Windows error 1167)").find("Plug it in") != std::string::npos ||
          advice("a bulk read failed (Windows error 1167)").find("plug it back in") != std::string::npos);
    CHECK(advice("a control transfer did not answer within its timeout").find("did not answer in time") != std::string::npos);
    CHECK(advice("the radio refused that sample rate: a control transfer failed (Windows error 31)").find("sample rate") != std::string::npos);

    // a sentence already written for a person is left exactly as it is
    const std::string plain = cascade::gui::radioNotOpenedSentence(
        "SDRplay RSPdx", "SDRplay radios need the SDRplay API from sdrplay.com, version 3.x - install it and restart FoxSDR.");
    CHECK(pe::plainSourceLine(plain) == plain);
    CHECK(pe::plainSourceLine("").empty());
}

void testDisplayRefusedControlAndStopped() {
    const std::string refused = "the tuner refused that gain: a control transfer failed (Windows error 31)";
    const std::string shown = pe::plainSourceLine(refused);
    std::printf("      shown: %s\n", shown.c_str());
    CHECK(shown.find("(Details: " + refused + ")") != std::string::npos);
    CHECK(shown.rfind("(Details", 0) != 0);  // a sentence comes first
    CHECK(pe::bareCodeProblem(shown).empty());
    CHECK(pe::plainSourceLine("no scanned device matches those arguments; rescan and try again") ==
          "no scanned device matches those arguments; rescan and try again");

    const std::string stop = pe::plainStoppedText("A bulk read failed (Windows error 31)");
    std::printf("      shown: %s\n", stop.c_str());
    CHECK(stop.find("(Details: A bulk read failed (Windows error 31))") != std::string::npos);
    CHECK(pe::bareCodeProblem(stop).empty());
    CHECK(pe::plainStoppedText("The radio was unplugged.") == "The radio was unplugged.");
}

fs::path findRoot() {
    fs::path p = fs::current_path();
    for (int i = 0; i < 8; ++i) {
        if (fs::exists(p / "src") && fs::exists(p / "resources" / "bandplans")) { return p; }
        if (!p.has_parent_path() || p.parent_path() == p) { break; }
        p = p.parent_path();
    }
    return {};
}

void testSourceTree(const fs::path& root) {
    std::size_t strings = 0;
    std::vector<std::string> bad;
    for (const auto& e : fs::recursive_directory_iterator(root / "src")) {
        if (!e.is_regular_file()) { continue; }
        const std::string ext = e.path().extension().string();
        const bool cpp = ext == ".cpp" || ext == ".hpp" || ext == ".h";
        const bool slint = ext == ".slint";
        if (!cpp && !slint) { continue; }
        if (slint && e.path().generic_string().find("/specimens/") != std::string::npos) { continue; }
        if (e.path().generic_string().find("/slint/tests/") != std::string::npos) { continue; }   // a test's stand-in strings reach nobody
        std::ifstream in(e.path(), std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        for (const plainerrscan::Found& f : plainerrscan::userStrings(text, slint)) {
            ++strings;
            const std::string why = pe::bareCodeProblem(f.text);
            if (!why.empty()) { bad.push_back(fs::relative(e.path(), root).generic_string() + " (" + f.how + "): \"" + f.text + "\" - " + why); }
        }
    }
    std::printf("      %zu user-facing strings scanned, %zu bare\n", strings, bad.size());
    // A scan that found next to nothing checked nothing: the tree holds several thousand keys.
    CHECK(strings > 3000);
    for (const std::string& b : bad) { std::printf("FAIL bare code: %s\n", b.c_str()); }
    if (!bad.empty()) {
        std::printf("      Say what happened and what to do. A code may follow in brackets: \"... could not start (error %%d).\"\n");
    }
    CHECK(bad.empty());
}

// BOTH WINDOWS SHOW THE PLAIN SENTENCE: every place that draws the receiver's error line or the stopped reason goes through the rewrite. The windows' logic tests
// link no engine, so the call sites are held here, as text.
void testBothWindowsUseIt(const fs::path& root) {
    const auto holds = [&](const char* file, const char* needle) {
        std::ifstream in(root / file, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        ++g_checksRun;
        if (text.find(needle) == std::string::npos) {
            ++g_checksFailed;
            std::printf("FAIL %s no longer holds: %s\n", file, needle);
        }
    };
    holds("src/slint/signal_publish.cpp", "opts_.plain_line = &cascade::core::plainerr::plainSourceLine;");
    holds("src/slint/signal_publish.cpp", "opts_.plain_stopped = &cascade::core::plainerr::plainStoppedText;");
    holds("src/slint/main.cpp", "standInSentence = cascade::core::plainerr::plainSourceLine(line);");
    holds("src/slint/main.cpp", "srcError = cascade::core::plainerr::plainSourceLine(srcError);");
    holds("src/gui/app_window.cpp", "plainSourceLine(statusLines_.sourceError)");
    holds("src/gui/app_window.cpp", "plainStoppedText(faultMessage)");
    holds("src/gui/app_window_deck.cpp", "plainSourceLine(statusLines_.sourceError)");
}

// The scanner itself: it must see each of the forms it claims to read.
void testScanner() {
    const std::string cpp =
        "// tr(\"error 1\")\n"
        "auto a = tr(\"alpha\" \" one\");\n"
        "setError(\"beta two\");\n"
        "lastError_ = \"gamma three\";\n"
        "error = std::string(\"delta four\");\n"
        "return refuse(FOXAPI_FAILED, \"epsilon five\");\n"
        "const char* s = \"not an error string\";\n";
    const auto found = plainerrscan::userStrings(cpp, false);
    std::vector<std::string> texts;
    for (const auto& f : found) { texts.push_back(f.text); }
    const std::vector<std::string> want = {"alpha one", "beta two", "gamma three", "delta four", "epsilon five"};
    CHECK(texts == want);
    const auto sl = plainerrscan::userStrings("Text { text: @tr(\"zeta six\"); }", true);
    CHECK(sl.size() == 1 && sl[0].text == "zeta six");
}

// (lane HL1) THE HPSDR SENTENCES: written in English by the source and the engine, said in the person's language by both windows, the radio's name, address and
// numbers kept; nothing of theirs is a developer's text, and the German stand-in line holds no English sentence.
void testHpsdrSentences() {
    namespace words = cascade::core::hpsdrwords;
    const std::string inUse = "Hermes Lite 2 at 192.168.1.20 is being used by another program on this network (Thetis or SparkSDR, for example). Close that program, then press the key again";
    const std::string line = cascade::gui::radioNotOpenedSentence(words::kTheRadio, words::kNoAnswerSearch);
    CHECK(pe::isHpsdrSentence(inUse) && pe::isHpsdrSentence(words::kNoAnswerSearch));
    CHECK(pe::isHpsdrStandIn(line) && pe::isHpsdrStandIn(cascade::gui::radioNotOpenedSentence("Hermes Lite 2 (at 192.168.1.20)", inUse)));
    CHECK(!pe::isHpsdrStandIn(cascade::gui::radioNotOpenedSentence("RTL-SDR", "something unforeseen")));
    CHECK(!pe::isHpsdrSentence("the radio stopped answering"));
    {   // (lane HF1) the one sentence that carries a typed address gives it back, and no other sentence does
        char buf[512];
        std::snprintf(buf, sizeof(buf), words::kNoAnswerAt, "198.51.100.20");
        std::string host;
        CHECK(pe::hpsdrNoAnswerAtHost(buf, host) && host == "198.51.100.20");
        CHECK(!pe::hpsdrNoAnswerAtHost(words::kNoAnswerSearch, host));
        CHECK(!pe::hpsdrNoAnswerAtHost(inUse, host));
        CHECK(!pe::hpsdrNoAnswerAtHost("", host));
    }
    CHECK(pe::plainSourceLine(inUse) == inUse && pe::plainStoppedText(inUse) == inUse);   // English: unchanged
    CHECK(pe::plainSourceLine(line) == line);
    cascade::i18n::setLanguage("de");
    const std::string de = pe::plainSourceLine(inUse);
    std::printf("      %s\n", de.c_str());
    CHECK(de != inUse && de.find("Hermes Lite 2") != std::string::npos && de.find("192.168.1.20") != std::string::npos && de.find("Thetis") != std::string::npos);
    CHECK(de.find("%s") == std::string::npos && de.find("another program") == std::string::npos);
    const std::string deLine = pe::plainSourceLine(line);
    std::printf("      %s\n", deLine.c_str());
    CHECK(deLine.find("did not open") == std::string::npos && deLine.find("signal generator") == std::string::npos && deLine.find("HPSDR") != std::string::npos);
    const std::string stopped = "Hermes Lite 2 at 127.0.0.1 stopped sending: no signal data for 2 seconds. Check that it is still switched on and on the network, and that no other program took it over, then choose the radio again";
    const std::string deStopped = pe::plainStoppedText(stopped);
    CHECK(deStopped != stopped && deStopped.find(" 2 ") != std::string::npos && deStopped.find("127.0.0.1") != std::string::npos);
    // (lane HF1) A REFUSED SETTING IS SAID IN THE PERSON'S LANGUAGE TOO: every sentence the protocol 1 source writes under the Source section for a gain, a frequency, a rate or a command that could not be sent.
    const char* const refusals[] = {"the LNA gain takes whole decibels, -12 to +48", "the attenuator takes whole decibels, 0 to 31", "this radio has no gain control",
                                    "this radio has one gain, \"LNA gain\"", "this radio has one gain, \"Attenuator\"", "the Red Pitaya receiver tunes 0 to 61.44 MHz",
                                    "the Hermes-Lite 2 receiver tunes 0 to 38.4 MHz", "the frequency field is 32 bits: 4.29 GHz at most", "this radio takes 48000, 96000 or 192000 samples per second",
                                    "an HPSDR radio takes 48000, 96000, 192000 or 384000 samples per second", "could not send the new LNA gain to the radio",
                                    "could not send the new attenuation to the radio", "could not send the new rate to the radio", "could not send the new frequency to the radio"};
    for (const char* const refusal : refusals) {
        const std::string said = pe::plainSourceLine(refusal);
        if (said == refusal) { std::printf("      not translated: %s\n", refusal); }
        CHECK(said != refusal);
    }
    CHECK(pe::plainSourceLine("the LNA gain takes whole decibels, -12 to +48").find("+48") != std::string::npos);
    cascade::i18n::setLanguage("en");
    for (const char* const refusal : refusals) { CHECK(pe::plainSourceLine(refusal) == refusal); }
}

}  // namespace

int main(int argc, char** argv) {
    testRule();
    testHpsdrSentences();
    testDeveloperText();
    testDisplayOpenFailure();
    testDisplayRefusedControlAndStopped();
    testScanner();
    const fs::path root = argc > 1 ? fs::path(argv[1]) : findRoot();
    CHECK(!root.empty() && fs::exists(root / "src"));
    if (!root.empty() && fs::exists(root / "src")) {
        testSourceTree(root);
        testBothWindowsUseIt(root);
    }
    return testSummary("test_plain_errors");
}
