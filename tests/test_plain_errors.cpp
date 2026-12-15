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
#include "core/mic_words.hpp"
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
    expectFine("The new window could not be started (Windows error %lu). You are back in the Classic window.");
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
    // (lane RF1) the Patch page's radio line too, in both windows.
    holds("src/slint/patch_publish.cpp", "setPlainNote(&cascade::core::plainerr::plainPatchNote)");
    holds("src/slint/patch_logic.cpp", "c.plain_note(it.detail)");
    holds("src/gui/app_window.cpp", "r.note = cascade::core::plainerr::plainPatchNote(it.detail);");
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


// (lane RF1) KNOWN RADIO PROBLEMS: five failures where the person was told nothing they could act on - a developer's line, the general "open the Radio setup page"
// (which does not cover them), or English only. Each gets its own sentence saying what to do, in the person's language, the driver's words kept whole in "(Details: ...)".
void testKnownRadioProblems() {
    struct Case {
        const char* radio;
        std::string why;                    // the driver's words, as lastError() holds them
        std::vector<std::string> says;      // what the English sentence must say
    };
    const std::vector<Case> cases = {
        {"Mirics MSi2500", "no Mirics MSi2500 device found (is it plugged in, and bound to WinUSB?)",
         {"Plug it in", "zadig.akeo.ie", "Options -> List All Devices", "WinUSB", "Replace Driver", "SDRplay"}},
        {"RX888", "no RX888 found (is it plugged in, and bound to WinUSB?)",
         {"USB 3", "zadig.akeo.ie", "Options -> List All Devices", "Replace Driver", "04B4:00F3", "04B4:00F1"}},
        {"RX888", "the RX888 took the firmware but did not come back as a radio within five seconds; it re-enumerates under a second USB identity (04B4:00F1) which also has to be bound to WinUSB with Zadig",
         {"run Zadig again", "zadig.akeo.ie", "WinUSB"}},
        {"RX888", "the RX888 is still in its bootloader after the firmware was sent; unplug it, plug it back in and try again",
         {"did not take its firmware", "Unplug it, plug it back in"}},
        {"RX888", "the FX3 bootloader refused the firmware at address 0x40000000 (a control transfer failed (Windows error 31)); an RX888 has two USB identities and Zadig has to have bound WinUSB to the bootloader (04B4:00F3) as well as to the radio (04B4:00F1)",
         {"Unplug it, plug it back in", "Zadig", "WinUSB"}},
        {"SDRplay RSP1", "SDRplay SelectDevice failed: sdrplay_api_Fail (1)",
         {"would not give FoxSDR this RSP", "Another program, or another radio in FoxSDR", "Mirics", "restart the SDRplay API"}},
        {"Microphone (USB Audio CODEC)", "\"Microphone (USB Audio CODEC)\": the card refused to open (Windows: access denied, E_ACCESSDENIED 0x80070005): Invalid device",
         {"Windows is refusing microphone access", "Privacy & security", "Microphone access", "Let apps access your microphone", "Let desktop apps access your microphone"}},
        {"Line (USB Audio CODEC)", "\"Line (USB Audio CODEC)\": the card would not start (Windows code 0x80004005): Unanticipated host error",
         {"Windows would not open this sound input", "other programs", "desktop programs", "Privacy & security"}},
#ifdef _WIN32
        // lane KM1 (row 44): "Invalid device" with no Windows code behind it still gets the plain advice
        {"Line (USB Audio CODEC)", "\"Line (USB Audio CODEC)\": the card refused to open: Invalid device",
         {"Windows would not open this sound input", "other programs", "desktop programs", "Privacy & security"}},
#endif
    };
    for (const Case& c : cases) {
        const std::string pick = pe::plainSourceLine(c.why);                                                          // a refused pick: the driver's words alone
        const std::string standIn = pe::plainSourceLine(cascade::gui::radioNotOpenedSentence(c.radio, c.why));        // the saved radio at start
        const std::string patch = pe::plainPatchNote(c.why);                                                          // the Patch page's radio
        std::printf("      %s\n", standIn.c_str());
        for (const std::string& want : c.says) {
            ++g_checksRun;
            if (pick.find(want) == std::string::npos || standIn.find(want) == std::string::npos || patch.find(want) == std::string::npos) {
                ++g_checksFailed;
                std::printf("FAIL %s: does not say \"%s\"\n", c.why.c_str(), want.c_str());
            }
        }
        CHECK(pick.find("(Details: " + c.why + ")") != std::string::npos && patch == pick);
        CHECK(standIn.find("(Details: ") != std::string::npos && standIn.find(c.radio) == 0);
        const std::string tailOfIt = cascade::gui::kStandInTail;
        CHECK(standIn.size() > tailOfIt.size() && standIn.compare(standIn.size() - tailOfIt.size(), tailOfIt.size(), tailOfIt) == 0);
        CHECK(pe::bareCodeProblem(pick.substr(0, pick.find("(Details: "))).empty());
        // IN GERMAN: the advice and the stand-in line are German; the driver's words stay as they were written.
        cascade::i18n::setLanguage("de");
        const std::string dePick = pe::plainSourceLine(c.why);
        const std::string deStandIn = pe::plainSourceLine(cascade::gui::radioNotOpenedSentence(c.radio, c.why));
        cascade::i18n::setLanguage("en");
        CHECK(dePick != pick && dePick.find(c.why) != std::string::npos && dePick.find("%s") == std::string::npos);
        CHECK(dePick.substr(0, dePick.find('(')) != pick.substr(0, pick.find('(')));
        CHECK(deStandIn.find("did not open") == std::string::npos && deStandIn.find("signal generator") == std::string::npos && deStandIn.find("%s") == std::string::npos);
    }

    // THE SDRPLAY SERVICE already has a sentence for each state of the service (source/sdrplay_service.cpp), written after the driver's line - and it was shown only
    // inside the brackets, behind the general "open the Radio setup page". It comes first now, and it is what the person reads.
    const std::string head = "the SDRplay service did not answer: sdrplay_api_ServiceNotResponding (14)";
    const std::string tail = "The SDRplay API Service is stopped - press RESTART SDRPLAY SERVICE to start it.";
    const std::string service = head + ". Check that the SDRplay API service is running. " + tail;
    CHECK(pe::plainSourceLine(service) == tail + " (Details: " + head + ")");
    CHECK(pe::plainSourceLine(cascade::gui::radioNotOpenedSentence("SDRplay RSP1A", service)) ==
          "SDRplay RSP1A did not open: " + tail + " (Details: " + head + "). The receiver is running on the signal generator.");
    // The Patch page's line is 160 bytes (FoxListItem::detail) and this one is longer, so there it always arrives cut: a cut sentence is not passed off as the advice.
    CHECK(service.size() > 159);
    const std::string cut = service.substr(0, 159);
    const std::string cutSaid = pe::plainPatchNote(cut);
    CHECK(cutSaid.find("Source section") != std::string::npos && cutSaid.find("(Details: " + head + ")") != std::string::npos && cutSaid.find("The SDRplay API Service is st") == std::string::npos);

    // NOT KNOWN, NOT CHANGED: another system's Mirics line (no Zadig there), and any other note of a patch radio.
    const std::string linux_ = "no Mirics MSi2500 device found (is it plugged in, and reachable through usbfs (see installer/linux/README.md)?)";
    CHECK(pe::plainSourceLine(linux_).find("zadig") == std::string::npos && pe::plainPatchNote(linux_) == linux_);
    const std::string note = "the device would not take that rate; it is running at 2.0 MS/s";
    CHECK(pe::plainPatchNote(note) == note && pe::plainPatchNote("") == "");
}

// (lane RF1) THE TRANSMIT MICROPHONE: "no microphone could be opened" said nothing to do. On Windows it names the privacy switch, which refuses every desktop program;
// both of the engine's places use the one sentence.
void testNoMicrophoneSaysWhatToCheck(const fs::path& root) {
    const std::string said = cascade::core::kNoMicrophone;
#ifdef _WIN32
    CHECK(said.find("Check that one is connected") != std::string::npos && said.find("desktop programs") != std::string::npos && said.find("Privacy & security") != std::string::npos);
#endif
    CHECK(said.rfind("no microphone could be opened", 0) == 0 && pe::bareCodeProblem(said).empty());
    std::ifstream in(root / "src/engine/engine.cpp", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::size_t uses = 0;
    for (std::size_t at = text.find("transmitError_ = cascade::core::kNoMicrophone;"); at != std::string::npos; at = text.find("transmitError_ = cascade::core::kNoMicrophone;", at + 1)) { ++uses; }
    CHECK(uses == 2);
}

}  // namespace

int main(int argc, char** argv) {
    testRule();
    testHpsdrSentences();
    testKnownRadioProblems();
    testDeveloperText();
    testDisplayOpenFailure();
    testDisplayRefusedControlAndStopped();
    testScanner();
    const fs::path root = argc > 1 ? fs::path(argv[1]) : findRoot();
    CHECK(!root.empty() && fs::exists(root / "src"));
    if (!root.empty() && fs::exists(root / "src")) {
        testSourceTree(root);
        testBothWindowsUseIt(root);
        testNoMicrophoneSaysWhatToCheck(root);
    }
    return testSummary("test_plain_errors");
}
