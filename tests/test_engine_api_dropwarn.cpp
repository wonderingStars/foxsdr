// test_engine_api_dropwarn.cpp - THE ON-SCREEN "SAMPLES ARE BEING DROPPED" WARNING in the real engine (0.99.114): the rule is tests/test_drop_warning.cpp's; this proves the WIRING - the
// engine closes a real DSP minute on a real pipeline whose DSP side is really stalled (Pipeline::holdLockForTest, as tests/test_dsp_drop_minute_app.cpp does), judges it, logs the raise and
// the clear, and publishes the episode as fact.radio.1.dropNote, which both windows read.
//
//   A  A STALLED MINUTE (a ring's worth of samples nowhere to go) raises: the fact appears ("1 <advice> signal"), one `dsp: warning raised` line, the ringdrop lines unchanged.
//   B  A START-UP BLIP DOES NOT WARN: a few thousand samples dropped in a minute that read millions leave no fact and no line.
//   C  THREE CLEAN MINUTES CLEAR IT (and a stopped minute, nothing read, does not count towards it); the next stall raises a second episode with a new number.
//   D  A CHANGE CLEARS AT ONCE: a source switch (the real Pipeline::setSource) and a receiver stop end the episode on the next pass, without waiting for the minute, and the minute
//      the change fell in is not judged.
//   E  THE ADVICE comes from the machine's own readings (the battery-saver seam), the source's kind picks the wording (radio or signal), and a second receiver keeps its own episode.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "check.hpp"
#include "core/diag_log.hpp"
#include "core/drop_warning.hpp"
#include "core/machine_state.hpp"
#include "core/pipeline.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "source/iq_source.hpp"

namespace fs = std::filesystem;

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static cascade::core::Pipeline& pipeline(Engine& e) { return e.pipeline_; }
    static void closeDspMinute(Engine& e) { e.closeDspMinute(); }
    static void pollDspMinute(Engine& e) { e.pollDspMinute(); }
    static void noteStop(Engine& e) { ++e.rx().receiverStops_; }
    static void setKind(Engine& e, const std::string& kind) { e.rx().sourceKind_ = kind; }
    static double share(Engine& e, double elapsedS) { return e.audioMinuteSourceShare(elapsedS); }
    // The DSP minute being closed began this many seconds ago: the link's share is judged only over a whole minute.
    static void minuteLasted(Engine& e, double seconds) { e.rx().dspMinuteBeganS_ = e.clockS() - seconds; }
    static void arm(Engine& e) { e.armDropWarn(); }   // what pollDspMinute does the moment the minute clock arms
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using Engine = cascade::engine::Engine;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";
constexpr std::uint64_t kLocalGrants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS;
const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

fs::path g_scratch;

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    ::SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

void isolate() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    g_scratch = fs::temp_directory_path() / ("foxsdr_engine_api_dropwarn_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);
    const std::string s = g_scratch.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) { setEnv(v, s); }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CRASH_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_UPDATE_URL", "http://127.0.0.1:9");
}

// Self-paced, and only as generous as the test lets it be (tests/test_dsp_drop_minute_app.cpp's source).
class BudgetSource final : public cascade::source::IqSource {
public:
    bool start() override { return true; }
    void stop() override {}
    bool running() const override { return true; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return rateHz_; }
    cascade::source::RateSupply rateSupply() const override { return kind_; }
    void describe(cascade::source::RateSupply k, double rateHz) {
        kind_ = k;
        rateHz_ = rateHz;
    }
    bool setSampleRateHz(double) override { return false; }
    double centerFrequencyHz() const override { return 100.0e6; }
    bool setCenterFrequencyHz(double) override { return true; }
    const char* name() const override { return "Budgeted test source"; }
    const char* lastError() const override { return ""; }
    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        std::size_t give = 0;
        {
            std::lock_guard<std::mutex> lk(m_);
            give = static_cast<std::size_t>(std::min<std::uint64_t>(budget_, n));
            budget_ -= give;
        }
        for (std::size_t i = 0; i < give; ++i) { dst[i] = std::complex<float>(0.25f, -0.25f); }
        delivered_.fetch_add(give, std::memory_order_acq_rel);
        return give;
    }
    void grant(std::uint64_t samples) {
        std::lock_guard<std::mutex> lk(m_);
        budget_ += samples;
    }
    std::uint64_t delivered() const { return delivered_.load(std::memory_order_acquire); }

private:
    std::mutex m_;
    std::uint64_t budget_ = 0;
    std::atomic<std::uint64_t> delivered_{0};
    cascade::source::RateSupply kind_ = cascade::source::RateSupply::Radio;   // set before the source is installed
    double rateHz_ = 2000000.0;
};

template <typename Pred>
bool waitFor(Pred pred, int timeoutMs = 10000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

bool drained(cascade::core::Pipeline& p) {
    cascade::core::SpectrumFrame f;
    std::uint64_t lastSeq = ~0ULL;
    return waitFor([&] {
        p.getLatestFrame(f);
        const bool still = f.seq == lastSeq;
        lastSeq = f.seq;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        return still;
    });
}

int logCount(const std::string& needle) {
    int n = 0;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) { n += line.find(needle) != std::string::npos ? 1 : 0; }
    return n;
}

struct Rig {
    Engine eng;
    BudgetSource* src = nullptr;
    std::unique_ptr<testing::Session> session;
    explicit Rig(cascade::source::RateSupply kind = cascade::source::RateSupply::Radio, double rateHz = 2000000.0) {
        eng.configureApi(kHooks);
        eng.initialise();
        eng.controlPass();
        session = std::make_unique<testing::Session>(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
        auto owned = std::make_unique<BudgetSource>();
        owned->describe(kind, rateHz);
        src = owned.get();
        Access::pipeline(eng).setSource(std::move(owned));
        Access::pipeline(eng).start();
        Access::closeDspMinute(eng);   // the marks: whatever the engine did before the test took the pipeline is not this test's minute
        Access::arm(eng);              // the minute clock's arming, as pollDspMinute does it: the source installed above is what built the stream, not a change
        passes(3);
    }
    ~Rig() { Access::pipeline(eng).stop(); }
    void passes(int n) { for (int i = 0; i < n; ++i) { eng.controlPass(); } }
    // fact.radio.1.dropNote as a client reads it
    std::string note() {
        passes(3);
        char buf[256];
        const int32_t n = api()->get_setting(session->raw(), "fact.radio.1.dropNote", buf, sizeof(buf));
        return n >= 0 ? std::string(buf) : std::string("<no fact>");
    }
    std::size_t ring() { return Access::pipeline(eng).ringCapacity(); }
    // A minute in which the DSP side stalls for `holdMs` while `grant` samples arrive: what does not fit the ring is dropped. Closes the minute.
    void stalledMinute(std::uint64_t grant, int holdMs = 1500) {
        cascade::core::Pipeline& p = Access::pipeline(eng);
        CHECK(drained(p));
        const std::uint64_t readBefore = p.sourceSamplesRead();
        std::atomic<bool> acquired{false};
        std::thread holder([&] { p.holdLockForTest(cascade::core::Pipeline::LockForTest::Audio, holdMs, &acquired); });
        CHECK(waitFor([&] { return acquired.load(std::memory_order_acquire); }));
        src->grant(grant);
        CHECK(waitFor([&] { return p.sourceSamplesRead() - readBefore >= grant; }));
        holder.join();
        CHECK(waitFor([&] { return p.dspBlockLongestNs() >= static_cast<std::uint64_t>(holdMs - 500) * 1000000ULL; }));
        Access::closeDspMinute(eng);
    }
    // `chunks` paced half-rings with the DSP keeping up: samples read, none dropped.
    void cleanTraffic(int chunks) {
        cascade::core::Pipeline& p = Access::pipeline(eng);
        for (int i = 0; i < chunks; ++i) {
            const std::uint64_t before = src->delivered();
            src->grant(ring() / 2);
            CHECK(waitFor([&] { return src->delivered() >= before + ring() / 2; }));
            CHECK(drained(p));
        }
    }
    // A whole minute in which the radio handed over `share` of the samples its rate promised, the DSP keeping up.
    void radioMinute(double share, double seconds = 60.0) {
        cascade::core::Pipeline& p = Access::pipeline(eng);
        const std::uint64_t want = static_cast<std::uint64_t>(share * src->sampleRateHz() * 60.0);
        std::uint64_t left = want;
        while (left > 0) {
            const std::uint64_t some = std::min<std::uint64_t>(left, ring() / 2);
            const std::uint64_t before = src->delivered();
            src->grant(some);
            CHECK(waitFor([&] { return src->delivered() >= before + some; }));
            CHECK(drained(p));
            left -= some;
        }
        Access::minuteLasted(eng, seconds);
        Access::closeDspMinute(eng);
    }
    void cleanMinute() {   // read something, drop nothing, close
        cleanTraffic(1);
        Access::closeDspMinute(eng);
    }
};

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    isolate();
    cascade::core::setMachineSampleForTest(-1, 0, 0, 0);   // the real machine's clock unless a test says otherwise
    cascade::core::setBatterySaverForTest(0);              // the battery saver OFF unless a test says otherwise (a real laptop may have it on)

    {   // A + C + D: one rig, an episode from raise to clear and again
        Rig r;
        CHECK_EQ(r.note(), std::string(""));
        const int raisedBefore = logCount("dsp: warning raised");
        r.stalledMinute(3 * static_cast<std::uint64_t>(r.ring()));     // three rings in while the DSP side was held: two thirds dropped
        const std::string fact = r.note();
        std::printf("fact after the stalled minute: '%s'\n", fact.c_str());
        CHECK(fact.rfind("1 ", 0) == 0 && fact.size() > 3 && fact.find(" signal") == fact.size() - 7);   // episode 1, the generator's wording
        CHECK(cascade::core::dropwarn::parseFact(fact).active);
        CHECK_EQ(logCount("dsp: warning raised"), raisedBefore + 1);
        CHECK(logCount("samples dropped between the source and the DSP in the last minute") >= 1);   // the minute's own lines are as they were

        // a stopped minute (nothing read) is neutral: still on
        Access::closeDspMinute(r.eng);
        CHECK(r.note().rfind("1 ", 0) == 0);
        CHECK_EQ(logCount("dsp: warning cleared"), 0);
        // clean minutes: two do not clear it, the third does
        r.cleanMinute();
        r.cleanMinute();
        CHECK(r.note().rfind("1 ", 0) == 0);
        Access::closeDspMinute(r.eng);                                // (stopped again: not the third)
        CHECK(r.note().rfind("1 ", 0) == 0);
        r.cleanMinute();
        CHECK_EQ(r.note(), std::string(""));
        CHECK_EQ(logCount("dsp: warning cleared: three clean minutes"), 1);

        // the next stall is a second episode, with a new number
        r.stalledMinute(3 * static_cast<std::uint64_t>(r.ring()));
        const std::string second = r.note();
        CHECK(second.rfind("2 ", 0) == 0);

        // D: a source switch (the real thing) ends the episode on the next pass, without a minute closing; the minute it fell in is not judged
        r.passes(2);   // the first look takes the change mark
        auto next = std::make_unique<BudgetSource>();
        BudgetSource* nextSrc = next.get();
        Access::pipeline(r.eng).setSource(std::move(next));
        Access::pipeline(r.eng).start();
        r.src = nextSrc;
        Access::pollDspMinute(r.eng);
        CHECK_EQ(r.note(), std::string(""));
        CHECK_EQ(logCount("dsp: warning cleared: the rate, the source or the receiver changed"), 1);
        r.stalledMinute(3 * static_cast<std::uint64_t>(r.ring()));    // the minute the change fell in: not judged
        CHECK_EQ(r.note(), std::string(""));
        r.stalledMinute(3 * static_cast<std::uint64_t>(r.ring()));    // the next one is
        CHECK(r.note().rfind("3 ", 0) == 0);

        // a receiver stop ends it as well
        Access::noteStop(r.eng);
        Access::pollDspMinute(r.eng);
        CHECK_EQ(r.note(), std::string(""));
        CHECK_EQ(logCount("dsp: warning cleared: the rate, the source or the receiver changed"), 2);
    }

    {   // B: A START-UP BLIP DOES NOT WARN
        Rig r;
        const int raisedBefore = logCount("dsp: warning raised");
        r.cleanTraffic(18);                                              // millions of samples read, none dropped
        r.stalledMinute(static_cast<std::uint64_t>(r.ring()) + 5000);   // a few thousand dropped (the stall's own slack: at most one block either way)
        const std::uint64_t dropped = Access::pipeline(r.eng).ringDroppedSamples();
        const std::uint64_t read = Access::pipeline(r.eng).sourceSamplesRead();
        std::printf("blip minute: %llu dropped of %llu read (%.3f%%)\n", static_cast<unsigned long long>(dropped), static_cast<unsigned long long>(read),
                    100.0 * static_cast<double>(dropped) / static_cast<double>(std::max<std::uint64_t>(1, read)));
        CHECK(dropped * 100 < read);   // under 1% of the minute: the case the rule must not warn for
        CHECK_EQ(r.note(), std::string(""));
        CHECK_EQ(logCount("dsp: warning raised"), raisedBefore);
    }

    {   // E: the advice from the machine's own readings; the wording of a radio; a second receiver's own episode is the pure rule's (tests/test_drop_warning.cpp), the tag is checked here
        cascade::core::setBatterySaverForTest(1);
        Rig r;
        Access::setKind(r.eng, "rtlsdr");
        r.stalledMinute(3 * static_cast<std::uint64_t>(r.ring()));
        CHECK_EQ(r.note(), std::string("1 saver radio"));
        CHECK(logCount("advice=saver source=radio") >= 1);
        cascade::core::setBatterySaverForTest(0);
    }

    using cascade::source::RateSupply;
    constexpr double kRate = 20000.0;   // a slow stand-in: a minute is 1.2 million samples
    {   // F: THE RADIO'S LINK LOSES SAMPLES (0.99.122, lane SF2): nothing is dropped by the ring, the samples never arrived
        Rig r(RateSupply::UsbRadio, kRate);
        Access::setKind(r.eng, "soapy");
        r.radioMinute(0.61);
        CHECK_EQ(r.note(), std::string("1 link radio"));
        CHECK_EQ(Access::pipeline(r.eng).ringDroppedSamples(), static_cast<std::uint64_t>(0));
        CHECK(logCount("advice=link source=radio") == 1);
        // it goes away by itself: three whole minutes of the radio
        r.radioMinute(1.0);
        r.radioMinute(1.0);
        CHECK_EQ(r.note(), std::string("1 link radio"));
        r.radioMinute(1.0);
        CHECK_EQ(r.note(), std::string(""));
        // ...and a source switch takes it down at once
        r.radioMinute(0.05);
        CHECK_EQ(r.note(), std::string("2 link radio"));
        r.passes(2);
        auto next = std::make_unique<BudgetSource>();
        next->describe(RateSupply::NotARadio, kRate);
        Access::pipeline(r.eng).setSource(std::move(next));
        Access::pipeline(r.eng).start();
        Access::pollDspMinute(r.eng);
        CHECK_EQ(r.note(), std::string(""));
    }
    {   // G: A RADIO THAT STOPS (a fault, an unplugged cable) leaves no warning behind, and its cut minute raises none
        Rig r(RateSupply::UsbRadio, kRate);
        Access::setKind(r.eng, "soapy");
        r.radioMinute(0.5);
        CHECK_EQ(r.note(), std::string("1 link radio"));
        Access::pipeline(r.eng).stop();
        Access::pollDspMinute(r.eng);
        CHECK_EQ(r.note(), std::string(""));
        Rig q(RateSupply::UsbRadio, kRate);
        cascade::core::Pipeline& p = Access::pipeline(q.eng);
        q.src->grant(q.ring() / 2);
        CHECK(waitFor([&] { return q.src->delivered() >= q.ring() / 2; }));
        CHECK(drained(p));
        p.stop();
        Access::minuteLasted(q.eng, 60.0);
        Access::closeDspMinute(q.eng);
        CHECK_EQ(q.note(), std::string(""));
    }
    {   // G2: A RADIO STARTED PART OF THE WAY THROUGH A MINUTE has sent only part of a minute's samples: that is not its link
        Rig r(RateSupply::UsbRadio, kRate);
        Access::pipeline(r.eng).stop();
        Access::closeDspMinute(r.eng);   // a minute ends with the radio stopped
        Access::pipeline(r.eng).start();
        r.radioMinute(0.5);              // the next one is half full
        CHECK_EQ(r.note(), std::string(""));
        r.radioMinute(0.5);              // and a whole one at half the rate is the link's
        CHECK_EQ(r.note().substr(r.note().find(' ') + 1, 4), std::string("link"));
    }
    {   // H: NEVER FALSELY. A replay or generator, a radio across a network, and a minute that was not a minute (a PC that slept, a short one)
        Rig gen(RateSupply::NotARadio, kRate);
        gen.radioMinute(0.05);
        gen.radioMinute(0.05);
        CHECK_EQ(gen.note(), std::string(""));
        Rig net(RateSupply::Radio, kRate);
        net.radioMinute(0.05);
        net.radioMinute(0.05);
        CHECK_EQ(net.note(), std::string(""));
        Rig usb(RateSupply::UsbRadio, kRate);
        usb.radioMinute(0.61, 90.0);   // slept: longer than a minute
        usb.radioMinute(0.05, 20.0);   // short
        CHECK_EQ(usb.note(), std::string(""));
        usb.radioMinute(0.90);         // over the line: a clock a little off is not the link
        CHECK_EQ(usb.note(), std::string(""));
    }
    {   // I: THE SOUND'S MINUTE judges a radio's share and nothing else's
        for (const RateSupply kind : {RateSupply::NotARadio, RateSupply::Radio, RateSupply::UsbRadio}) {
            Rig r(kind, kRate);
            (void)Access::share(r.eng, 60.0);   // the marks
            r.src->grant(r.ring() / 2);
            CHECK(waitFor([&] { return r.src->delivered() >= r.ring() / 2; }));
            const double s = Access::share(r.eng, 60.0);
            if (kind == RateSupply::NotARadio) { CHECK(s < 0.0); }
            else { CHECK(s >= 0.0); }
            CHECK(Access::share(r.eng, 90.0) < 0.0);   // longer than a minute (a PC that slept): not judged
        }
    }

    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return check::finish("test_engine_api_dropwarn");
}
