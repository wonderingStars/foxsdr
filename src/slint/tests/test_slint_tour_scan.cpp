// The first-launch tour's SOURCE SCAN (guard 3 of the proposal, design G4): the ui files must still carry the eight anchors, the layer must be mounted over the sheets and counted in modal-busy, the
// window's Esc must reach the tour, and the number of radios the words say must be the engine's. Takes the ui directory on its command line (CMake passes it).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "test_check.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace {
std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
bool has(const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; }
}

int main(int argc, char** argv) {
    fs::path ui = argc > 1 ? fs::path(argv[1]) : fs::current_path();
    ui = fs::weakly_canonical(ui);   // CMake hands "tests/../ui"
    if (!fs::exists(ui / "main.slint")) { std::printf("test_slint_tour_scan: no main.slint under %s\n", ui.string().c_str()); return 2; }
    const std::string mainSlint = slurp(ui / "main.slint");
    const std::string tabStrip = slurp(ui / "tab_strip.slint");   // the centre tabs are their own file since 0.99.122, and stop 6 (PATCH) sits on one of them
    const std::string sections = slurp(ui / "sections.slint");
    const std::string tour = slurp(ui / "tour.slint");
    const std::string anchor = slurp(ui / "tour_anchor.slint");
    const fs::path src = ui.parent_path();                   // src/slint
    const std::string mainCpp = slurp(src / "main.cpp");
    const std::string logicHpp = slurp(src / "tour_logic.hpp");
    const std::string receiverHpp = slurp(src.parent_path() / "engine" / "receiver.hpp");

    // the eight anchors: stop 1 is the Source row (Section's tour-stop), stops 2..8 are anchors inside the real controls
    CHECK(has(mainSlint, "tour-stop: root.bank-index == 0 && i == 1 ? 1 : 0"));
    CHECK(has(sections, "TourAnchor { stop: root.tour-stop; }"));
    CHECK(has(mainSlint, "TabStrip {"));   // the strip that carries stop 6 is mounted
    for (int n = 2; n <= 8; ++n) {
        const bool found = has(n == 6 ? tabStrip : mainSlint, "TourAnchor { stop: " + std::to_string(n) + ";");
        if (!found) { std::printf("      the anchor of stop %d is missing from %s\n", n, n == 6 ? "tab_strip.slint" : "main.slint"); }
        CHECK(found);
        // exactly one anchor per stop (two would fight over the rectangle) - stop 2 may sit in the compact workspace bar's own StopKey as well, so only a missing one fails
    }
    // the global and the mount
    CHECK(has(anchor, "export global Tour"));
    CHECK(has(anchor, "export component TourAnchor"));
    CHECK(has(mainSlint, "export { Tour }"));
    CHECK(has(mainSlint, "TourStopLayer {"));
    CHECK(has(mainSlint, "TourCardBody {"));
    const auto help = mainSlint.find("if LaneX.help-open : XHelpSheet");
    const auto layer = mainSlint.find("TourStopLayer {");
    const auto ledger = mainSlint.find("PointerLedgerStrip {", layer == std::string::npos ? 0 : layer);
    CHECK(help != std::string::npos && layer != std::string::npos && ledger != std::string::npos);
    CHECK(help < layer && layer < ledger);                         // after the sheets and the help, before the ledger strip, the banner and the tip layer
    // modal-busy counts the tour (the radio message waits behind it)
    const auto mb = mainSlint.find("out property <bool> modal-busy");
    CHECK(mb != std::string::npos);
    CHECK(mb != std::string::npos && mainSlint.find("Tour.open;", mb) != std::string::npos && mainSlint.find("Tour.open;", mb) < mb + 1500);
    // keys: Esc closes (the layer's own scope, and the window's Escape list)
    CHECK(has(tour, "Key.Escape"));
    CHECK(has(mainCpp, "id == \"escape\" && tourp && tourp->active()"));
    CHECK(has(mainCpp, "case 611:"));
    // OFF UNLESS THE WEBSITE SAYS ON (0.99.118): the window hands the tour the answer of this session's update check and nothing else, and no environment variable of the publisher can switch
    // it on or off (a drive allows it only with a canned update answer, which a product run ignores)
    CHECK(has(mainCpp, "e.siteOn = [&] { return duties.featureAllowed(\"tour\"); };"));
    const std::string publish = slurp(src / "tour_publish.cpp");
    CHECK(has(publish, "flow.setSiteOn(env.siteOn && env.siteOn(), nowMsSince(windowUp));"));
    CHECK(!has(publish, "FOXSDR_SLINT_TOUR_OFF"));
    CHECK(!has(publish, "FOXSDR_SLINT_TOUR_SETTLE_MS"));
    // A USER WITH AN EXISTING PROFILE NEVER SEES IT: "brand new" is the first-run wizard's own rule - a real session, no settings loaded, and the folder holds neither settings nor the marker
    CHECK(has(mainCpp, "const bool laneKFirstRun = boot.frames < 0 && restored.newProfile;"));   // (what makes a profile new is held by tests/test_engine_service_new_profile.cpp)
    CHECK(has(mainCpp, "e.brandNewProfile = laneKFirstRun;"));
    // A NEW PERSON GETS THE FIRST-TIME SETUP AND NEVER THE OLD "Welcome to FoxSDR" BOX (0.99.122): the program hands that box no first run, even when the setup could not open
    CHECK(has(mainCpp, "e.firstRun = false;"));
    CHECK(has(mainCpp, "setupOffered = r.firstTimeSetup;"));
    // a finished setup with a working radio: first sound plays that radio (the setup's last page says so)
    CHECK(has(mainCpp, "setupPlays = cascade::core::setup::setupLeavesARadioPlaying(r.firstTimeSetup, r.setupFinished, r.finish.playing, r.radioLeftSelected);"));
    CHECK(has(mainCpp, "start.setupPlays = setupPlays;"));
    CHECK(has(slurp(src / "setup_win_run.cpp"), "selectRadioById(io, id); out.radioLeftSelected = true;"));   // closed early: the radio left in use is the one searched
    CHECK(has(mainCpp, "start.setupRan = setupOffered;"));
    const std::string run = slurp(src / "setup_win_run.cpp");
    CHECK(has(run, "o.backToLegacy = newPersonGoesToClassic(o.setupFinished, o.finish.look);"));
    CHECK(has(run, "if (o.backToLegacy) { EngineIo io = ioOver(api, session);"));   // the radio is open before the hand-over
    CHECK(has(mainCpp, "if (r.backToLegacy && cascade::core::handover::preflight(cascade::core::handover::Window::Legacy).empty()) {"));   // no Classic: this window
    // and the RADIO SETUP page does not open by itself on top of the window the setup just handed over (it has its own radio page)
    CHECK(has(mainCpp, "bool setupAutoDone = setupOffered, setupTourSeen = false;"));
    CHECK(has(mainCpp, "e.setupOffered = setupOffered;"));
    CHECK(has(publish, "stateForNewProfile(existing, brandNew, env.setupOffered)"));
    // the card says eight and the engine says eight
    const auto numberAfter = [](const std::string& text, const std::string& name) {   // "<name> = <digits>" (no regex: the files are large)
        const auto at = text.find(name + " =");
        if (at == std::string::npos) { return -1; }
        const auto eq = text.find('=', at);
        if (eq == std::string::npos) { return -1; }
        std::size_t i = eq + 1;
        while (i < text.size() && text[i] == ' ') { ++i; }
        int v = 0, digits = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') { v = v * 10 + (text[i] - '0'); ++i; ++digits; }
        return digits > 0 ? v : -1;
    };
    const int engineMax = numberAfter(receiverHpp, "kMaxReceivers");
    const int tourMax = numberAfter(logicHpp, "kMaxRadios");
    if (engineMax != 8) { std::printf("      engine value %d (from %s, %zu bytes), tour value %d\n", engineMax, (src.parent_path() / "engine" / "receiver.hpp").string().c_str(), receiverHpp.size(), tourMax); }
    CHECK(engineMax == 8);
    CHECK(engineMax == tourMax);
    CHECK(has(tour, "Open up to eight radios at once."));
    CHECK(has(tour, "Add a second radio, up to eight."));
    // the decoder count on the card is ONE constant (the owner decides it): the line takes it as a value, the layer holds no number of its own
    CHECK(has(tour, "More than {} decoders in the plugin store"));
    {   // no digit follows "More than " anywhere in the layer
        std::size_t at = 0;
        while ((at = tour.find("More than ", at)) != std::string::npos) {
            at += 10;
            CHECK(at >= tour.size() || tour[at] < '0' || tour[at] > '9');
        }
    }
    CHECK(has(logicHpp, "kCardDecoderCount"));
    return testSummary("test_slint_tour_scan");
}
