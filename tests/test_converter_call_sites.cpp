// EVERY PLACE A FREQUENCY CROSSES TO THE RADIO GOES THROUGH THE CONVERTER.
//
// With an up- or down-converter in front of the radio there are two numbers
// for every tune: the AIR frequency the user means and the RADIO frequency
// the radio must be told (core/freq_converter.hpp). The application keeps
// them apart with ONE translation layer - Pipeline::activeSource() speaks air
// and tells the radio the converted figure (source/converter_view.hpp), and
// PatchRadio does the same for the patch page - so a call that reaches a
// radio's centre frequency any other way is a place where a 16.4 kHz preset
// would tune the radio to 16.4 kHz instead of 125.0164 MHz.
//
// This test reads the source tree and holds that line: every call of
// setCenterFrequencyHz / centerFrequencyHz outside the translation layer
// itself must either go through activeSource(), or hand the radio a figure
// already converted (radioHzForSource / radioFromAir), or be one of the few
// sites listed below with the reason it is right. A new direct call fails
// here until somebody decides which it is. rawSource() - the radio's own
// figure - is allowed only in app_window_converter.cpp: the status lines that
// print it, and carriedAirCentre's "was this radio ever tuned" test - and in
// app_window_ppm.cpp (0.99.56), which asks the radio whether it corrects its
// own crystal, sends it that correction, and checks a pre-install tune.
//
// The whole list of sites is printed, classified, on every run: it is the
// call-site audit the converter was built from, kept current by the tree.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "test_check.hpp"

namespace fs = std::filesystem;

namespace {

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

// Comments and string literals blanked to spaces (newlines kept, so line
// numbers survive): a mention in a comment or a log line is not a call.
std::string code(const std::string& s) {
    std::string out = s;
    enum { Code, Line, Block, Str, Chr } st = Code;
    for (std::size_t i = 0; i < out.size(); ++i) {
        const char c = s[i];
        const char n = i + 1 < s.size() ? s[i + 1] : '\0';
        switch (st) {
            case Code:
                if (c == '/' && n == '/') { st = Line; out[i] = ' '; }
                else if (c == '/' && n == '*') { st = Block; out[i] = ' '; }
                else if (c == '"') { st = Str; }
                else if (c == '\'') { st = Chr; }
                break;
            case Line:
                if (c == '\n') { st = Code; } else { out[i] = ' '; }
                break;
            case Block:
                if (c == '*' && n == '/') { out[i] = ' '; out[i + 1] = ' '; ++i; st = Code; }
                else if (c != '\n') { out[i] = ' '; }
                break;
            case Str:
                if (c == '\\') { out[i] = ' '; if (i + 1 < out.size()) { out[++i] = ' '; } }
                else if (c == '"') { st = Code; }
                else if (c != '\n') { out[i] = ' '; }
                break;
            case Chr:
                if (c == '\\') { out[i] = ' '; if (i + 1 < out.size()) { out[++i] = ' '; } }
                else if (c == '\'') { st = Code; }
                else { out[i] = ' '; }
                break;
        }
    }
    return out;
}

// The statement around position `at`: back to the previous ; { or }, forward
// to the next ; - enough to see the object a call is made on and its argument.
std::string statementAt(const std::string& c, std::size_t at) {
    std::size_t b = at;
    while (b > 0 && c[b - 1] != ';' && c[b - 1] != '{' && c[b - 1] != '}') { --b; }
    std::size_t e = c.find(';', at);
    if (e == std::string::npos) { e = c.size(); }
    std::string s = c.substr(b, e - b);
    std::string flat;
    bool space = false;
    for (const char ch : s) {
        const bool ws = ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t';
        if (ws) {
            if (!space && !flat.empty()) { flat.push_back(' '); }
            space = true;
        } else {
            flat.push_back(ch);
            space = false;
        }
    }
    return flat;
}

int lineOf(const std::string& c, std::size_t at) {
    int line = 1;
    for (std::size_t i = 0; i < at && i < c.size(); ++i) {
        if (c[i] == '\n') { ++line; }
    }
    return line;
}

// Sites that are neither through activeSource() nor explicitly converted, and
// are right anyway. Matched on the file name and a piece of the statement.
struct Allowed {
    const char* file;
    const char* snippet;
    const char* why;
};
const Allowed kAllowed[] = {
    {"app_window_patch_radios.cpp", "g->setCenterFrequencyHz(centreHz)",
     "makePatchGenerator: every caller passes radioFromAir(...) of the node's air frequency"},
    {"app_window_patch_radios.cpp", "dev->setCenterFrequencyHz(told)",
     "patch open worker: `told` is *centre - the lambda's copy of radioCentre, converted on the "
     "GUI thread - or ppmRequestHz(*centre) for a radio corrected by retuning (0.99.56; "
     "test_ppm_app testPatchRadios)"},
    {"app_window.cpp", "ppmPreTellHz(kind, args, dev->hasFrequencyCorrection(), radioHz)",
     "startup restore: radioHz is radioHzForSource(...), then the crystal correction for a radio "
     "corrected by retuning (0.99.56; test_ppm_app testStartupRestore)"},
    {"app_window_radio_saved.cpp", "ppmPreTellHz(kind, args, dev->hasFrequencyCorrection(), radioHz)",
     "restore of an added radio (multi-radio stage 5, restoreExtraRadioDevice): the startup restore's own line for the radio this thread has selected - radioHz is "
     "radioHzForSource(...), then the crystal correction for a radio corrected by retuning (tests/test_engine_api_saved_radios.cpp restores a device radio)"},
    // The I/Q FILE's transport (seek, loop, speed, position): rawSource() is downcast to the recorded-file source to move or read its play position. No frequency is
    // read or told to the radio at these four sites (found by test_converter_call_sites once the Linux lane let it find the tree; checked by reading each).
    {"app_window.cpp", "dynamic_cast<const cascade::source::IqFileSource*>(&const_cast<cascade::core::Pipeline&>(rxa.pipeline_).rawSource()",
     "the file's play position and loop marks for the status record (fileSource, filePositionSec, fileDurationSec...): no frequency"},
    {"app_window.cpp", "dynamic_cast<cascade::source::IqFileSource*>(&rx().pipeline_.rawSource())",
     "FILE_SEEK / FILE_LOOP: moves the recorded file's play position or loop marks: no frequency"},
    {"wire_a_transport.cpp", "dynamic_cast<cascade::source::IqFileSource*>(&r.pipeline_.rawSource())",
     "FILE_TRANSPORT (speed, pause, step) of a playing I/Q file: no frequency"},
    {"app_window_recplay.cpp", "dynamic_cast<const cascade::source::IqFileSource*>(&r.pipeline_.rawSource())",
     "radio facts (screen lane S3, engine_recplay.cpp recplayRadioFacts): reads whether the recorded file's header gave its centre (centerFromHeader) and its length to publish a fact: nothing is read as a frequency and nothing is told to a radio"},
    {"app_window.cpp", "dev->setCenterFrequencyHz(*r.preTuneRadioHz)",
     "RSP pre-Init tune on the open worker: preTuneRadioHz is radioFromAir(...) of keepCenterHz, "
     "converted on the GUI thread in launchDeviceOpen (test_converter_app_paths "
     "testRspPreTuneGoesThroughItsConverter)"},
    // AN SDRPLAY RETUNE ON THE RADIO'S LANE (CF3, 0.99.118): the worker calls the radio itself, so that it never touches the pipeline's view.
    {"app_window.cpp", "plan.reachable && d.setCenterFrequencyHz(plan.toldHz)",
     "applyRetuneNow's lane call: `plan` is Pipeline::planTune(air) - the view's own converter and crystal arithmetic, the one setCenterFrequencyHz uses - taken "
     "on the control thread, and finishTune records the result (test_radio_slow_app sdrPlayConverterCase)"},
    {"app_window.cpp", "d.setCenterFrequencyHz(back.toldHz)",
     "the same retune's undo on Cancel: `back` is Pipeline::planTune of the air frequency it was on"},
    {"app_window_ppm.cpp", "plan.reachable && d.setCenterFrequencyHz(plan.toldHz)",
     "retuneForCorrection's lane call: `plan` is Pipeline::planTune(air) with the new correction in force (test_radio_slow_app sdrPlayConverterCase covers the "
     "arithmetic through the same two calls)"},
};

// ENGINE STAGE 3a moved the window's receiver machinery, verbatim, into
// src/engine: engine.cpp holds what was app_window.cpp's, engine_converter.cpp
// what was app_window_converter.cpp's, and so on. A site keeps its verdict
// wherever it now lives, so the lists above name the file the code CAME from
// and this maps the file it is in back to it.
std::string originOf(const std::string& name) {
    if (name == "engine.cpp") { return "app_window.cpp"; }
    if (name.rfind("engine_", 0) == 0) { return "app_window_" + name.substr(7); }
    return name;
}

// Files that ARE the translation layer, or never speak to the receiving radio.
bool exempt(const fs::path& p) {
    const std::string s = p.generic_string();
    return s.find("/src/source/") != std::string::npos ||      // the drivers and the view
           s.find("/core/pipeline.cpp") != std::string::npos ||  // owns the view
           s.find("/core/patch_radio.cpp") != std::string::npos ||  // owns the view
           s.find("/core/transmitter.cpp") != std::string::npos ||  // TX sink: no converter on TX
           s.find("/src/engine/tool_modes.cpp") != std::string::npos;  // CLI checks (were src/main.cpp until stage 7a), never the GUI receiver
}

std::string findRoot(int argc, char** argv) {
    if (argc > 1) { return argv[1]; }
    fs::path at = fs::current_path();
    for (int i = 0; i < 8; ++i) {
        if (fs::exists(at / "src" / "core" / "freq_converter.hpp")) { return at.string(); }
        if (!at.has_parent_path() || at.parent_path() == at) { break; }
        at = at.parent_path();
    }
    return {};
}

}  // namespace

int main(int argc, char** argv) {
    std::printf("test_converter_call_sites\n");
    const std::string root = findRoot(argc, argv);
    CHECK(!root.empty());  // a test that cannot find the tree checks nothing: fail
    if (root.empty()) { return testSummary("test_converter_call_sites"); }

    int viaAir = 0;
    int converted = 0;
    int allowed = 0;
    int bad = 0;
    int raw = 0;
    std::vector<fs::path> files;
    for (const auto& e : fs::recursive_directory_iterator(fs::path(root) / "src")) {
        if (!e.is_regular_file()) { continue; }
        const std::string ext = e.path().extension().string();
        if (ext != ".cpp" && ext != ".hpp" && ext != ".h") { continue; }
        files.push_back(e.path());
    }
    CHECK(files.size() > 100);  // the real tree, not an empty directory
    for (const fs::path& path : files) {
        if (exempt(path)) { continue; }
        const std::string c = code(readFile(path));
        const std::string name = path.filename().string();
        // LOCAL NAMES FOR THE VIEW: "IqSource& src = pipeline_.activeSource();"
        // makes src.centerFrequencyHz() an air read. A name is trusted only if
        // EVERY such declaration in the file binds it to activeSource() - one
        // bound to anything else (rawSource(), a device) and the name proves
        // nothing, so its calls are judged like any other.
        std::vector<std::string> airNames;
        std::vector<std::string> otherNames;
        {
            const std::string decl = "IqSource& ";
            std::size_t d = 0;
            while ((d = c.find(decl, d)) != std::string::npos) {
                d += decl.size();
                std::size_t e = d;
                while (e < c.size() && (std::isalnum(static_cast<unsigned char>(c[e])) || c[e] == '_')) {
                    ++e;
                }
                const std::string var = c.substr(d, e - d);
                const std::size_t semi = c.find(';', e);
                const std::string init = c.substr(e, semi == std::string::npos ? 0 : semi - e);
                if (var.empty() || init.find('=') == std::string::npos) { continue; }
                (init.find("activeSource()") != std::string::npos ? airNames : otherNames)
                    .push_back(var);
            }
        }
        const auto isAirName = [&](const std::string& stmt) {
            for (const std::string& v : airNames) {
                bool clash = false;
                for (const std::string& o : otherNames) { clash = clash || o == v; }
                if (clash) { continue; }
                if (stmt.find(v + ".centerFrequencyHz(") != std::string::npos ||
                    stmt.find(v + ".setCenterFrequencyHz(") != std::string::npos) {
                    return true;
                }
            }
            return false;
        };
        for (const char* needle : {"enterFrequencyHz(", "rawSource("}) {
            std::size_t at = 0;
            while ((at = c.find(needle, at)) != std::string::npos) {
                const std::size_t hit = at;
                at += 1;
                // Declarations and definitions are not calls.
                const std::string stmt = statementAt(c, hit);
                if (stmt.rfind("virtual", 0) == 0 || stmt.find("override") != std::string::npos ||
                    stmt.find("IqSource& rawSource()") != std::string::npos ||
                    stmt.find("IqSource& Pipeline::rawSource()") != std::string::npos) {
                    continue;
                }
                const int line = lineOf(c, hit);
                const char* verdict = nullptr;
                if (stmt.find("rawSource()") != std::string::npos) {
                    // The radio's own figure: only the converter's status
                    // lines may print it. Counted once, on the rawSource hit.
                    if (std::string(needle) != "rawSource(") { continue; }
                    ++raw;
                    if (originOf(name) == "app_window_converter.cpp") {
                        verdict = "RADIO FIGURE (the converter's own file: status lines, carriedAirCentre)";
                        ++allowed;
                    } else if (name == "app_window_ppm.cpp" || name == "engine_ppm.cpp") {
                        // 0.99.56: whether the radio corrects its own crystal,
                        // sending it that correction, and "is it still where
                        // the pre-install tune put it" - never a tune.
                        verdict = "RADIO FIGURE (the crystal correction's own file: the radio's own "
                                  "correction, the pre-install tune check)";
                        ++allowed;
                    }
                    if (verdict == nullptr) {  // the listed sites (the recorded file's transport)
                        for (const Allowed& a : kAllowed) {
                            if (originOf(name) == a.file && stmt.find(a.snippet) != std::string::npos) {
                                verdict = a.why;
                                ++allowed;
                                break;
                            }
                        }
                    }
                } else if (std::string(needle) == "rawSource(") {
                    continue;  // unreachable: a rawSource( hit has rawSource() in it
                } else if (stmt.find("activeSource()") != std::string::npos) {
                    verdict = "AIR via activeSource()";
                    ++viaAir;
                } else if (isAirName(stmt)) {
                    verdict = "AIR via a local name for activeSource()";
                    ++viaAir;
                } else if (stmt.find("radioHzForSource(") != std::string::npos ||
                           stmt.find("radioFromAir(") != std::string::npos ||
                           stmt.find("fileRadioHz") != std::string::npos ||
                           stmt.find("setCenterFrequencyHz(radioHz)") != std::string::npos) {
                    verdict = "CONVERTED before install";
                    ++converted;
                } else {
                    for (const Allowed& a : kAllowed) {
                        if (originOf(name) == a.file && stmt.find(a.snippet) != std::string::npos) {
                            verdict = a.why;
                            ++allowed;
                            break;
                        }
                    }
                }
                if (verdict == nullptr) {
                    ++bad;
                    std::printf("FAIL  %s:%d  bypasses the converter: %s\n", name.c_str(), line,
                                stmt.c_str());
                } else {
                    std::printf("      %s:%d  %s\n", name.c_str(), line, verdict);
                }
            }
        }
    }
    std::printf("  %d through activeSource(), %d converted before install, %d allowed, %d raw "
                "reads; %d bypass the converter\n",
                viaAir, converted, allowed, raw, bad);
    CHECK(bad == 0);
    // The counts that prove the scan saw the real tree: the tune path, the
    // saved centre and the carry-across all read through the view.
    CHECK(viaAir >= 20);
    CHECK(converted >= 3);
    return testSummary("test_converter_call_sites");
}
