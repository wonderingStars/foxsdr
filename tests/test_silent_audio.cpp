// NO TEST MAKES A SOUND (lane E24, 2026-12-01). Three things, each of which was missing:
//   1. THE SWITCH THE PROGRAM HONOURS. With FOXSDR_CI_NULL_AUDIO=1 the sound output opens no device: the sink says
//      "null output" in its log line, takes the audio at the real rate (so the receiver behaves as with a device) and
//      says at close the loudest sample a device would have been given.
//   2. THE SETTINGS GUARD (silent_run.hpp) the harnesses run before they start the program.
//   3. EVERY TEST PROCESS HAS THE SWITCH and hands it to its children, and only the listed tests take it off.
//
// THIS TEST IS SILENT EVEN WHEN IT FAILS: it hands a sink a non-zero sample only after the sink has said it is the
// null output; otherwise it closes it and fails.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "core/diag_log.hpp"
#include "silent_run.hpp"
#include "sink/audio_out.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using cascade::core::DiagLog;
using cascade::sink::AudioOut;
using std::chrono::milliseconds;
using std::chrono::steady_clock;

namespace {

const std::string kNullApi = "null output";

std::vector<std::string> audioLines() {
    std::vector<std::string> out;
    for (const std::string& l : DiagLog::instance().ringSnapshot()) {
        if (l.find("audio: ") != std::string::npos) { out.push_back(l); }
    }
    return out;
}

bool anyLineHas(const std::string& what) {
    for (const std::string& l : audioLines()) {
        if (l.find(what) != std::string::npos) { return true; }
    }
    return false;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// --- 3. this process, and a child of it ------------------------------------------------------------------------------

void testThisProcessAndItsChildrenHaveTheSwitch() {
    const char* here = std::getenv("FOXSDR_CI_NULL_AUDIO");
    CHECK(here != nullptr && std::string(here) == "1");
#if defined(_WIN32)
    FILE* p = _popen("cmd /c echo [%FOXSDR_CI_NULL_AUDIO%]", "r");
#else
    FILE* p = popen("echo [$FOXSDR_CI_NULL_AUDIO]", "r");
#endif
    CHECK(p != nullptr);
    if (p == nullptr) { return; }
    char buf[128] = {0};
    std::string out;
    while (std::fgets(buf, sizeof(buf), p) != nullptr) { out += buf; }
#if defined(_WIN32)
    _pclose(p);
#else
    pclose(p);
#endif
    CHECK(out.find("[1]") != std::string::npos);
}

// --- 1. the sink under the switch ------------------------------------------------------------------------------------

// Opens the default output and says whether it is the null one. NOTHING is written here.
bool openedTheNullOutput(AudioOut& ao, int channels) {
    DiagLog::instance().resetForTest();
    const bool ok = ao.open(-1, 48000.0, channels);
    CHECK(ok);
    const std::string api = ao.openedHostApi();
    std::printf("  open(-1) under the switch: ok=%d, host api \"%s\"\n", ok ? 1 : 0, api.c_str());
    for (const std::string& l : audioLines()) { std::printf("    %s\n", l.c_str()); }
    CHECK(api == kNullApi);
    CHECK(anyLineHas("audio: output opened - null output"));
    std::vector<std::string> real;
    for (const std::string& l : audioLines()) { silent_run::addRealSoundOpens(l, real); }
    CHECK(real.empty());
    return ok && api == kNullApi;
}

void testTheSwitchOpensNoDeviceAndPlaysAtTheRealRate() {
    AudioOut ao;
    if (!openedTheNullOutput(ao, 2)) {
        ao.close();   // a real device: nothing is ever written to it
        return;
    }
    CHECK(ao.running());
    CHECK(ao.streamAlive());
    CHECK(ao.everOpened());
    CHECK(ao.channels() == 2);
    CHECK(ao.openedDeviceRequested() == -1);

    // Half a second of 0.5 at volume 0.5: what a device would have been given peaks at 0.25.
    ao.setVolume(0.5f);
    const std::vector<float> block(2 * 24000, 0.5f);
    const auto t0 = steady_clock::now();
    CHECK(ao.writeStereo(block.data(), 24000) == 24000u);
    bool primed = false;
    while (steady_clock::now() - t0 < std::chrono::seconds(10) && ao.underruns() == 0u) {
        primed = primed || ao.primed();
        std::this_thread::sleep_for(milliseconds(2));
    }
    const double ms = std::chrono::duration<double, std::milli>(steady_clock::now() - t0).count();
    std::printf("  500 ms of audio was taken in %.0f ms (%zu frames left)\n", ms, ao.ringFrames());
    CHECK(primed);                  // it primed and played, as a device does
    CHECK(ao.underruns() >= 1u);    // and ran dry once the half second was gone
    CHECK(ao.ringFrames() == 0u);
    CHECK(ms >= 250.0);             // never faster than the clock (a catch-up is capped at 200 ms)
    CHECK(ms < 5000.0);

    ao.close();
    CHECK(!ao.running());
    CHECK(!ao.streamAlive());
    for (const std::string& l : audioLines()) { std::printf("    %s\n", l.c_str()); }
    CHECK(anyLineHas("audio: null output closed"));
    CHECK(anyLineHas("peak 0.250"));
    ao.close();   // twice is safe

    // Volume 0: the same samples reach a device as nothing.
    if (!openedTheNullOutput(ao, 1)) {
        ao.close();
        return;
    }
    ao.setVolume(0.0f);
    const std::vector<float> mono(12000, 0.5f);
    CHECK(ao.write(mono.data(), mono.size()) == mono.size());
    const auto t1 = steady_clock::now();
    while (steady_clock::now() - t1 < std::chrono::seconds(10) && ao.underruns() < 2u) { std::this_thread::sleep_for(milliseconds(5)); }
    ao.close();
    CHECK(anyLineHas("peak 0.000"));

    // The refusals stay refusals.
    CHECK(!ao.open(1 << 20, 48000.0, 1));
    CHECK(!ao.open(-1, -1.0, 1));
    CHECK(!ao.open(-1, 48000.0, 3));
    CHECK(!ao.running());

    // A second open closes the first stream's thread and starts another; the destructor ends it.
    CHECK(ao.open(-1, 48000.0, 2));
    CHECK(ao.open(-1, 44100.0, 1));
    CHECK(ao.running());
    CHECK(ao.channels() == 1);
}

// Only the exact value "1" is the switch. These two open the REAL default device and write NOTHING to it.
void testOnlyTheValueOneIsTheSwitch() {
    foxsdrTestUsesRealSoundOutput("two opens with the switch off; nothing is written to either");
    for (const char* value : {static_cast<const char*>(nullptr), "0"}) {
        foxsdr_test_audio::setNullAudioEnv(value);
        AudioOut ao;
        ao.setVolume(0.0f);
        const bool ok = ao.open(-1, 48000.0, 2);
        const std::string api = ao.openedHostApi();
        ao.close();
        std::printf("  switch %s: ok=%d, host api \"%s\"\n", value != nullptr ? value : "(unset)", ok ? 1 : 0, api.c_str());
        if (!ok) {
            std::printf("SKIP the real open: no sound output on this machine\n");
            ++g_checksSkipped;
        } else {
            CHECK(api != kNullApi);
        }
    }
    foxsdr_test_audio::setNullAudioEnv("1");
}

// --- 2. the settings guard -------------------------------------------------------------------------------------------

bool silent(const std::string& text) {
    std::string why;
    return silent_run::settingsTextIsSilent(text, why);
}

void testTheSettingsGuard() {
    std::string why;
    // A SEED WITH VOLUME 0.5 IS REWRITTEN to 0, and nothing else in it is lost.
    std::string seed = "{ \"sourceKind\": \"siggen\", \"volume\": 0.5, \"centerHz\": 100300000 }";
    CHECK(!silent(seed));
    CHECK(silent_run::silenceSettingsText(seed, why));
    CHECK(silent(seed));
    {
        const nlohmann::json j = nlohmann::json::parse(seed);
        CHECK(j.value("volume", -1.0) == 0.0);
        CHECK(j.value("sourceKind", "") == "siggen");
        CHECK(j.value("centerHz", 0LL) == 100300000);
    }
    // NO VOLUME IS NOT SILENCE (the drive runner's own file, before this lane).
    std::string none = "{ \"telemetryEnabled\": false, \"sourceKind\": \"siggen\" }";
    CHECK(!silent(none));
    CHECK(silent_run::silenceSettingsText(none, why));
    CHECK(silent(none));
    // A "muted" at the top is not read by the program, so it does not count.
    CHECK(!silent("{ \"muted\": true }"));
    // A volume of another type is ignored by the loader, which leaves 0.5.
    std::string textual = "{ \"volume\": \"0\" }";
    CHECK(!silent(textual));
    CHECK(silent_run::silenceSettingsText(textual, why));
    CHECK(silent(textual));
    // Radios 2 to 8 each have their own, and each defaults to 0.5.
    std::string radios = "{ \"volume\": 0, \"radios\": [ { \"number\": 2, \"volume\": 0.5 }, { \"number\": 3, \"muted\": false }, 7 ] }";
    CHECK(!silent(radios));
    CHECK(silent_run::silenceSettingsText(radios, why));
    CHECK(silent(radios));
    {
        const nlohmann::json j = nlohmann::json::parse(radios);
        CHECK(j.at("radios").at(0).value("volume", -1.0) == 0.0);
        CHECK(j.at("radios").at(1).value("volume", -1.0) == 0.0);
        CHECK(j.at("radios").at(1).value("muted", true) == false);
    }
    // An already silent file stays byte for byte.
    const std::string quiet = "{\"volume\":0,   \"x\" : [1,2]}";
    std::string kept = quiet;
    CHECK(silent_run::silenceSettingsText(kept, why));
    CHECK(kept == quiet);
    // WHAT CANNOT BE MADE SILENT IS REFUSED: the program would run on its defaults. The first is the file that did it
    // once (single backslashes in a path).
    for (const char* bad : {"{ \"volume\": 0, \"iqFilePath\": \"C:\\Users\\x.wav\" }", "{ \"volume\": 0", "[0]", "0", ""}) {
        std::string text = bad;
        why.clear();
        CHECK(!silent_run::silenceSettingsText(text, why));
        CHECK(!why.empty());
        CHECK(text == bad);
        CHECK(!silent(bad));
    }
    // The file form: rewritten and read back; a missing file and a broken one are refused with a reason.
    const fs::path dir = fs::temp_directory_path() / "foxsdr-silent-audio-test";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path file = dir / "config.json";
    { std::ofstream(file, std::ios::binary | std::ios::trunc) << "{ \"volume\": 0.5 }"; }
    CHECK(silent_run::silenceSettingsFile(file, why));
    CHECK(silent(readFile(file)));
    { std::ofstream(file, std::ios::binary | std::ios::trunc) << "{ nonsense"; }
    CHECK(!silent_run::silenceSettingsFile(file, why));
    CHECK(why.find("not JSON") != std::string::npos);
    CHECK(!silent_run::silenceSettingsFile(dir / "absent.json", why));
    CHECK(why.find("no settings file") != std::string::npos);
    fs::remove_all(dir, ec);
}

void testARealOpenIsSeenInALog() {
    const std::string real = "12:00:00 audio: output opened - MME, 2 channels, 48000 S/s, system default, latency 91 ms";
    const std::string null = "12:00:00 audio: output opened - null output, 2 channels, 48000 S/s, system default, latency 0 ms";
    CHECK(silent_run::realSoundOpens(null + "\n" + null + "\n").empty());
    CHECK(silent_run::realSoundOpens(null + "\n" + real + "\n").size() == 1u);
    const fs::path dir = fs::temp_directory_path() / "foxsdr-silent-audio-diag";
    std::error_code ec;
    fs::create_directories(dir / "logs", ec);
    { std::ofstream(dir / "logs" / "foxsdr.log", std::ios::binary | std::ios::trunc) << null << "\r\n" << real << "\r\n"; }
    const std::vector<std::string> found = silent_run::realSoundOpens("", dir);
    CHECK(found.size() == 1u);
    CHECK(found.size() == 1u && found.front().find("MME") != std::string::npos);
    fs::remove_all(dir, ec);
}

// THE LIST OF TESTS THAT REACH THE REAL SOUND SYSTEM. A new one is added here on purpose or not at all.
void testOnlyTheListedTestsTakeTheSwitchOff() {
    const std::set<std::string> allowed = {
        "src/slint/tests/test_slint_host_toneout.cpp",   // Linux: ALSA, given a file-writing null device the test writes
        "tests/test_audio_open.cpp",                     // the real opener on a worker thread; nothing is written
        "tests/test_audio_open_log.cpp",                 // the line a real host API gets; nothing is written
        "tests/test_audio_out.cpp",                      // the real callback; only zeros are written
        "tests/test_health_paths.cpp",                   // one open for the real host API to refuse; nothing is written
        "tests/test_pass_control.cpp",                   // a MUTED real stream: this process's own audio session is muted before any stream exists, a stream of zeros proves the mute holds, and the endpoint's peak meter must read 0 with the generator running, else the null output stays (tests/session_mute_probe.hpp)
        "tests/test_silent_audio.cpp",                   // this file: the switch off; nothing is written
    };
    const fs::path root = fs::path(__FILE__).parent_path().parent_path();
    std::set<std::string> found;
    std::error_code ec;
    for (const char* sub : {"tests", "src/slint/tests"}) {
        for (fs::recursive_directory_iterator it(root / sub, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string ext = it->path().extension().string();
            if (ext != ".cpp" && ext != ".hpp" && ext != ".inc") { continue; }
            if (it->path().filename() == "silent_audio.hpp") { continue; }   // where it is defined
            if (readFile(it->path()).find("foxsdrTestUsesRealSoundOutput(") == std::string::npos) { continue; }
            found.insert(fs::relative(it->path(), root, ec).generic_string());
        }
    }
    for (const std::string& f : found) {
        if (allowed.count(f) == 0) { std::printf("  %s takes the null sound output off and is not on the list\n", f.c_str()); }
    }
    CHECK(found == allowed);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    DiagLog::instance().configure(std::string(), false);   // ring only; no file
    testThisProcessAndItsChildrenHaveTheSwitch();
    testTheSettingsGuard();
    testARealOpenIsSeenInALog();
    testTheSwitchOpensNoDeviceAndPlaysAtTheRealRate();
    testOnlyTheValueOneIsTheSwitch();
    testOnlyTheListedTestsTakeTheSwitchOff();
    return testSummary("test_silent_audio");
}
