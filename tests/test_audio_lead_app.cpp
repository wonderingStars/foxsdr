// THE AUDIO BUFFER THAT DEEPENS ITSELF, THROUGH THE REAL AppWindow (0.99.73).
//
// tests/test_audio_lead.cpp holds the policy as a table (sink::nextAudioLead),
// tests/test_audio_out.cpp the lead as the sink's callback honours it and
// tests/test_drift_matcher.cpp the matcher that steers to it. What only the
// application can show is the WIRING of the once-a-minute poll that closes a
// minute: that a minute of starved callbacks reaches the sink's lead, the log,
// the AUDIO card and Sinks rail sentence, the config and the health count; that
// a quarter hour of played, starvation-free minutes steps a raised lead back
// down, the remembered depth with it (0.99.83); that a depth restored at launch
// is said rather than silent; and that a minute that should change nothing
// changes nothing.
//
// THE FIELD REPORT (12CF, a Store user on 0.99.64, RSP1A at 2.048 MS/s, thirty
// plugins): 110 to 126 starved audio callbacks every minute at a fixed 120 ms
// lead, and a bigger buffer was the one thing that could help.
//
// HOW THE CONDITION IS MADE. The starved callbacks are REAL ones: the window's
// own sink, its stream closed so no device thread races the test for the ring,
// is primed to its lead and then asked for more than it holds, which is exactly
// what a callback that arrives before the producer does - one starved callback
// per round, counted by AudioOut::underruns() as always. Nothing is faked in the
// sink; what the test controls is only how many rounds a "minute" holds, by
// closing the minute itself (AppWindow::closeAudioMinute takes no clock) rather
// than waiting sixty seconds. That the frame loop's poll calls it, once a
// minute, is read off the source.
//
// Hermetic like test_diag_audio_app: no config file, the per-user directories in
// a scratch folder, telemetry pointed at a black hole.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/config.hpp"
#include "core/crash_handler.hpp"
#include "core/issue_report.hpp"
#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/patch_audio.hpp"
#include "core/telemetry.hpp"
#include "engine/engine.hpp"
#include "gui/app_window.hpp"
#include "test_host.hpp"
#include "pass_seam.hpp"
#include "sink/audio_out.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
namespace health = cascade::core::health;
using health::Counts;
using health::HealthLedger;

namespace {

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

fs::path g_scratch;

void isolate() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    g_scratch = fs::temp_directory_path() / ("foxsdr_audio_lead_app_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);
    const std::string s = g_scratch.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME",
                          "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, s);
    }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
}

std::string u8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::uint32_t countOf(const Counts& c, const std::string& token) {
    const auto it = c.find(token);
    return it == c.end() ? 0u : it->second;
}

// `text` without its comments: `//` to the end of the line and `/* ... */`. Good enough
// for the needles this test looks for, none of which sits after a string holding a `//`.
std::string stripComments(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        if (text.compare(i, 2, "//") == 0) {
            while (i < text.size() && text[i] != '\n') { ++i; }
        } else if (text.compare(i, 2, "/*") == 0) {
            const std::size_t close = text.find("*/", i + 2);
            i = close == std::string::npos ? text.size() : close + 2;
            out += ' ';
        } else {
            out += text[i++];
        }
    }
    return out;
}

// How many lines of the log contain `text`.
int logLinesWith(const std::string& text) {
    int n = 0;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(text) != std::string::npos) { ++n; }
    }
    return n;
}

// How many lines containing `text` come AFTER the newest line containing `marker` (the log is a ring of 256 lines: a count of the whole ring moves
// when old lines fall out of it, so a test that writes its own marker counts only what happened since).
int logLinesAfter(const std::string& marker, const std::string& text) {
    const std::vector<std::string> lines = cascade::core::DiagLog::instance().ringSnapshot();
    std::size_t from = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find(marker) != std::string::npos) { from = i + 1; }
    }
    int n = 0;
    for (std::size_t i = from; i < lines.size(); ++i) {
        if (lines[i].find(text) != std::string::npos) { ++n; }
    }
    return n;
}

// THE FEED ROW: how many `audiolead` issue reports are on disk in `dir` (the write is a worker's: wait for it first).
int audioleadReports(const fs::path& dir) {
    (void)cascade::core::issue::waitForWritesForTest(3000);
    int n = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string name = e.path().filename().string();
        if (name.rfind("issue-", 0) != 0) { continue; }
        if (readFile(e.path()).find("reason: issue: audiolead - ") != std::string::npos) { ++n; }
    }
    return n;
}

// A speaker on the patch page that is a sound device: its own buffer, its own
// count of starved callbacks, set by hand.
class FakeSpeaker final : public cascade::core::patch::AudioDest {
public:
    void write(const float*, std::size_t) override {}
    std::string describe() const override { return "fake speaker"; }
    std::string error() const override { return std::string(); }
    std::uint64_t starvedCallbacks() const override { return starved; }
    int leadMs() const override { return lead; }
    void setLeadMs(int ms) override { lead = ms; }
    std::uint64_t starved = 0;
    int lead = 120;
};

// A file: the defaults, no buffer of its own.
class FakeFile final : public cascade::core::patch::AudioDest {
public:
    void write(const float*, std::size_t) override {}
    std::string describe() const override { return "fake file"; }
    std::string error() const override { return std::string(); }
};

// A radio that is nothing but its kind (RateSupply): sections 14c and 14d read which line the engine holds its share against.
class KindSource final : public cascade::source::IqSource {
public:
    explicit KindSource(cascade::source::RateSupply k) : kind_(k) {}
    bool start() override { return true; }
    void stop() override {}
    bool running() const override { return true; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return 2000000.0; }
    cascade::source::RateSupply rateSupply() const override { return kind_; }
    bool setSampleRateHz(double) override { return false; }
    double centerFrequencyHz() const override { return 100.0e6; }
    bool setCenterFrequencyHz(double) override { return true; }
    std::size_t read(std::complex<float>*, std::size_t) override { return 0; }
    const char* name() const override { return "Kind test source"; }
    const char* lastError() const override { return ""; }

private:
    cascade::source::RateSupply kind_;
};

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    static void useSource(AppWindow& a, cascade::source::RateSupply k) {
        passseam::on(th::engine(a), [&] { th::engine(a).pipeline_.setSource(std::make_unique<KindSource>(k)); });
    }
    static void pollDsp(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).pollDspMinute(); }); }
    // EVERY READ AND WRITE OF THE ENGINE GOES THROUGH THE SEAM (tests/pass_seam.hpp), as tests/test_converter_app_paths.cpp does.
    static cascade::sink::AudioOut& audio(AppWindow& a) { return th::engine(a).pipeline_.audio(); }
    static void closeMinute(AppWindow& a, double sourceShare = -1.0) {
        passseam::on(th::engine(a), [&] { th::engine(a).closeAudioMinute(th::engine(a).pipeline_.audio().ringFrames(), sourceShare); });
    }
    static std::string healthNote(AppWindow& a) {
        return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).audioHealthNote_; });
    }
    static void setBuffer(AppWindow& a, int ms) { passseam::on(th::engine(a), [&] { th::engine(a).setAudioBufferMs(ms); }); }
    static cascade::core::PluginUse use(AppWindow& a, const cascade::core::LoadedPlugin& p, const std::string& playingKey = {}) {
        return passseam::read<cascade::core::PluginUse>(th::engine(a), [&] { return th::engine(a).pluginUseOf(p, playingKey, 0); });
    }
    static void lifecycle(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).updatePluginLifecycle(); }); }
    static void startReceiver(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).pipeline_.start(); }); }
    static void tune(AppWindow& a, double hz) { passseam::on(th::engine(a), [&] { th::engine(a).tuneAbsoluteHz(hz); }); }
    static double tunedHz(AppWindow& a) {
        return passseam::read<double>(th::engine(a), [&] { return th::engine(a).currentAbsoluteHz(); });
    }
    static int leadNow(AppWindow& a) {
        return passseam::read<int>(th::engine(a), [&] { return th::engine(a).audioLeadNowMs(); });
    }
    // The Sinks rail's note, as the window makes it: from the fact the engine publishes (fact.audio.leadNote), read through the window's
    // own session - with no frame, the engine publishes and the window looks first.
    static std::string notice(AppWindow& a) {
        passseam::on(th::engine(a), [&] { th::engine(a).publishReceiverState(); });
        a.refreshUiState();
        (void)a.railLists();
        return a.audioLeadNotice();
    }
    // The status the browser is served (/api/status) is composed from the published state: this is the number in it.
    static int statusLeadMs(AppWindow& a) {
        passseam::on(th::engine(a), [&] { th::engine(a).publishReceiverState(); });
        return th::engine(a).snapshot()->readFull()->state.app.audioLeadMs;
    }
    static cascade::core::AppConfig config(AppWindow& a) {
        passseam::on(th::engine(a), [&] { th::engine(a).publishConfig(); });
        return th::currentConfig(a);
    }
    static void restore(AppWindow& a, const cascade::core::AppConfig& c) { passseam::on(th::engine(a), [&] { th::applyConfig(a, c); }); }
    static void addSpeaker(AppWindow& a, cascade::core::patch::NodeId id,
                           std::shared_ptr<cascade::core::patch::AudioDest> d) {
        passseam::on(th::engine(a), [&] { th::engine(a).patchDests_.emplace_back(id, std::move(d)); });
    }
    // What a rescan (a store install's, a changed folder's) leaves for the minute
    // poll: the count that it BEGAN. The real rescanPlugins restarts the receiver
    // and reopens the sink, which would race this test's hand-driven callbacks, so
    // the section drives the mark and a source scan (9b) holds the real function to
    // the increment. (Master's pluginRescans_ is the engine's pluginScans_ here: the same
    // count, taken at the same place - the 0.99.104 merge.)
    static void noteRescan(AppWindow& a) { passseam::on(th::engine(a), [&] { ++th::engine(a).pluginScans_; }); }
    // A plugin WOKEN or stopped (the engine's pluginLifeEvents_, bumped where startPluginInstances / stopPluginEverywhere run): the other
    // plugin event of the digests' shared mask.
    static void noteWake(AppWindow& a) { passseam::on(th::engine(a), [&] { ++th::engine(a).pluginLifeEvents_; }); }
    // A stop that stopped something, as stopReceiver counts it (the real stop also
    // joins the pipeline's threads, which this harness never starts), the real
    // stopReceiver for the stop-of-a-stopped-receiver case, and the count itself.
    static void noteStop(AppWindow& a) { passseam::on(th::engine(a), [&] { ++th::engine(a).receiverStops_; }); }
    static void stopReal(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).stopReceiver("the test"); }); }
    static std::uint64_t stops(AppWindow& a) {
        return passseam::read<std::uint64_t>(th::engine(a), [&] { return th::engine(a).receiverStops_; });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

// ONE STARVED CALLBACK, the way the device makes it: prime the sink to its
// lead, drain exactly that, and ask for more than is left. Needs the stream
// closed (see the file header) so that nothing else reads the ring.
void starveOnce(cascade::sink::AudioOut& out) {
    const std::size_t chan = static_cast<std::size_t>(out.channels() == 2 ? 2 : 1);
    const std::size_t lead = out.leadFrames();
    std::vector<float> pad(lead * chan, 0.0f);
    CHECK(out.write(pad.data(), pad.size()) == pad.size());
    std::vector<float> dst(lead * chan);
    CHECK(cascade::sink::AudioOut::pullBlock(&out, dst.data(), lead) == pad.size());   // primed, empty
    const std::uint64_t before = out.underruns();
    std::vector<float> more(480 * chan);
    cascade::sink::AudioOut::pullBlock(&out, more.data(), 480);                        // nothing there
    CHECK(out.underruns() == before + 1);
    CHECK(!out.primed());
}

void starve(cascade::sink::AudioOut& out, int times) {
    for (int i = 0; i < times; ++i) { starveOnce(out); }
}

// A PLAYING sink, for the quiet minutes of the step-down (0.99.83): queue the
// current lead and let one callback cross the priming threshold. Afterwards
// primed() is true - the minute poll's test for "it played" - and nothing has
// starved. The ring keeps what was queued, so the minutes that follow stay
// primed without another callback.
void primeAndPlay(cascade::sink::AudioOut& out) {
    const std::size_t chan = static_cast<std::size_t>(out.channels() == 2 ? 2 : 1);
    const std::size_t lead = out.leadFrames();
    std::vector<float> pad(lead * chan, 0.0f);
    CHECK(out.write(pad.data(), pad.size()) == pad.size());
    std::vector<float> dst(480 * chan);
    CHECK(cascade::sink::AudioOut::pullBlock(&out, dst.data(), 480) == dst.size());
    CHECK(out.primed());
}

// Ends a quiet run the way the device does: play the ring dry, so that exactly
// one callback finds less than it asked for - one starved callback, and the
// sink unprimed. (The first pull may also apply a pending trim from a step
// down; that only shortens the drain.)
void playUntilStarved(cascade::sink::AudioOut& out) {
    const std::size_t chan = static_cast<std::size_t>(out.channels() == 2 ? 2 : 1);
    const std::uint64_t before = out.underruns();
    std::vector<float> dst(4800 * chan);
    for (int guard = 0; out.underruns() == before && guard < 4000; ++guard) {
        cascade::sink::AudioOut::pullBlock(&out, dst.data(), 4800);
    }
    CHECK(out.underruns() == before + 1);
    CHECK(!out.primed());
}

const char* kRaisedTo240By3 =
    "Audio buffer raised to 240 ms: this computer fell behind 3 times in the last minute.";

}  // namespace

int main() {
    isolate();

    // THE POLICY AS A TABLE: which raise is worth a feed report (sink::audioLeadRaiseWorthAReport).
    {
        using cascade::sink::audioLeadRaiseWorthAReport;
        CHECK(!audioLeadRaiseWorthAReport(240, false));   // the first rung alone: handled, nothing more to say
        CHECK(audioLeadRaiseWorthAReport(240, true));     // ...unless the ring lost a hearable share meanwhile
        CHECK(audioLeadRaiseWorthAReport(480, false));    // a second step: the deeper buffer did not stop it
        CHECK(audioLeadRaiseWorthAReport(960, false));    // the deepest
    }

    // A manual tune must give an AUTO audio-output decoder an independent wake
    // signal before it has an instance to report as the playing plugin.
    // (RESTORED from master, stub campaign B2: the plugin run modes are the ENGINE's now - Engine::pluginUseOf / updatePluginLifecycle -
    // and the block reaches them through the seam, on the pass's own thread. The block itself is master's, line for line.)
    {
        th::TestWindow app;
        cascade::core::LoadedPlugin p;
        p.path = "audio-probe.dll";
        CascadeAudioOutApi audioApi{};
        p.audioOut = &audioApi;
        CHECK(!Access::use(app, p).playingAudio);
        Access::startReceiver(app);
        Access::tune(app, Access::tunedHz(app) + 1000.0);
        CHECK(Access::use(app, p).playingAudio);
        Access::lifecycle(app);  // consume the one-shot tune signal
        CHECK(!Access::use(app, p).playingAudio);
        CHECK(Access::use(app, p, cascade::core::pluginKey(p)).playingAudio);
    }

    // The ledger the window counts into, armed with a file of its own, so that
    // "the next usage record" can be read the way the next start-up reads it.
    const std::string installId = cascade::core::newInstallId();
    const fs::path ledgerDir = g_scratch / "ledger";
    std::error_code ec;
    fs::create_directories(ledgerDir, ec);
    const std::string ledgerFile = HealthLedger::pathIn(u8(ledgerDir));
    auto ledger = health::globalLedger();
    ledger->reset();
    ledger->arm(ledgerFile, installId, false);

    // CAPTURE ON, so a raise that files the `audiolead` report writes a file this test can count (core/issue_report.hpp: capture off files nothing).
    const fs::path reports = g_scratch / "reports";
    fs::create_directories(reports, ec);
    {
        cascade::core::CrashHandlerConfig on;
        on.crashDir = reports.string();
        on.enabled = true;
        on.minidump = false;
        on.exitAfterReport = false;
        cascade::core::installCrashHandlers(on);
        CHECK(!cascade::core::activeCrashDir().empty());
        cascade::core::issue::resetIssueReportsForTest();
    }

    {
        th::TestWindow app;
        cascade::sink::AudioOut& out = Access::audio(app);
        out.close();   // no device thread may read the ring while the test makes callbacks

        // --- 1. A NEW WINDOW: 120 ms, AUTOMATIC, nothing to say --------------------
        CHECK(Access::leadNow(app) == 120);
        CHECK(out.leadFrames() == 5760u);
        CHECK(out.targetFrames() == 7680u);
        CHECK(Access::notice(app).empty());
        CHECK(Access::config(app).audioBufferMs == 0);
        CHECK(Access::statusLeadMs(app) == 120);        // /api/status says so too

        // --- 2. TWO STARVED CALLBACKS IN A MINUTE: nothing happens -------------------
        starve(out, 2);
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 120);
        CHECK(Access::notice(app).empty());
        CHECK(logLinesWith("audio: buffer raised") == 0);
        CHECK(countOf(ledger->counts(), "recovered.audiolead") == 0);
        // (the digest line that was always written is still written)
        CHECK(logLinesWith("audio: 2 starved callbacks in the last minute") == 1);

        // --- 3. THREE: THE BUFFER DEEPENS TO 240 ms ----------------------------------
        starve(out, 3);
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 240);
        CHECK(out.leadFrames() == 11520u);
        CHECK(out.targetFrames() == 11520u + 1920u);          // the matcher steers to 280 ms
        // THE SENTENCE the AUDIO card and the Sinks rail print, from one place.
        std::printf("notice: \"%s\"\n", Access::notice(app).c_str());
        CHECK(Access::notice(app) == kRaisedTo240By3);
        // THE LOG LINE, once.
        CHECK(logLinesWith("audio: buffer raised to 240 ms after 3 starved callbacks in a minute") == 1);
        // THE HEALTH COUNT, once a session, in the ledger.
        CHECK(countOf(ledger->counts(), "recovered.audiolead") == 1);
        // THE FIRST STEP ALONE IS NOT A FAULT REPORT (0.99.118 fix, field group 25B7DE2F: 96 of 100 kept reports were only this step, and about half of
        // them had under 0.1% ring loss): the program deepened its buffer and the machine then ran. The count above and the log line stand.
        CHECK(audioleadReports(reports) == 0);
        // THE CONFIG: AUTOMATIC stays AUTOMATIC. A raise is the session's, not a choice
        // the person made - saving 240 would turn a machine that fell behind once into a
        // machine that is told it asked for 240 ms for good.
        CHECK(Access::config(app).audioBufferMs == 0);
        // ...BUT THE DEPTH IT REACHED IS REMEMBERED, under a key of its own, for the next launch (a
        // computer that fell behind this often is slow every time).
        CHECK(Access::config(app).audioBufferAutoMs == 240);
        CHECK(Access::statusLeadMs(app) == 240);        // the browser's number moved with it

        // --- 4. THE NEXT BAD MINUTE: 480 ms; the sentence is the latest ---------------
        starve(out, 5);
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 480);
        CHECK(Access::notice(app) ==
              "Audio buffer raised to 480 ms: this computer fell behind 5 times in the last minute.");
        CHECK(logLinesWith("audio: buffer raised to 480 ms after 5 starved callbacks in a minute") == 1);
        CHECK(countOf(ledger->counts(), "recovered.audiolead") == 1);   // once a session
        CHECK(Access::config(app).audioBufferAutoMs == 480);            // the latest depth is the one kept
        // THE SECOND STEP - the machine fell behind again at the deeper buffer - IS the report, once.
        CHECK(audioleadReports(reports) == 1);

        // --- 5. A QUIET MINUTE OR TWO DOES NOTHING (the way down needs fifteen, 6b) -----
        Access::closeMinute(app);
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 480);
        CHECK(Access::notice(app) ==
              "Audio buffer raised to 480 ms: this computer fell behind 5 times in the last minute.");

        // --- 6. THE CEILING --------------------------------------------------------------
        starve(out, 4);
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 960);
        CHECK(out.leadFrames() == 46080u);
        CHECK(logLinesWith("audio: buffer raised to 960 ms after 4 starved callbacks in a minute") == 1);
        starve(out, 50);
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 960);                       // never above 960 ms
        CHECK(logLinesWith("audio: buffer raised to") == 3);      // and no fourth line
        CHECK(Access::config(app).audioBufferMs == 0);
        CHECK(Access::config(app).audioBufferAutoMs == 960);      // the ceiling is what is kept

        // --- 6b. THE WAY BACK DOWN (0.99.83): a quarter hour of PLAYED quiet minutes ------
        // An IDLE sink earns nothing: the last starve left it unprimed, and however many
        // minutes close like that, 960 ms stays - a machine that is not playing proves
        // nothing about whether it keeps up.
        for (int m = 0; m < 15; ++m) { Access::closeMinute(app); }
        CHECK(Access::leadNow(app) == 960);
        CHECK(Access::config(app).audioBufferAutoMs == 960);
        // Playing, fourteen quiet minutes are not enough...
        primeAndPlay(out);
        for (int m = 0; m < 14; ++m) { Access::closeMinute(app); }
        CHECK(Access::leadNow(app) == 960);
        CHECK(logLinesWith("audio: buffer lowered to") == 0);
        // ...and the fifteenth steps down ONE rung - the remembered depth with it, the
        // sentence and the log line saying so, and no health count (coming down is not
        // a recovery).
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 480);
        CHECK(out.leadFrames() == 23040u);
        CHECK(Access::config(app).audioBufferAutoMs == 480);
        std::printf("notice: \"%s\"\n", Access::notice(app).c_str());
        CHECK(Access::notice(app) == "Audio buffer lowered to 480 ms after 15 quiet minutes.");
        CHECK(logLinesWith("audio: buffer lowered to 480 ms after 15 quiet minutes") == 1);
        CHECK(countOf(ledger->counts(), "recovered.audiolead") == 1);
        // A STARVED CALLBACK BREAKS THE RUN: ten quiet minutes, one bad one (a single
        // starved callback - a stutter, not a raise), and the fourteen that follow are a
        // fresh run, one minute short of a step.
        for (int m = 0; m < 10; ++m) { Access::closeMinute(app); }
        playUntilStarved(out);
        Access::closeMinute(app);                                 // the bad minute: resets, nothing steps
        CHECK(Access::leadNow(app) == 480);
        primeAndPlay(out);
        for (int m = 0; m < 14; ++m) { Access::closeMinute(app); }
        CHECK(Access::leadNow(app) == 480);                       // 10 + 14 straddling a starve: no step
        // The fifteenth of the unbroken run steps to 240, and a quarter hour later the
        // lead is back at the 120 ms start - where there is nothing left to remember.
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 240);
        CHECK(Access::config(app).audioBufferAutoMs == 240);
        for (int m = 0; m < 15; ++m) { Access::closeMinute(app); }
        CHECK(Access::leadNow(app) == 120);
        CHECK(Access::notice(app) == "Audio buffer lowered to 120 ms after 15 quiet minutes.");
        CHECK(Access::config(app).audioBufferAutoMs == 0);        // 120 is the start: no memory
        // The floor holds, however quiet.
        for (int m = 0; m < 20; ++m) { Access::closeMinute(app); }
        CHECK(Access::leadNow(app) == 120);
        // AND A STEP DOWN THAT WAS WRONG IS CAUGHT WITHIN A MINUTE: the next bad minute
        // raises again, exactly as it always did.
        playUntilStarved(out);
        Access::closeMinute(app);                                 // one starved callback: not a raise
        CHECK(Access::leadNow(app) == 120);
        starve(out, 3);
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 240);
        CHECK(Access::notice(app) == kRaisedTo240By3);
        CHECK(Access::config(app).audioBufferAutoMs == 240);

        // --- 7. THE PERSON SETS IT: a FIXED buffer is the lead at once, never steps -----------
        Access::setBuffer(app, 240);
        CHECK(Access::leadNow(app) == 240);
        CHECK(out.leadFrames() == 11520u);
        CHECK(Access::config(app).audioBufferMs == 240);          // the config value
        // A FIXED VALUE LEAVES THE REMEMBERED DEPTH ALONE (it is kept for the file and ignored while
        // the fixed value is in force) ...
        CHECK(Access::config(app).audioBufferAutoMs == 240);
        CHECK(Access::notice(app).empty());                       // the notice was about automatic mode
        const int linesBefore = logLinesWith("audio: buffer raised to");
        starve(out, 30);
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 240);                       // a fixed value never steps
        CHECK(Access::notice(app).empty());
        CHECK(logLinesWith("audio: buffer raised to") == linesBefore);
        // 120 is a fixed setting too, and does not climb.
        Access::setBuffer(app, 120);
        CHECK(Access::leadNow(app) == 120);
        CHECK(Access::config(app).audioBufferMs == 120);
        starve(out, 30);
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 120);

        // --- 8. BACK TO AUTOMATIC starts again from 120 ms and may deepen again -----------------
        Access::setBuffer(app, 960);
        CHECK(Access::leadNow(app) == 960);
        Access::setBuffer(app, 0);
        CHECK(Access::leadNow(app) == 120);
        CHECK(Access::config(app).audioBufferMs == 0);
        // ...AND CHOOSING AUTOMATIC BY HAND FORGETS THE REMEMBERED DEPTH: the person asked for a fresh
        // start, and a depth an earlier raise had left in the file must not outlive that.
        CHECK(Access::config(app).audioBufferAutoMs == 0);
        CHECK(Access::notice(app).empty());
        starve(out, 3);
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 240);
        CHECK(Access::notice(app) == kRaisedTo240By3);
        CHECK(Access::config(app).audioBufferAutoMs == 240);      // and it remembers again from there

        // --- 9. THE PATCH PAGE'S SPEAKERS get the same, each on its own count ----------------------
        {
            auto speaker = std::make_shared<FakeSpeaker>();
            auto file = std::make_shared<FakeFile>();
            Access::setBuffer(app, 0);                            // automatic, 120 ms
            Access::addSpeaker(app, 7, speaker);
            Access::addSpeaker(app, 8, file);
            Access::closeMinute(app);                             // the baseline minute: nothing starved
            CHECK(speaker->lead == 120);
            speaker->starved += 2;                                // two in the next minute: nothing
            Access::closeMinute(app);
            CHECK(speaker->lead == 120);
            speaker->starved += 4;                                // four: one rung
            Access::closeMinute(app);
            CHECK(speaker->lead == 240);
            CHECK(logLinesWith("audio: buffer raised to 240 ms after 4 starved callbacks in a minute "
                               "(patch speaker)") == 1);
            Access::closeMinute(app);                             // quiet: stays
            CHECK(speaker->lead == 240);
            // THE SPEAKER COMES BACK DOWN TOO (0.99.83), on a quiet run of its
            // own (a dest has no primed() to consult, so its quiet minute is
            // just "starved nobody"): the minute above was the first, thirteen
            // more are not enough, the fifteenth steps it down a rung.
            for (int m = 0; m < 13; ++m) { Access::closeMinute(app); }
            CHECK(speaker->lead == 240);
            Access::closeMinute(app);
            CHECK(speaker->lead == 120);
            CHECK(logLinesWith("audio: buffer lowered to 120 ms after 15 quiet minutes "
                               "(patch speaker)") == 1);
            // A fixed setting is the speaker's too, and a file has no buffer to move.
            Access::setBuffer(app, 480);
            CHECK(speaker->lead == 480);
            speaker->starved += 50;
            Access::closeMinute(app);
            CHECK(speaker->lead == 480);
            Access::setBuffer(app, 0);
            CHECK(speaker->lead == 120);
            CHECK(file->leadMs() == 0);
            CHECK(file->starvedCallbacks() == 0u);

            // --- 9b. A MINUTE THAT RELOADED PLUGINS IS NOT JUDGED (0.99.102) --------------------
            // The 2026-10-29 field report: a user installing plugins from the store -
            // nine rescans in a minute, 27 starved callbacks from those deliberate
            // stalls of the window's thread - and the buffer raised to 960 ms, a
            // second of latency the machine had not earned. A minute in which a
            // rescan began steps nothing, for the receiver's sink or a speaker's,
            // counts nothing, and says why; the quiet run neither grows nor resets.
            CHECK(Access::leadNow(app) == 120);
            const int raisedBefore = logLinesWith("audio: buffer raised to");
            Access::noteRescan(app);                  // a store install's rescan began
            starve(out, 5);                           // the stall's own starvation
            speaker->starved += 50;                   // and the speaker's
            Access::closeMinute(app);
            CHECK(Access::leadNow(app) == 120);       // no raise for the receiver...
            CHECK(speaker->lead == 120);              // ...or the speaker
            CHECK(Access::config(app).audioBufferAutoMs == 0);   // nothing remembered
            CHECK(logLinesWith("audio: buffer raised to") == raisedBefore);
            CHECK(logLinesWith("audio: buffer kept at 120 ms - the starved callbacks came "
                               "in a minute that reloaded plugins") == 1);
            // And the minute is NEUTRAL to the quiet run: ten quiet minutes, a
            // reloading minute that starved (which used to reset the run - and
            // raise), then the five that complete the quarter hour step the
            // lead down exactly as if the reload had not happened.
            starve(out, 3);
            Access::closeMinute(app);                 // a real bad minute still raises
            CHECK(Access::leadNow(app) == 240);
            primeAndPlay(out);
            for (int m = 0; m < 10; ++m) { Access::closeMinute(app); }
            CHECK(Access::leadNow(app) == 240);       // ten quiet minutes: not enough
            Access::noteRescan(app);
            playUntilStarved(out);                    // the quiet run's priming fill is still
                                                      // queued: play it dry (its one starved
                                                      // callback lands in the reloading minute)
            starve(out, 2);
            Access::closeMinute(app);                 // the reloading minute: sits out
            CHECK(Access::leadNow(app) == 240);
            primeAndPlay(out);                        // the starve left the sink unprimed
            for (int m = 0; m < 5; ++m) { Access::closeMinute(app); }
            CHECK(Access::leadNow(app) == 120);       // 10 + 5 quiet: the step comes on time
            CHECK(Access::notice(app) == "Audio buffer lowered to 120 ms after 15 quiet minutes.");

            // CODE, NOT A PROMISE (the section-12 pattern): the mark the seam above
            // drives is really fed by rescanPlugins - counted before any work, early
            // return included - and really consumed at the end of the first load, so
            // the session's first minute is still judged. (The engine's, since the
            // extraction: src/engine/engine.cpp, read as LF whatever the checkout's
            // line ends are; master read AppWindow::rescanPlugins and the constructor.)
            std::string src = stripComments(
                readFile(fs::path(CASCADE_SOURCE_DIR) / "src" / "engine" / "engine.cpp"));
            src.erase(std::remove(src.begin(), src.end(), '\r'), src.end());
            const std::size_t fn = src.find("void Engine::rescanPlugins()");
            CHECK(fn != std::string::npos);
            const std::size_t bump = src.find("++pluginScans_;", fn);
            const std::size_t firstReturn = src.find("return", fn);
            CHECK(bump != std::string::npos);
            CHECK(firstReturn == std::string::npos || bump < firstReturn);
            const std::size_t first = src.find("void Engine::initialise()");
            CHECK(first != std::string::npos);
            CHECK(src.find("audioRescansAtLogStart_ = pluginScans_;", first) != std::string::npos);
            // ...and the minute reads the same counter against the same mark.
            const std::size_t minuteFn = src.find("void Engine::closeAudioMinute(");
            CHECK(minuteFn != std::string::npos &&
                  src.find("pluginScans_ != rx().audioRescansAtLogStart_", minuteFn) != std::string::npos);

            // --- 9c. A USER'S STOP IS NOT THE MACHINE FALLING BEHIND (0.99.102) ----------------
            // The same day's feed: a Store install raised its buffer to 240 ms after
            // three STOP presses in one minute - each stop of a running receiver
            // starves the sink's last callback once, and three met the threshold by
            // themselves. One starved callback per stop is discounted from the raise.
            playUntilStarved(out);                    // the quiet run's fill, played dry...
            Access::closeMinute(app);                 // ...and its one starved callback closed out
            CHECK(Access::leadNow(app) == 120);
            const int raisedBeforeStops = logLinesWith("audio: buffer raised to");
            for (int s = 0; s < 3; ++s) { Access::noteStop(app); }
            starve(out, 3);                           // exactly the three the stops cost
            Access::closeMinute(app);
            CHECK(Access::leadNow(app) == 120);       // not a raise
            CHECK(logLinesWith("audio: buffer raised to") == raisedBeforeStops);
            CHECK(logLinesWith("audio: buffer kept at 120 ms - 3 of the 3 starved callbacks "
                               "came with receiver stops") == 1);
            // Starvation BEYOND the stops counts in full: one stop, four starved, is
            // three of the machine's own - a raise, and the sentence says three.
            Access::noteStop(app);
            starve(out, 4);
            Access::closeMinute(app);
            CHECK(Access::leadNow(app) == 240);
            CHECK(logLinesWith("audio: buffer raised to") == raisedBeforeStops + 1);
            CHECK(Access::notice(app) == kRaisedTo240By3);
            // A stop of a receiver that was not running stops nothing and starves
            // nobody, so it is not counted (it would hide a real starved callback).
            const std::uint64_t stopsBefore = Access::stops(app);
            Access::stopReal(app);
            CHECK(Access::stops(app) == stopsBefore);
            CHECK(logLinesWith("receiver: stop requested by the test; the receiver was not running") == 1);
            // CODE, NOT A PROMISE: the real stop counts, guarded by `running`.
            const std::size_t stopFn = src.find("void Engine::stopReceiver(const char* who)");
            CHECK(stopFn != std::string::npos);
            const std::size_t stopEnd = src.find("\n}", stopFn);
            CHECK(stopEnd != std::string::npos);
            if (stopFn != std::string::npos && stopEnd != std::string::npos) {
                const std::string body = src.substr(stopFn, stopEnd - stopFn);
                CHECK(body.find("if (running) { ++rx().receiverStops_; }") != std::string::npos);
            }

        // --- 9c2. NO NEW EXCUSES (review of 70d16f00, findings 3 and 8; deliberate decision of the review) ------------------------------------------
        // The first version of this branch discounted three more events (a source switch, a live rate change, a plugin wake or stop) and skipped
        // the minute that held one unless it was the third loss minute in a row. That hid real starvation, so it is gone: the audio digest judges
        // exactly as it did at a5607a87 - a rescan minute is skipped, receiver stops and output opens are discounted one callback each, and
        // nothing else. A plugin WAKE (the engine's own counter, as the rescan is bumped above) is therefore no excuse: five starved callbacks in
        // a minute that held one raise the lead at once. Break-it: put the event discount back and the first CHECK below is RED.
        {
            Access::closeMinute(app);                                 // a clean minute
            const int leadBefore = Access::leadNow(app);
            const int raisedBefore = logLinesWith("audio: buffer raised to");
            Access::noteWake(app);
            starve(out, 5);
            Access::closeMinute(app);
            CHECK(Access::leadNow(app) > leadBefore);                 // judged, whatever else the minute held
            CHECK(logLinesWith("audio: buffer raised to") == raisedBefore + 1);
            CHECK(logLinesWith("deliberate events") == 0);            // and no sentence about an excused minute exists any more
            Access::closeMinute(app);
        }
        }
    }

    // --- 9d. THE DISCOUNTED MINUTES COUNT NO HEALTH WORD (the 0.99.104 merge: bde914f6's and 8c0a4f41's discounts against the ledger) -------------
    // `recovered.audiolead` is once a session, so a ledger that has already counted it (section 3 did) cannot show that a minute did not: this block
    // starts the ledger afresh (the same file: sections 10 and 11 read it after this) and builds a window of its own. A minute whose starved callbacks
    // are all the user's own stops, and a minute that reloaded plugins, neither deepen the buffer nor remember a depth nor count the word; the first
    // minute that really is behind does, once. (It is the health count that decides what the feed and the usage record say, which is why the
    // discounts are held against it and not only against the log line.)
    {
        ledger->reset();
        ledger->arm(ledgerFile, installId, false);
        CHECK(countOf(ledger->counts(), "recovered.audiolead") == 0);
        th::TestWindow fresh;
        cascade::sink::AudioOut& out = Access::audio(fresh);
        out.close();   // no device thread may read the ring while the test makes callbacks
        CHECK(Access::leadNow(fresh) == 120);
        for (int s = 0; s < 3; ++s) { Access::noteStop(fresh); }
        starve(out, 3);                                            // exactly the three the stops cost
        Access::closeMinute(fresh);
        CHECK(Access::leadNow(fresh) == 120);
        CHECK(countOf(ledger->counts(), "recovered.audiolead") == 0);
        CHECK(Access::config(fresh).audioBufferAutoMs == 0);
        Access::noteRescan(fresh);                                 // a store install's rescan began
        starve(out, 5);                                            // the stall's own starvation
        Access::closeMinute(fresh);
        CHECK(Access::leadNow(fresh) == 120);
        CHECK(countOf(ledger->counts(), "recovered.audiolead") == 0);
        CHECK(Access::config(fresh).audioBufferAutoMs == 0);
        starve(out, 3);                                            // a minute that really is behind
        Access::closeMinute(fresh);
        CHECK(Access::leadNow(fresh) == 240);
        CHECK(countOf(ledger->counts(), "recovered.audiolead") == 1);
    }

    // --- 9e. A RE-OPENED OUTPUT IS NOT THE MACHINE FALLING BEHIND (field report 25B7DE2F, 0.99.109) ----------------
    // The 09:01 report: eight "audio: output opened" lines in 40 s (a user switching between MME, WASAPI and several devices), then "4 starved
    // callbacks in the last minute" and a raise. Each successful open of the sink starts a stream whose first callbacks find an empty ring; the stop
    // discount covers receiver stops only. One starved callback per open is discounted the same way: never below zero, so starvation beyond the opens
    // counts in full, and a minute with no opens is judged exactly as before.
    {
        th::TestWindow reopened;
        cascade::sink::AudioOut& out = Access::audio(reopened);
        out.close();   // no device thread may read the ring while the test makes callbacks
        CHECK(Access::leadNow(reopened) == 120);
        // Four opens, four starved callbacks: not a raise, and the line says why.
        const int raisedBefore = logLinesWith("audio: buffer raised to");
        for (int o = 0; o < 4; ++o) { out.noteOpenForTest(); }
        starve(out, 4);
        Access::closeMinute(reopened);
        CHECK(Access::leadNow(reopened) == 120);
        CHECK(logLinesWith("audio: buffer raised to") == raisedBefore);
        CHECK(logLinesWith("audio: buffer kept at 120 ms - 4 of the 4 starved callbacks "
                           "came with receiver stops or output opens") == 1);
        // The discount is spent with its minute: the next minute's four starved callbacks, with no open in it, are the machine's own.
        starve(out, 4);
        Access::closeMinute(reopened);
        CHECK(Access::leadNow(reopened) == 240);
        CHECK(logLinesWith("audio: buffer raised to") == raisedBefore + 1);
    }
    {
        // Starvation BEYOND the opens counts in full: two opens, five starved is three of the machine's own. (One window at a time.)
        th::TestWindow beyond;
        cascade::sink::AudioOut& out2 = Access::audio(beyond);
        out2.close();
        for (int o = 0; o < 2; ++o) { out2.noteOpenForTest(); }
        starve(out2, 5);
        Access::closeMinute(beyond);
        CHECK(Access::leadNow(beyond) == 240);
        // CODE, NOT A PROMISE: a successful open() is what counts, and the mark is taken at the end of initialise.
        std::string audioSrc = stripComments(
            readFile(fs::path(CASCADE_SOURCE_DIR) / "src" / "sink" / "audio_out.cpp"));
        audioSrc.erase(std::remove(audioSrc.begin(), audioSrc.end(), '\r'), audioSrc.end());
        CHECK(audioSrc.find("if (ok) { opens_.fetch_add(1, std::memory_order_relaxed); }") != std::string::npos);
    }

    // --- 10. THE SAVED SETTING comes back: a fixed one is applied at start-up -----------------------
    // (A second window, after the first is gone: one at a time, as the application has it.)
    {
        cascade::core::AppConfig cfg;
        cfg.audioBufferMs = 480;
        th::TestWindow second;
        Access::audio(second).close();
        Access::restore(second, cfg);
        CHECK(Access::leadNow(second) == 480);
        CHECK(Access::config(second).audioBufferMs == 480);
        // A file that names AUTOMATIC puts the 120 ms start back, once...
        cascade::core::AppConfig automatic;
        Access::restore(second, automatic);                       // 480 -> automatic: back to 120
        CHECK(Access::leadNow(second) == 120);
        starve(Access::audio(second), 3);
        Access::closeMinute(second);
        CHECK(Access::leadNow(second) == 240);
        // ...and a restore that changes nothing changes nothing: automatic -> automatic
        // does not undo what the session had to do.
        Access::restore(second, automatic);
        CHECK(Access::leadNow(second) == 240);
    }

    // --- 10b. THE DEPTH AUTOMATIC REACHED COMES BACK (audioBufferAutoMs, 0.99.73 follow-up) ---------
    //
    // A computer that fell behind is slow at every launch; an AUTOMATIC session starts at the depth the
    // last one had to reach instead of paying the same bad minutes again. (One window at a time.)
    {
        cascade::core::AppConfig remembered;
        remembered.audioBufferAutoMs = 480;
        th::TestWindow third;
        Access::audio(third).close();
        CHECK(Access::leadNow(third) == 120);                      // before the file is applied: the default
        const int raisedLinesBefore = logLinesWith("audio: buffer raised");
        Access::restore(third, remembered);
        // AUTOMATIC STARTS AT THE REMEMBERED DEPTH: the lead, and the matcher's target with it.
        CHECK(Access::leadNow(third) == 480);
        CHECK(Access::audio(third).leadFrames() == 23040u);
        CHECK(Access::audio(third).targetFrames() == 23040u + 1920u);
        CHECK(Access::config(third).audioBufferMs == 0);           // still AUTOMATIC: nothing was chosen
        CHECK(Access::config(third).audioBufferAutoMs == 480);     // and the memory is carried forward
        // A restored depth is not a raise - no "raised" line, no health count - but since
        // 0.99.83 it is SAID (the Milan report on 0.99.81: a silently restored 960 ms read
        // as "the audio is a second behind for no reason"): its own sentence on the card
        // and in the Sinks rail, and its own log line, so a report can tell a restored
        // deep lead from a fresh 120 ms start.
        std::printf("notice: \"%s\"\n", Access::notice(third).c_str());
        CHECK(Access::notice(third) ==
              "Audio buffer restored to 480 ms: the depth this computer needed when it last ran.");
        CHECK(logLinesWith("audio: buffer restored to 480 ms") == 1);
        CHECK(logLinesWith("audio: buffer raised") == raisedLinesBefore);
        CHECK(Access::statusLeadMs(third) == 480);
        // From there it can still deepen, and what it keeps is the new depth.
        starve(Access::audio(third), 3);
        Access::closeMinute(third);
        CHECK(Access::leadNow(third) == 960);
        CHECK(Access::config(third).audioBufferAutoMs == 960);
        // A restore that names a SHALLOWER depth than the session already has leaves the session
        // alone - the lead, and the sentence, which is still about the session's own raise.
        Access::restore(third, remembered);
        CHECK(Access::leadNow(third) == 960);
        CHECK(Access::config(third).audioBufferAutoMs == 960);
        CHECK(Access::notice(third) ==
              "Audio buffer raised to 960 ms: this computer fell behind 3 times in the last minute.");
        CHECK(logLinesWith("audio: buffer restored to") == 1);     // no second line either
    }
    {
        // A FIXED SETTING IGNORES IT, and keeps it for the file.
        cascade::core::AppConfig fixedAndRemembered;
        fixedAndRemembered.audioBufferMs = 240;
        fixedAndRemembered.audioBufferAutoMs = 960;
        th::TestWindow fixed;
        Access::audio(fixed).close();
        Access::restore(fixed, fixedAndRemembered);
        CHECK(Access::leadNow(fixed) == 240);
        CHECK(Access::config(fixed).audioBufferMs == 240);
        CHECK(Access::config(fixed).audioBufferAutoMs == 960);
        starve(Access::audio(fixed), 30);
        Access::closeMinute(fixed);
        CHECK(Access::leadNow(fixed) == 240);                      // a fixed value never steps
        CHECK(Access::config(fixed).audioBufferAutoMs == 960);     // and the memory is not overwritten
        CHECK(Access::notice(fixed).empty());                      // nothing was restored: nothing to say
    }
    {
        // NEVER LOWER THAN 120, NEVER ABOVE 960: a value the file should not hold is not applied.
        // (The loader repairs these to 0 before they get here; the window does not rely on it.)
        for (const int bad : {1, 100, 300, 5000, -480}) {
            cascade::core::AppConfig junk;
            junk.audioBufferAutoMs = bad;
            th::TestWindow w;
            Access::audio(w).close();
            Access::restore(w, junk);
            CHECK(Access::leadNow(w) == 120);
            CHECK(Access::config(w).audioBufferAutoMs == 0);
        }
        cascade::core::AppConfig floorOnly;
        floorOnly.audioBufferAutoMs = 120;
        th::TestWindow w2;
        Access::audio(w2).close();
        Access::restore(w2, floorOnly);
        CHECK(Access::leadNow(w2) == 120);                         // 120 is the start already
        CHECK(Access::config(w2).audioBufferAutoMs == 120);
        CHECK(Access::notice(w2).empty());                         // a 120 ms start needs no sentence
    }
    {
        // CHOOSING AUTOMATIC BY HAND resets it to 120 and FORGETS the memory - the person's own choice.
        cascade::core::AppConfig remembered;
        remembered.audioBufferAutoMs = 480;
        th::TestWindow hand;
        Access::audio(hand).close();
        Access::restore(hand, remembered);
        CHECK(Access::leadNow(hand) == 480);
        Access::setBuffer(hand, 240);                              // a fixed value: remembered but ignored
        CHECK(Access::leadNow(hand) == 240);
        CHECK(Access::notice(hand).empty());                       // the restored sentence goes with it
        CHECK(Access::config(hand).audioBufferAutoMs == 480);
        Access::setBuffer(hand, 0);                                // back to AUTOMATIC, by hand
        CHECK(Access::leadNow(hand) == 120);
        CHECK(Access::config(hand).audioBufferAutoMs == 0);
    }

    // A shorter setting must shed audio queued under the old 960 ms lead. The
    // stream is closed so the test can drive the same callback code directly;
    // the setting thread must leave the ring for that callback to consume.
    {
        th::TestWindow app;
        cascade::sink::AudioOut& out = Access::audio(app);
        out.close();
        Access::setBuffer(app, 960);
        const std::size_t channels = static_cast<std::size_t>(out.channels());
        std::vector<float> oldAudio(cascade::sink::audioLeadFrames(960) * channels, 0.25f);
        CHECK(out.write(oldAudio.data(), oldAudio.size()) == oldAudio.size());
        CHECK(out.ringFrames() >= oldAudio.size() / channels);
        Access::setBuffer(app, 120);
        CHECK(Access::leadNow(app) == 120);
        CHECK(out.ringFrames() >= oldAudio.size() / channels);  // queued until the callback
        std::vector<float> heard(480 * channels);
        CHECK(cascade::sink::AudioOut::pullBlock(&out, heard.data(), 480) == heard.size());
        CHECK(out.ringFrames() <= out.targetFrames());
        CHECK(out.primed());  // the retained 120 ms lead is ready to play
    }

    // --- 11. THE NEXT USAGE RECORD carries it ------------------------------------------------------
    // This session counted `recovered.audiolead` into the ledger's FILE, where the next
    // start-up finds it as an earlier session's and puts it in the record it sends.
    ledger->flush();
    Counts onDisk;
    CHECK(HealthLedger::parseFileText(readFile(ledgerFile), installId, onDisk));
    std::printf("health: the ledger's file holds %s\n", health::encode(onDisk).c_str());
    CHECK(countOf(onDisk, "recovered.audiolead") == 1);
    {
        auto next = std::make_shared<HealthLedger>();
        next->arm(ledgerFile, installId, true);                   // the next launch
        CHECK(countOf(next->priorCounts(), "recovered.audiolead") == 1);
        const std::string pending = "{\"id\":\"" + installId + "\",\"v\":\"0.99.73\"}";
        std::string json;
        std::uint64_t carriedStalls = 0;
        Counts carried;
        cascade::core::StallLedger stalls;
        CHECK(cascade::core::prepareStartupRecord("", pending, stalls, *next, json, carriedStalls,
                                                  carried));
        const std::string text = nlohmann::json::parse(json)["health"].get<std::string>();
        std::printf("health: the next usage record carries \"%s\"\n", text.c_str());
        CHECK(text.find("recovered.audiolead=1") != std::string::npos);
        CHECK(health::validToken("recovered.audiolead"));
    }

    // --- 12. THE FRAME LOOP'S POLL CLOSES A MINUTE once a minute, and the card and the rail
    // print the one sentence. Read off the source: drawing needs a window.
    {
        // CODE, NOT COMMENTS: a call commented out must not satisfy a scan for the call.
        // (The poll is the ENGINE's since the extraction - src/engine/engine.cpp; the card and the rail are the window's.)
        std::string eng =
            stripComments(readFile(fs::path(CASCADE_SOURCE_DIR) / "src" / "engine" / "engine.cpp"));
        // The scan below looks for a function's end as "\n}\n": read the file as LF whatever the checkout's line ends are
        // (a Windows working copy with autocrlf=true holds CRLF, which made this section fail with the function found nowhere).
        eng.erase(std::remove(eng.begin(), eng.end(), '\r'), eng.end());
        const std::size_t poll = eng.find("void Engine::pollAudioHealth()");
        const std::size_t end = poll == std::string::npos ? poll : eng.find("\n}\n", poll);
        CHECK(poll != std::string::npos && end != std::string::npos && end > poll);
        const std::string body = (poll == std::string::npos || end == std::string::npos) ? std::string() : eng.substr(poll, end - poll);
        const std::string src =
            stripComments(readFile(fs::path(CASCADE_SOURCE_DIR) / "src" / "gui" / "app_window.cpp"));
        const std::size_t minute = body.find("now - rx().lastAudioLogSec_ >= 60.0");
        const std::size_t close = body.find("closeAudioMinute(", minute);
        CHECK(minute != std::string::npos && close != std::string::npos);
        // THE MINUTE STARTS WITH THE STREAM (2026-11-23): the poll takes the marks and starts its first minute only once the DSP thread has
        // drained and the grace has passed (the behaviour is pinned through the DSP minute, which asks the same Engine::digestClockStarted).
        const std::size_t gate = body.find("digestClockStarted(now)");
        CHECK(gate != std::string::npos && gate < minute);
        CHECK(body.find("audioMinuteArmed_ = true") != std::string::npos);
        // ...inside that block, before the next statement of the poll (the 1 Hz probe).
        CHECK(minute != std::string::npos && close < body.find("now - rx().lastAudioProbeSec_ < 1.0"));
        // The card and the rail both ask for the sentence.
        std::size_t uses = 0;
        for (std::size_t at = 0; (at = src.find("audioLeadNotice()", at)) != std::string::npos; at += 10) {
            ++uses;
        }
        CHECK(uses >= 3);   // the definition, the AUDIO card and the Sinks rail
        const std::size_t card = src.find("card(tr(\"AUDIO - UNDERRUNS\")");
        CHECK(card != std::string::npos);
        CHECK(src.rfind("audioLeadNotice()", card) != std::string::npos && card - src.rfind("audioLeadNotice()", card) < 600);
        // The Sinks rail: the sentence, and the box itself - its label, its five
        // choices, and the call that makes a pick the buffer. (Drawing needs a window; the
        // bounded run of the real binary draws every bank once.)
        const std::size_t rail = src.find("void AppWindow::drawSinksSection()");
        const std::size_t railEnd = src.find("void AppWindow::drawTrailWidthControl(", rail);
        CHECK(rail != std::string::npos && railEnd != std::string::npos && railEnd > rail);
        const std::string section = src.substr(rail, railEnd - rail);
        CHECK(section.find("audioLeadNotice()") != std::string::npos);
        CHECK(section.find("trId(\"Audio buffer\")") != std::string::npos);
        CHECK(section.find("tr(\"AUTOMATIC\")") != std::string::npos);
        CHECK(section.find("{0, 120, 240, 480, 960}") != std::string::npos);
        // (the pick is a command now: FOXAPP_OP_SET_AUDIO_BUFFER, which the engine applies with setAudioBufferMs)
        CHECK(section.find("makeInt(FOXAPP_OP_SET_AUDIO_BUFFER, choice)") != std::string::npos);

        // A patch speaker made from the patch page starts with the receiver's buffer.
        const std::string patch = stripComments(
            readFile(fs::path(CASCADE_SOURCE_DIR) / "src" / "engine" / "engine_patch_radios.cpp"));
        std::size_t made = 0;
        for (std::size_t at = 0; (at = patch.find("makeDeviceDest(", at)) != std::string::npos; at += 10) {
            const std::size_t eol = patch.find(';', at);
            CHECK(eol != std::string::npos &&
                  patch.substr(at, eol - at).find("audioLeadNowMs()") != std::string::npos);
            ++made;
        }
        CHECK(made == 2);   // the default output and a named one
    }

    // --- 13. A SPEAKER MADE WITH A BUFFER HAS IT (needs an output; skipped without one) ------------
    {
        std::string err;
        std::shared_ptr<cascade::core::patch::AudioDest> d =
            cascade::core::patch::makeDeviceDest(std::string(), err, 480);
        if (!d) {
            std::printf("SKIP a patch speaker made with a 480 ms buffer: no output opened (%s)\n", err.c_str());
            ++g_checksSkipped;
        } else {
            CHECK(d->leadMs() == 480);
            d->setLeadMs(960);
            CHECK(d->leadMs() == 960);
            d->setLeadMs(1);                       // clamped to the 120 ms floor, as the sink's is
            CHECK(d->leadMs() == 120);
            auto plain = cascade::core::patch::makeDeviceDest(std::string(), err);
            if (plain) { CHECK(plain->leadMs() == 120); }   // no buffer named: the default
        }
    }

    // --- 14. A RADIO THAT SENDS TOO LITTLE IS NOT A COMPUTER THAT FELL BEHIND (0.99.121, lane SB1) ---------------------
    // Field group 25B7DE on 0.99.120: a Pluto at 30.72 MS/s delivered 2-7% of its rate, an RX888 at 8 MS/s 37%; the DSP thread was idle, the
    // sound starved because the radio's own samples were not coming, and the buffer was raised and "this computer fell behind" said anyway.
    // The minute that closes with the radio's share of its nominal samples under 0.6 starves callbacks the buffer cannot cure: it raises
    // nothing, files no `audiolead` report, says why in the log and tells the person on the Sinks panel; the next minute with the radio
    // back takes the sentence down again.
    {
        th::TestWindow app;
        cascade::sink::AudioOut& out = Access::audio(app);
        out.close();
        const std::uint32_t countBefore = countOf(ledger->counts(), "recovered.audiolead");
        const int reportsBefore = audioleadReports(reports);
        const int raisedBefore = logLinesWith("audio: buffer raised");
        CHECK(Access::leadNow(app) == 120);

        starve(out, 5);
        Access::closeMinute(app, 0.05);
        CHECK(Access::leadNow(app) == 120);                                               // nothing deepened
        CHECK(Access::notice(app).empty());                                               // no "this computer fell behind"
        CHECK(logLinesWith("audio: buffer raised") == raisedBefore);
        CHECK(logLinesWith("audio: buffer kept at 120 ms - the radio delivered only 5% of its samples") == 1);
        CHECK(countOf(ledger->counts(), "recovered.audiolead") == countBefore);
        CHECK(audioleadReports(reports) == reportsBefore);
        CHECK(Access::config(app).audioBufferAutoMs == 0);
        CHECK(Access::healthNote(app).find("5%") != std::string::npos);                   // the sentence the Sinks panel prints
        CHECK(Access::healthNote(app).find("sample rate") != std::string::npos);

        // A minute where the radio is whole again: the same starvation DOES raise, and the sentence is gone.
        starve(out, 3);
        Access::closeMinute(app, 0.97);
        CHECK(Access::leadNow(app) == 240);
        CHECK(Access::healthNote(app).empty());

        // A minute that could not be judged (-1: a stop, a rate change, too short) never counts as a shortfall.
        starve(out, 3);
        Access::closeMinute(app, -1.0);
        CHECK(Access::leadNow(app) == 480);
    }

    // --- 14b. THE "CAME WITH RECEIVER STOPS" LINE IS ABOUT STOPS, NOT ABOUT A SHORT RADIO (0.99.121, round 3) --------------------------------
    // A real-radio run (a USB 2 B200 at 61.44 MS/s delivering 2%) logged "116 of the 116 starved callbacks came with receiver stops" every minute
    // with no stop at all: the shortfall rule zeroes the count that raises the buffer, and the older "kept" branch read that zero as "all of them
    // were discounted". The line goes into report tails and sends the reader after stops that never happened. A shortfall minute must not take it;
    // a minute with real stops still does.
    {
        th::TestWindow app;
        cascade::sink::AudioOut& out = Access::audio(app);
        out.close();
        cascade::core::diagLogf("test marker: round 3 stops line");
        const char* kMark = "test marker: round 3 stops line";
        starve(out, 5);
        Access::closeMinute(app, 0.02);                                   // the radio delivered 2%, nobody stopped anything
        CHECK(logLinesAfter(kMark, "audio: buffer kept at 120 ms - the radio delivered only 2% of its samples") == 1);
        CHECK(logLinesAfter(kMark, "came with receiver stops") == 0);     // the shortfall line says it; this one says nothing
        CHECK(Access::leadNow(app) == 120);

        // The old behaviour is intact: three stops and three starved callbacks in a minute are discounted and said so.
        for (int i = 0; i < 3; ++i) { Access::noteStop(app); starveOnce(out); }
        Access::closeMinute(app);
        CHECK(Access::leadNow(app) == 120);
        CHECK(logLinesAfter(kMark, "audio: buffer kept at 120 ms - 3 of the 3 starved callbacks came with receiver stops") == 1);
        CHECK(logLinesAfter(kMark, "came with receiver stops") == 1);
    }

    // --- 14c. THE PERSON IS TOLD EVEN WHEN THE SOUND DID NOT RUN DRY (0.99.122, lane SF2) -------------------------------------------------
    // A USB 2 B200 at 61.44 MS/s delivered 4.5% of its samples and no sentence appeared: the DSP chain still got more than it wanted, so no
    // callback starved, and the sentence was written only beside a starved one. It says the sound breaks up only when it did.
    {
        th::TestWindow app;
        cascade::sink::AudioOut& out = Access::audio(app);
        out.close();
        cascade::core::diagLogf("test marker: quiet shortfall");
        const char* kMark = "test marker: quiet shortfall";
        Access::closeMinute(app, 0.045);
        CHECK(Access::healthNote(app).find("5%") != std::string::npos);
        CHECK(Access::healthNote(app).find("sample rate") != std::string::npos);
        CHECK(Access::healthNote(app).find("breaks up") == std::string::npos);
        CHECK(logLinesAfter(kMark, "the radio delivered only 5% of its samples") == 1);
        CHECK(Access::leadNow(app) == 120);
        // A minute that did break up says so, in the same place.
        starve(out, 5);
        Access::closeMinute(app, 0.045);
        CHECK(Access::healthNote(app).find("breaks up") != std::string::npos);
        // ...and a whole minute takes it down.
        Access::closeMinute(app, 0.97);
        CHECK(Access::healthNote(app).empty());
        // Another source: the sentence was about the radio that has gone.
        Access::closeMinute(app, 0.045);
        Access::pollDsp(app);
        CHECK(!Access::healthNote(app).empty());
        Access::useSource(app, cascade::source::RateSupply::NotARadio);
        Access::pollDsp(app);
        CHECK(Access::healthNote(app).empty());
    }

    // --- 14d. THE LINE DEPENDS ON WHAT THE SOURCE IS (0.99.122, lane SF2) -----------------------------------------------------------------
    // A USB 2 B200 at 10 MS/s delivers 61%: over the 0.6 line, so it was not called short, the buffer rose to 960 ms and a report said this
    // computer fell behind. A USB radio whose unit is shown is held to 0.85; every other radio keeps 0.6.
    {
        th::TestWindow app;
        cascade::sink::AudioOut& out = Access::audio(app);
        out.close();
        Access::useSource(app, cascade::source::RateSupply::UsbRadio);
        starve(out, 5);
        Access::closeMinute(app, 0.61);
        CHECK(Access::leadNow(app) == 120);
        CHECK(Access::healthNote(app).find("61%") != std::string::npos);
        starve(out, 5);
        Access::closeMinute(app, 0.90);                                   // over the line: judged as before
        CHECK(Access::leadNow(app) == 240);
        CHECK(Access::healthNote(app).empty());
        Access::useSource(app, cascade::source::RateSupply::Radio);
        starve(out, 5);
        Access::closeMinute(app, 0.61);
        CHECK(Access::leadNow(app) == 480);
        CHECK(Access::healthNote(app).empty());
    }

    std::error_code gone;
    fs::remove_all(g_scratch, gone);
    return testSummary("test_audio_lead_app");
}
