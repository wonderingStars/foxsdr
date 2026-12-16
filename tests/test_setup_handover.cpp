// Tests for core/setup_handover.hpp: the two real answers the Classic window asks for its first start (0.99.121, lane SW1, for lane LG1): "is setup done" and "run setup".
//
// NOTHING IS STARTED: the window hand-over's starter is a stand-in that records the call (setStarterForTest), and the new program is a text file in a scratch folder (FOXSDR_HANDOVER_NEW_EXE).
// classicSetupDone() reads this user's profile folder, so it is only compared with classicSetupDoneIn() on the same folder (never asserted true or false: that depends on the machine).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_handover.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#define TEST_GETPID _getpid
#else
#include <unistd.h>
#define TEST_GETPID getpid
#endif

#include "core/config.hpp"
#include "core/setup_flow.hpp"
#include "core/sys_first_run.hpp"
#include "core/window_handover.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using namespace cascade::core::setup;
namespace h = cascade::core::handover;

namespace {

fs::path g_base;

void setEnv(const char* k, const std::string& v) {
#if defined(_WIN32)
    ::SetEnvironmentVariableA(k, v.empty() ? nullptr : v.c_str());
    _putenv_s(k, v.c_str());
#else
    if (v.empty()) { unsetenv(k); } else { setenv(k, v.c_str(), 1); }
#endif
}
void spit(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << s;
}

struct Call {
    std::string exe, args, marker;
};
std::vector<Call> g_calls;
std::vector<bool> g_answers;   // per call: true = started; empty = every call starts
bool fakeStarter(const std::string& exe, const std::string& args, const std::string& marker, unsigned long& error) {
    const std::size_t i = g_calls.size();
    g_calls.push_back({exe, args, marker});
    const bool ok = i < g_answers.size() ? g_answers[i] : true;
    if (!ok) { error = 193; }
    return ok;
}

// "is setup done": SM1's setupNeed == NotNeeded.
void testSetupDone() {
    {   // a brand-new profile (nothing there): not done
        const fs::path dir = g_base / "new";
        fs::create_directories(dir);
        CHECK(setupNeed(dir) == SetupNeed::Fresh && !classicSetupDoneIn(dir));
    }
    {   // closed half way: not done (it resumes)
        const fs::path dir = g_base / "half";
        fs::remove_all(dir);
        {
            SetupFlow f(dir, Origin::NewProfile);
            f.setCountry("GB");
        }
        CHECK(setupNeed(dir) == SetupNeed::Resume && !classicSetupDoneIn(dir));
    }
    {   // an existing 0.99.120 profile (a config.json): the Classic window hands over for the one offer, then never again
        const fs::path dir = g_base / "existing";
        spit(dir / "config.json", R"({"sourceKind":"rtlsdr"})");
        CHECK(!classicSetupDoneIn(dir));
        CHECK(markSetupOffered(dir) && classicSetupDoneIn(dir));
    }
    {   // the old marker alone: the same
        const fs::path dir = g_base / "marker";
        spit(dir / cascade::core::sys::kFirstRunMarker, "1\n");
        CHECK(!classicSetupDoneIn(dir));
        CHECK(markSetupOffered(dir) && classicSetupDoneIn(dir));
    }
    {   // the no-argument form is the same answer for this user's folder (compared, not asserted: it depends on the machine)
        const std::string path = cascade::core::ConfigStore::defaultPath();
        CHECK(path.empty() || classicSetupDone() == classicSetupDoneIn(fs::path(path).parent_path()));
    }
}

// "run setup": the new program is started through the hand-over's launch, recorded not started; the remembered window choice is not touched; the lock is not asked for.
void testRunSetupHandsOver() {
    fs::create_directories(g_base / "bin");
    const fs::path newExe = g_base / "bin" / "foxsdr-slint.exe";
    spit(newExe, "stand-in");
    setEnv(h::kNewExeEnv, newExe.string());
    setEnv(h::kRecordEnv, "");
    setEnv(h::kFromEnv, "");
    h::setStarterForTest(&fakeStarter);
    g_calls.clear();
    g_answers.clear();
    std::string sentence;
    CHECK(classicRunSetup(&sentence) == SetupRun::HandedOver);
    CHECK(g_calls.size() == 1);
    if (g_calls.size() == 1) {
        CHECK(g_calls[0].exe == newExe.string());                              // the NEW window's program, never cascade.exe
        CHECK(g_calls[0].marker.find(":legacy:") != std::string::npos);        // marked as coming from the Legacy window
        CHECK(g_calls[0].marker.find(":legacy:|setup") != std::string::npos);   // ...and as the setup's own hand-over, not a person's choice
    }
    CHECK(sentence.empty());
    h::setStarterForTest(nullptr);
}

// THE NEW PROGRAM IS NOT BESIDE THE CLASSIC ONE (the Store package ships only cascade.exe): Unavailable, nothing started, the hand-over's own sentence says why.
void testRunSetupWithNoNewProgram() {
    setEnv(h::kNewExeEnv, (g_base / "bin" / "no-such-foxsdr-slint.exe").string());
    spit(g_base / "bin" / "cascade.exe", "stand-in");                          // THIS program exists: a launch() without the check would start it a second time
    setEnv(h::kLegacyExeEnv, (g_base / "bin" / "cascade.exe").string());
    setEnv(h::kRecordEnv, "");
    h::setStarterForTest(&fakeStarter);
    g_calls.clear();
    std::string sentence;
    CHECK(classicRunSetup(&sentence) == SetupRun::Unavailable);
    CHECK(g_calls.empty());                                                    // not even this program again (launch() would have started it)
    CHECK(sentence.find("foxsdr-slint.exe") != std::string::npos && sentence.find("was not found") != std::string::npos);
    CHECK(classicRunSetup(nullptr) == SetupRun::Unavailable && g_calls.empty());   // no sentence wanted is fine
    h::setStarterForTest(nullptr);
}

// The program is there but will not start: launch() starts this window's own program again (marked); this process must then end too, so the answer is HandedOver.
void testRunSetupThatWillNotStart() {
    const fs::path newExe = g_base / "bin" / "foxsdr-slint.exe";
    setEnv(h::kNewExeEnv, newExe.string());
    setEnv(h::kLegacyExeEnv, (g_base / "bin" / "cascade.exe").string());
    spit(g_base / "bin" / "cascade.exe", "stand-in");
    setEnv(h::kRecordEnv, "");
    h::setStarterForTest(&fakeStarter);
    g_calls.clear();
    g_answers = {false, true};                     // the new program is refused, this window's own is started again
    std::string sentence;
    const SetupRun r = classicRunSetup(&sentence);
    CHECK(g_calls.size() == 2);                    // the new program (refused), then this window's own again
    CHECK(r == SetupRun::HandedOver);              // a Classic window was started again by the hand-over: this one must not open as well
    CHECK(!sentence.empty() && sentence.find("could not be started") != std::string::npos);
    if (g_calls.size() == 2) { CHECK(g_calls[1].exe == (g_base / "bin" / "cascade.exe").string()); }
    // BOTH refused: nothing is running to take over, so this window carries on and opens as it does today
    g_calls.clear();
    g_answers = {false, false};
    sentence.clear();
    CHECK(classicRunSetup(&sentence) == SetupRun::Unavailable);
    CHECK(g_calls.size() == 2 && !sentence.empty());
    g_answers.clear();
    h::setStarterForTest(nullptr);
}

// The record seam (a drive script's): recorded, nothing started.
void testRunSetupRecorded() {
    const fs::path newExe = g_base / "bin" / "foxsdr-slint.exe";
    setEnv(h::kNewExeEnv, newExe.string());
    const fs::path rec = g_base / "record.txt";
    fs::remove(rec);
    setEnv(h::kRecordEnv, rec.string());
    h::setStarterForTest(&fakeStarter);
    g_calls.clear();
    CHECK(classicRunSetup(nullptr) == SetupRun::HandedOver);
    CHECK(g_calls.empty());
    std::ifstream f(rec);
    std::string line, all;
    while (std::getline(f, line)) { all += line + "\n"; }
    CHECK(all.find("launch target=new") != std::string::npos && all.find("from=legacy") != std::string::npos);
    CHECK(all.find("settings=none") != std::string::npos);                     // no settings path: the remembered window is not changed
    setEnv(h::kRecordEnv, "");
    h::setStarterForTest(nullptr);
}

}  // namespace

int main() {
    g_base = fs::temp_directory_path() / ("setup_handover_" + std::to_string(TEST_GETPID()));
    fs::remove_all(g_base);
    fs::create_directories(g_base);
    testSetupDone();
    testRunSetupHandsOver();
    testRunSetupWithNoNewProgram();
    testRunSetupThatWillNotStart();
    testRunSetupRecorded();
    setEnv(h::kNewExeEnv, "");
    setEnv(h::kLegacyExeEnv, "");
    std::error_code ec;
    fs::remove_all(g_base, ec);
    return testSummary("test_setup_handover");
}
