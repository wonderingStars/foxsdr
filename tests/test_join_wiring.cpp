// test_join_wiring.cpp - THE JOIN OF THE FIRST-RUN LANES IS WIRED, NOT STOOD IN FOR (0.99.121, lane INT3).
//
// Lanes SV1, SW1 and LG1 each left a stand-in where another lane's real piece belongs: SV1's "Tell FoxSDR where you are" key left the Simple view for the Tools bank (until SW1's place entry
// existed), SW1's setup could not write SV1's saved choice (`saveViewChoice` was empty until the merge), LG1's Classic window assumed setup was always done. The pieces are joined in
// src/slint/main.cpp and src/main.cpp, which no test can run (a product start would call foxsdr.com and broadcast on the network), so this test reads the two files as text and holds the
// wiring that the join made. The behaviour behind each piece has its own tests (test_setup_host, test_slint_host_simple_view, test_classic_first_start).
//
//   W1  the place card's key opens the setup's place entry (openPlaceEntry), and the Tools-bank stand-in is only the answer when no window could be made
//   W2  the setup writes SV1's saved choice through the one writer (withSimpleChoice, or the running Simple view when there is one), never an empty hook
//   W3  the Classic window's hand-over uses the real answers and ends the process on HandedOver, before the engine or the window exist
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "test_check.hpp"

namespace fs = std::filesystem;

namespace {

fs::path g_root = CASCADE_SOURCE_DIR;   // the first argument names another tree to read (how the red proof runs this test against the files as they were before the change)

std::string readText(const char* rel) {
    std::ifstream in(g_root / rel, std::ios::binary);
    std::string t((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string out;
    out.reserve(t.size());
    for (const char c : t) { if (c != '\r') { out += c; } }
    return out;
}

// The text of the statement that starts at `needle` and ends at the next line that begins with 4 spaces and a non-space (the next statement at the same depth), or the end.
std::string statementAt(const std::string& text, const std::string& needle) {
    const std::size_t at = text.find(needle);
    if (at == std::string::npos) { return std::string(); }
    std::size_t end = at + needle.size();
    for (;;) {
        const std::size_t nl = text.find('\n', end);
        if (nl == std::string::npos) { return text.substr(at); }
        if (nl + 5 < text.size() && text.compare(nl + 1, 4, "    ") == 0 && text[nl + 5] != ' ' && text[nl + 5] != '}') { return text.substr(at, nl - at); }
        end = nl + 1;
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) { g_root = argv[1]; }
    const std::string slint = readText("src/slint/main.cpp");
    CHECK(slint.size() > 1000);

    // W1
    {
        const std::string place = statementAt(slint, "simpleHooks.placeOpen =");
        CHECK(!place.empty());
        CHECK(place.find("openPlaceEntry(") != std::string::npos);                 // the setup's own place entry
        CHECK(place.find("setupInputs()") != std::string::npos);                   // with the setup's inputs, as the menu's rerun builds them
        CHECK(slint.find("until lane SM1's country and town entry is joined") == std::string::npos);   // the stand-in's reason is gone
    }

    // W2
    {
        CHECK(slint.find("ri.saveViewChoice = {};") == std::string::npos);        // no empty hook
        const std::string sv = statementAt(slint, "ri.saveViewChoice =");
        CHECK(!sv.empty());
        CHECK(sv.find("foxsdr::setupwin::saveSetupViewChoice(duties, look, simpleChoiceLive)") != std::string::npos);   // the one writer (setup_win_run.hpp), handed the running view's switch
        const std::string header = readText("src/slint/setup_win_run.hpp");
        const std::size_t fn = header.find("bool saveSetupViewChoice(");
        const std::size_t fnEnd = fn == std::string::npos ? std::string::npos : header.find("\n}\n", fn);
        CHECK(fn != std::string::npos && fnEnd != std::string::npos);
        const std::string writer = fnEnd == std::string::npos ? std::string() : header.substr(fn, fnEnd - fn);
        const std::size_t live = writer.find("if (live) {");
        const std::size_t told = writer.find("live(simple);");
        const std::size_t written = writer.find("foxsdr::simpleview::withSimpleChoice(half.view3d, simple)");
        CHECK(live != std::string::npos && told != std::string::npos && live < told && told < written);   // once the window exists: the running Simple view (its face and its saved entry together)
        CHECK(written != std::string::npos);                                       // before it exists: the same writer the Simple view uses,
        CHECK(written != std::string::npos && writer.find("half.view3d = text;", written) != std::string::npos);   // and what it wrote is kept
        CHECK(written != std::string::npos && writer.find("return duties.saveInterfaceHalf(half);", written) != std::string::npos);   // and saved
        CHECK(slint.find("simpleChoiceLive =") != std::string::npos);
    }

    // W3
    {
        const std::string mainText = readText("src/main.cpp");
        const std::size_t ask = mainText.find("handOverToSetupIfNeeded(boot.frames >= 0");
        CHECK(ask != std::string::npos);
        CHECK(mainText.find("standInSetupHooks") == std::string::npos);
        CHECK(mainText.find("classicSetupHooks(") != std::string::npos);
        const std::size_t handed = mainText.find("HandOver::SetupHandedOver", ask);
        CHECK(handed != std::string::npos);
        const std::size_t ret = mainText.find("return 0;", handed);
        const std::size_t restore = mainText.find("service.restore()");
        CHECK(ret != std::string::npos && restore != std::string::npos && ret < restore);
    }
    // W5 the setup's end applies the chosen sound output through the engine's own command, and only an output the tune was heard on
    {
        const std::string run = readText("src/slint/setup_win_run.cpp");
        const std::size_t at = run.find("bool applyToEngine(");
        CHECK(at != std::string::npos);
        const std::size_t end = run.find("\n}\n", at);
        CHECK(end != std::string::npos);
        const std::string apply = at != std::string::npos && end != std::string::npos ? run.substr(at, end - at) : std::string();
        CHECK(apply.find("selectOutputByName(") != std::string::npos);
        CHECK(apply.find("soundHeard") != std::string::npos);
    }
    // W6 ONE WRITER OF THE CHOSEN LOOK: the setup's setLook is a call into windowmode::setMode and holds no rule of its own
    {
        const std::string look = readText("src/core/setup_look.cpp");
        const std::size_t at = look.find("LookResult setLook(");
        CHECK(at != std::string::npos);
        const std::size_t end = look.find("\n}\n", at);
        const std::string body = at != std::string::npos && end != std::string::npos ? look.substr(at, end - at) : std::string();
        CHECK(body.find("wm::setMode(") != std::string::npos);
        CHECK(body.find("saveViewChoice(look)") == std::string::npos);        // the old per-look write of store 2 is gone
        CHECK(body.find("handover::writeChoice(p.configPath, r.classic") == std::string::npos);
    }
    // W7 NUMBERS INSIDE THE TEXT (hand change f) and the button named rightly (hand change g): the old fragment keys are gone from the source, the whole-sentence keys are in
    {
        const std::string l3 = readText("src/slint/lanes3_publish.cpp") + readText("src/slint/lanes3_logic.cpp");
        CHECK(l3.find("tr(\"minutes\")") == std::string::npos);
        CHECK(l3.find("tr(\"Save the last\")") == std::string::npos);
        CHECK(l3.find("Save the last %d minutes") != std::string::npos && l3.find("%s minutes") != std::string::npos);
        const std::string mj = readText("src/slint/mapj_logic.cpp");
        for (const char* old : {"tr(\"radio\")", "tr(\"radios\")", "tr(\"object\")", "tr(\"objects\")", "std::string(\"radio\")", "std::string(\"object\")"}) { CHECK(mj.find(old) == std::string::npos); }
        CHECK(mj.find("%d radios") != std::string::npos && mj.find("%d objects") != std::string::npos);
        const std::string sh = readText("src/core/setup_host.cpp");
        CHECK(sh.find("tr(\"plugins work with your setup\")") == std::string::npos);
        CHECK(sh.find("%d plugins work with your setup") != std::string::npos && sh.find("%d plugin works with your setup") != std::string::npos);
        const std::string rc = readText("src/core/setup_radio_check.cpp");
        CHECK(rc.find("Look again, or carry on.") == std::string::npos);                     // there is no "Look again" button
        CHECK(rc.find("FoxSDR could not finish listening yet. Check again, or carry on.") != std::string::npos);
        CHECK(rc.find("case Button::CheckAgain: return tr(\"Check again\")") != std::string::npos && rc.find("case Button::CarryOn: return tr(\"Carry on anyway\")") != std::string::npos);
    }
    // W8 TEXTS THAT NAMED A WINDOWS LABEL ONLY SOME WINDOWS SHOW (hand change h, main session 14 Dec 2026)
    {
        const std::string dw = readText("src/core/drop_warning.hpp");
        CHECK(dw.find("Battery saver (called Energy saver on newer Windows 11) is on. Plug in the power or turn it off.") != std::string::npos);
        CHECK(dw.find("tr(\"Battery saver is on.") == std::string::npos);
        const std::string rc = readText("src/core/setup_radio_check.cpp");
        CHECK(rc.find("choose Uninstall device instead, leave the box that offers to delete or remove the driver unticked, then unplug the radio and plug it back in.") != std::string::npos);
        CHECK(rc.find("Delete the driver software for this device") == std::string::npos);
    }
    // W4 the setup-fit test names no path of one person's machine (the engine's origin is public); the live plugin index comes from an environment variable and its absence is a stated skip
    {
        const std::string fit = readText("tests/test_setup_fit.cpp");
        CHECK(fit.size() > 1000);
        CHECK(fit.find("C:/Users/steve") == std::string::npos);
        CHECK(fit.find("FOXSDR_LIVE_PLUGIN_INDEX") != std::string::npos);
        CHECK(fit.find("SKIP live catalogue") != std::string::npos);
    }
    return testSummary("test_join_wiring");
}
