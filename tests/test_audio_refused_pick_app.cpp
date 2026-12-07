// A refused sound-output pick leaves the old output playing, the old row selected, a plain sentence under Sinks, one log line,
// and NO `audio` report (0.99.119).
//
// THE FIELD: 13 of 64 `audio` reports. The person picked a device under Sinks (11 times a WASAPI output that refused 48000 S/s);
// the open had already closed the working stream, so there was silence, the watchdog re-opened the old device within a second,
// told the person "output device stopped and was restarted" and filed a report for a stop the program itself had made.
//
// The engine is the real one (a hermetic window, no window on the desktop); its sink's stream calls are the stand-in's
// (audio_stream_stand_in.hpp), so no sound device is opened and a refusal can be had on demand.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/app_commands.hpp"
#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/telemetry.hpp"
#include "engine/engine.hpp"
#include "gui/app_window.hpp"
#include "test_host.hpp"
#include "pass_seam.hpp"
#include "sink/audio_out.hpp"
#include "audio_stream_stand_in.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
namespace health = cascade::core::health;

namespace {

const char* const kRefusedNote = "That sound output would not start, so FoxSDR is still playing through the one you had before.";

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

fs::path isolate() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path scratch = fs::temp_directory_path() / ("foxsdr_audio_refused_pick_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch, ec);
    const std::string s = scratch.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME",
                          "XDG_CACHE_HOME"}) {
        setEnv(v, s);
    }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    return scratch;
}

int logLinesWith(const std::string& text) {
    int n = 0;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(text) != std::string::npos) { ++n; }
    }
    return n;
}

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    static cascade::sink::AudioOut& audio(AppWindow& a) { return th::engine(a).pipeline_.audio(); }
    // The output FoxSDR starts on, opened again - now through the stand-in.
    static bool openDefault(AppWindow& a) {
        bool ok = false;
        passseam::on(th::engine(a), [&] { ok = th::engine(a).requestAudioOpen(-1, false); });
        return ok;
    }
    // What a click in the Sinks list sends.
    static bool pick(AppWindow& a, int device) {
        bool taken = false;
        passseam::on(th::engine(a), [&] {
            taken = th::engine(a).applyCommand(cascade::core::cmd::makeInt(FOXAPI_OP_AUDIO_DEVICE, device)).status == FOXAPI_OK;
        });
        return taken;
    }
    // One look of the audio watchdog, now, and whatever re-open it asked for collected.
    static void watchdog(AppWindow& a) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).lastAudioProbeSec_ = -1.0e9;
            th::engine(a).pollAudioHealth();
        });
        for (int i = 0; i < 400; ++i) {
            bool busy = false;
            passseam::on(th::engine(a), [&] {
                th::engine(a).pollAudioOpen();
                busy = th::engine(a).audioOpen_.inFlight();
            });
            if (!busy) { return; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    static std::vector<cascade::sink::AudioDevice> devices(AppWindow& a) { return th::engine(a).devices_; }
    static int row(AppWindow& a) { return th::engine(a).deviceIndex_; }
    static std::string note(AppWindow& a) { return th::engine(a).audioHealthNote_; }
    static int recoveries(AppWindow& a) { return th::engine(a).audioRecoveries_; }
    static int publishedChannels(AppWindow& a) { return th::engine(a).pipeline_.publishedAudioChannels(); }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

int main() {
    const fs::path scratch = isolate();
    cascade::core::DiagLog::instance().configure(std::string(), false);
    auto ledger = health::globalLedger();
    ledger->reset();
    const std::u8string ledgerDir = scratch.u8string();
    ledger->arm(health::HealthLedger::pathIn(std::string(ledgerDir.begin(), ledgerDir.end())), cascade::core::newInstallId(), false);
    const std::string audioWord = health::tokenRecovered(health::Recovered::Audio);

    th::TestWindow app;
    cascade::sink::AudioOut& out = Access::audio(app);
    const std::vector<cascade::sink::AudioDevice> devices = Access::devices(app);
    if (devices.empty() || Pa_GetDefaultOutputDevice() == paNoDevice) {
        std::printf("SKIP: no output device is listed on this machine\n");
        return testSummary("test_audio_refused_pick_app");
    }
    standin::reset();
    out.setStreamCallsForTest(&standin::table);
    CHECK(Access::openDefault(app));
    CHECK(out.streamAlive());
    const int channels = out.channels();
    CHECK(channels == 2);
    const int rowBefore = Access::row(app);

    // A device other than the default, so that the row the click moves is a different one.
    int picked = -1;
    int pickedRow = -1;
    for (int i = 0; i < static_cast<int>(devices.size()); ++i) {
        if (i != rowBefore) {
            picked = devices[static_cast<std::size_t>(i)].index;
            pickedRow = i;
            break;
        }
    }
    if (picked < 0) {
        picked = devices.front().index;
        pickedRow = 0;
        std::printf("note: one output only; the row cannot be seen to move\n");
    }

    // --- THE REFUSED PICK -------------------------------------------------------------------------
    standin::refuseDevice = picked;
    standin::calls.clear();
    CHECK(Access::pick(app, picked));
    CHECK(standin::at("open refused") >= 0);  // the device WAS asked
    CHECK(out.running());
    CHECK(out.streamAlive());
    for (const std::string& c : standin::calls) { CHECK(c == "open refused"); }  // nothing was ended
    CHECK(Access::row(app) == rowBefore);
    std::printf("note after the refused pick: \"%s\"\n", Access::note(app).c_str());
    CHECK(Access::note(app) == kRefusedNote);
    // The DSP keeps feeding the layout that is playing: mono into a stereo stream would be the wrong pitch.
    CHECK(Access::publishedChannels(app) == channels);
    CHECK(logLinesWith("audio: the chosen output was refused (host API ") == 1);
    CHECK(logLinesWith("error " + std::to_string(paInvalidSampleRate) + "); the previous output keeps playing") == 1);
    for (const cascade::sink::AudioDevice& d : devices) {
        if (d.name.size() < 4) { continue; }
        for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
            if (line.find("the chosen output was refused") != std::string::npos) { CHECK(line.find(d.name) == std::string::npos); }
        }
    }

    // ...and the watchdog has nothing to do: no restart, no `audio` word, no report.
    Access::watchdog(app);
    CHECK(Access::recoveries(app) == 0);
    CHECK(ledger->counts().count(audioWord) == 0);
    CHECK(logLinesWith("restarted by the watchdog") == 0);
    CHECK(Access::note(app) == kRefusedNote);

    // --- A PICK THAT WORKS takes the sentence down ------------------------------------------------
    standin::refuseDevice = -1;
    CHECK(Access::pick(app, picked));
    CHECK(out.streamAlive());
    CHECK(Access::row(app) == pickedRow);
    CHECK(Access::note(app).empty());

    // --- THE WATCHDOG STILL WORKS (the proof that the zero above was a real look) ------------------
    standin::streams.back()->dead = true;
    CHECK(!out.streamAlive());
    Access::watchdog(app);
    CHECK(out.streamAlive());
    CHECK(Access::recoveries(app) == 1);
    CHECK(ledger->counts().count(audioWord) == 1);

    // --- A REFUSAL WITH NOTHING PLAYING is still said as that -------------------------------------
    standin::streams.back()->dead = true;
    standin::refuseOpens = 2;  // stereo, then the mono fallback
    CHECK(Access::pick(app, picked));
    CHECK(!out.running());
    CHECK(Access::note(app).rfind("The sound stopped", 0) == 0);

    return testSummary("test_audio_refused_pick_app");
}
