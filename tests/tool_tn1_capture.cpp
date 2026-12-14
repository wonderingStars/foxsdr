// tool_tn1_capture.cpp - a MEASUREMENT TOOL, not a test: the real engine receives from the stand-in HPSDR protocol 1 radio on loopback (hpsdr_netsim.hpp), and what each
// radio's sound output would be handed is recorded to files (stereo float32, 48 kHz). No sound device is opened: each AudioOut gets a stand-in stream (the
// AudioStreamCalls test seam) and this program calls the same pull the sound card's callback calls, at the card's pace.
//
//   tool_tn1_capture <out folder> step1|step2|step3|dc [seconds per capture]
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine/receiver.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "hpsdr_netsim.hpp"
#include "sink/audio_out.hpp"
#include "source/hpsdr1_source.hpp"
#include "source/hpsdr_netsearch.hpp"

#include <mmsystem.h>

namespace {
std::vector<cascade::source::NativeDeviceInfo> noNativeRadios() { return {}; }
std::vector<cascade::source::SoapyDeviceInfo> noSoapyRadios() { return {}; }
}  // namespace

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installHooks() {
        Engine::testHooks_.nativeScan = &noNativeRadios;
        Engine::testHooks_.soapyScan = &noSoapyRadios;
    }
    static void useFolder(Engine& e, const std::string& path) { e.wireCFolderForTest_ = path; }
    static cascade::core::AppConfig snapshot(Engine& e) {
        e.publishConfig();
        return e.configSnapshot();
    }
    static void restore(Engine& e, const cascade::core::AppConfig& c) { e.applyConfig(c); }
    static cascade::sink::AudioOut* sink(Engine& e, std::size_t slot) { return e.receivers_[slot] ? &e.receivers_[slot]->pipeline_.audio() : nullptr; }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using Engine = cascade::engine::Engine;
namespace fs = std::filesystem;

namespace {

const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

// The stand-in sound stream: opens, starts and stays "active", and never calls anything back. The pull is this program's.
int streamOpen(void** s, const void*, double) {
    static int token;
    *s = &token;
    return 0;
}
int streamOk(void*) { return 0; }
int streamActive(void*) { return 1; }
const cascade::sink::AudioStreamCalls kStream{&streamOpen, &streamOk, &streamOk, &streamOk, &streamActive};

// THE SOUND CARD: every 10 ms of the clock, 480 frames from each sink.
struct Card {
    std::mutex m;
    cascade::sink::AudioOut* sink[2] = {nullptr, nullptr};
    std::vector<float> got[2];
    bool recording = false;
    std::atomic<bool> run{true};
    std::thread t;
    Card() : t([this] { loop(); }) {}
    ~Card() {
        run = false;
        t.join();
    }
    void loop() {
        const auto start = std::chrono::steady_clock::now();
        std::uint64_t taken = 0;
        std::vector<float> buf(960);
        while (run) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            const auto due = static_cast<std::uint64_t>(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() * 48000.0);
            while (due >= taken + 480) {
                std::lock_guard<std::mutex> lk(m);
                for (int i = 0; i < 2; ++i) {
                    if (sink[i] == nullptr) {
                        if (recording) { got[i].insert(got[i].end(), 960, 0.0f); }
                        continue;
                    }
                    buf.assign(960, 0.0f);
                    cascade::sink::AudioOut::pullBlock(sink[i], buf.data(), 480);
                    if (recording) { got[i].insert(got[i].end(), buf.begin(), buf.end()); }
                }
                taken += 480;
            }
        }
    }
};

struct Rig {
    std::unique_ptr<Engine> eng;
    std::unique_ptr<testing::Session> s;
    Card* card;
    std::string folder;
    Rig(Card* c, const std::string& dir) : card(c), folder(dir) {
        eng = std::make_unique<Engine>();
        Access::useFolder(*eng, folder);
        eng->configureApi("testHooks=1;token=s3cret");
        eng->initialise();
    }
    void open() {
        eng->controlPass();
        s = std::make_unique<testing::Session>(api(), eng->apiHandle(), FOXAPI_SESSION_LOCAL, testing::kAllGrants);
    }
    ~Rig() {
        detach();
        s.reset();
        eng.reset();
    }
    void pass(int ms) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            eng->controlPass();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    int send(FoxCommand c, std::uint32_t target = 1) {
        c.target = target;
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        const int32_t n = api()->submit(s->raw(), &c, 1, &sr);
        if (n < 0) { return n; }
        if (sr.status != FOXAPI_OK) { return sr.status; }
        for (int i = 0; i < 400; ++i) {
            eng->controlPass();
            FoxCommandResult r[16];
            for (auto& x : r) { x.structSize = sizeof(x); }
            const int32_t got = api()->poll_results(s->raw(), r, 16);
            for (int32_t k = 0; k < got; ++k) {
                if (r[k].ticket == sr.ticket) {
                    if (r[k].status != FOXAPI_OK && r[k].status != FOXAPI_NO_CHANGE) { std::printf("  op %04x target %u: status %d %s\n", c.op, target, r[k].status, r[k].message); }
                    return r[k].status;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        std::printf("  op %04x: no result\n", c.op);
        return -9999;
    }
    std::string fact(const std::string& key) {
        char buf[16384];
        const int32_t n = api()->get_setting(s->raw(), ("fact." + key).c_str(), buf, sizeof(buf));
        return n >= 0 ? std::string(buf) : std::string("<absent>");
    }
    // The stand-in stream goes in place of the null output of every live radio.
    void attach() {
        pass(300);
        for (std::size_t i = 0; i < 2; ++i) {
            cascade::sink::AudioOut* a = Access::sink(*eng, i);
            std::lock_guard<std::mutex> lk(card->m);
            if (a == nullptr) { card->sink[i] = nullptr; continue; }
            if (card->sink[i] == a) { continue; }
            a->close();
            a->setStreamCallsForTest(&kStream);
            if (!a->open(-1, 48000.0, 2)) { std::printf("stand-in stream refused for radio %zu\n", i + 1); }
            card->sink[i] = a;
        }
    }
    void detach() {
        std::lock_guard<std::mutex> lk(card->m);
        card->sink[0] = card->sink[1] = nullptr;
    }
    std::string state(std::uint32_t radio) {
        FoxReceiverState st{};
        st.structSize = sizeof(st);
        if (api()->read_radio_state(s->raw(), radio, &st) < 0) { return ",,,,"; }
        char b[200];
        std::snprintf(b, sizeof(b), "%.0f,%.0f,%u,%.0f,%.2f", st.centreHz, st.vfoOffsetHz, st.demodMode, st.bandwidthHz, st.volume);
        return b;
    }
};

struct Out {
    std::string dir;
    std::FILE* manifest;
    Card* card;
    explicit Out(const std::string& d, Card* c) : dir(d), card(c) {
        manifest = std::fopen((dir + "/manifest.csv").c_str(), "w");
        std::fprintf(manifest, "case,r1_centre,r1_vfo,r1_mode,r1_bw,r1_vol,r2_centre,r2_vfo,r2_mode,r2_bw,r2_vol,r1_underruns,r2_underruns,lost\n");
    }
    ~Out() { std::fclose(manifest); }
    void capture(Rig& r, const std::string& name, int seconds) {
        const auto under = [&](int i) { return card->sink[i] != nullptr ? card->sink[i]->underruns() : 0ull; };
        const auto u1 = under(0), u2 = under(1);
        {
            std::lock_guard<std::mutex> lk(card->m);
            card->got[0].clear();
            card->got[1].clear();
            card->recording = true;
        }
        r.pass(seconds * 1000);
        {
            std::lock_guard<std::mutex> lk(card->m);
            card->recording = false;
        }
        for (int i = 0; i < 2; ++i) {
            if (i == 1 && card->sink[1] == nullptr) { continue; }
            std::FILE* f = std::fopen((dir + "/" + name + "_r" + std::to_string(i + 1) + ".f32").c_str(), "wb");
            std::fwrite(card->got[i].data(), sizeof(float), card->got[i].size(), f);
            std::fclose(f);
        }
        std::fprintf(manifest, "%s,%s,%s,%llu,%llu,%s\n", name.c_str(), r.state(1).c_str(), card->sink[1] != nullptr ? r.state(2).c_str() : ",,,,",
                     static_cast<unsigned long long>(under(0) - u1), static_cast<unsigned long long>(under(1) - u2), r.fact("radio.1.fault").c_str());
        std::fflush(manifest);
        std::printf("captured %s\n", name.c_str());
        std::fflush(stdout);
    }
};

struct Mode {
    const char* name;
    long long id;
};
const Mode kModes[] = {{"AM", FOXAPI_DEMOD_AM}, {"LSB", FOXAPI_DEMOD_LSB}, {"USB", FOXAPI_DEMOD_USB}, {"CW", FOXAPI_DEMOD_CW}, {"NFM", FOXAPI_DEMOD_NFM}, {"WFM", FOXAPI_DEMOD_WFM}};

std::string openRadio(Rig& r, const netsim::NetSim& sim) {
    r.send(testing::cmd(FOXAPI_OP_RUN, 0.0, 1));
    const std::string before = r.fact("radio.1.openSeq");
    const std::string id = "open-hpsdr1:127.0.0.1:" + std::to_string(sim.port());
    r.send(testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, id.c_str()));
    for (int i = 0; i < 100 && r.fact("radio.1.openSeq") == before; ++i) { r.pass(50); }
    r.pass(1000);
    return r.fact("radio.1.source") + " data=" + r.fact("radio.1.data") + " error=" + r.fact("radio.1.openError");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) { return 2; }
    const std::string out = argv[1];
    const std::string what = argv[2];
    const int seconds = argc > 3 ? std::atoi(argv[3]) : 12;
    const std::string profile = out + "/profile";
    fs::create_directories(profile + "/AppData/Roaming");
    fs::create_directories(profile + "/AppData/Local");
    engine_api_test::setEnv("USERPROFILE", profile);
    engine_api_test::setEnv("HOME", profile);
    engine_api_test::setEnv("APPDATA", profile + "/AppData/Roaming");
    engine_api_test::setEnv("LOCALAPPDATA", profile + "/AppData/Local");
    engine_api_test::setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");
    engine_api_test::setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    engine_api_test::setEnv("FOXSDR_CI_NULL_AUDIO", "1");
    engine_api_test::setEnv("CASCADE_CONFIG_TEST", profile + "/config.json");
    engine_api_test::setEnv("FOXSDR_INSTANCE_SCOPE", "tn1cap" + std::to_string(GetCurrentProcessId()));
    timeBeginPeriod(1);   // the stand-in paces a datagram every 656 us
    Access::installHooks();

    netsim::SimConfig sc;
    sc.toneHz = 30000.0;
    sc.keepDatagrams = what == "step3";
    netsim::NetSim sim(sc);
    if (!sim.start()) { return 1; }
    // The search an empty typed address would make goes to the stand-in, never to a network.
    static std::vector<cascade::source::hpsdr::SearchTarget> targets{{"127.0.0.1", "127.0.0.1", sim.port()}};
    cascade::source::hpsdr::setTypedSearchTargetsForTest(&targets);

    if (what == "dc") {
        // What the source delivers, before any of the engine: the mean of I and Q for zeros and for noise.
        for (int content = 1; content <= 3; ++content) {
            sim.setContent(content, -80.0, -40.0);
            cascade::source::Hpsdr1Source src;
            if (!src.open("hpsdr1=127.0.0.1:" + std::to_string(sim.port())) || !src.start()) {
                std::printf("open failed: %s\n", src.lastError());
                return 1;
            }
            std::vector<std::complex<float>> buf(4096);
            double si = 0, sq = 0, pw = 0;
            std::size_t n = 0;
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
            while (std::chrono::steady_clock::now() < end) {
                const std::size_t g = src.read(buf.data(), buf.size());
                for (std::size_t i = 0; i < g; ++i) {
                    si += buf[i].real();
                    sq += buf[i].imag();
                    pw += std::norm(buf[i]);
                }
                n += g;
                if (g == 0) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
            }
            std::printf("content %d: samples %zu, mean I %.3e, mean Q %.3e, rms %.1f dBFS, lost %llu, bad %llu\n", content, n, si / n, sq / n,
                        10.0 * std::log10(pw / n + 1e-30), static_cast<unsigned long long>(src.packetsLost()), static_cast<unsigned long long>(src.badPackets()));
            src.stop();
            src.closeDevice();
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        return 0;
    }

    Card card;
    Out o(out, &card);
    sim.setContent(3, -80.0, -40.0);
    auto rig = std::make_unique<Rig>(&card, out + "/profile");
    rig->open();
    std::printf("radio 1: %s\n", openRadio(*rig, sim).c_str());
    rig->send(testing::cmd(FOXAPI_OP_SET_CENTRE, 7100000.0));
    rig->attach();
    // The squelch fully open (the default, -50 dB, mutes everything weaker): a quiet tone can only be heard with it open. "sq" as the 4th argument keeps the default.
    if (!(argc > 4 && std::string(argv[4]) == "sq")) { rig->send(testing::cmd(FOXAPI_OP_SET_SQUELCH, -200.0)); }

    if (what == "step1") {
        struct Content {
            const char* name;
            int content;
            double ppm;
        };
        const Content contents[] = {{"zero", 1, 0}, {"noise", 2, 0}, {"carrier", 3, 0}, {"slow", 3, -3000}, {"fast", 3, 3000}};
        const long long offsets[] = {0, 1000, -1000, 10000, 30000};
        for (const Content& c : contents) {
            sim.setContent(c.content, -80.0, -40.0);
            sim.setClockPpm(c.ppm);
            rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_USB));
            rig->pass(c.ppm != 0 ? 60000 : 3000);   // the drift matcher learns a clock mismatch in about a minute
            for (const Mode& m : kModes) {
                for (const long long off : offsets) {
                    rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, m.id));
                    rig->send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, static_cast<double>(off)));
                    rig->pass(1500);
                    o.capture(*rig, std::string(c.name) + "-" + m.name + "-" + std::to_string(off), seconds);
                }
            }
        }
        std::printf("data=%s fault=%s starts=%d stops=%d mox=%d\n", rig->fact("radio.1.data").c_str(), rig->fact("radio.1.fault").c_str(), sim.starts(), sim.stops(), sim.moxFrames());
    }

    if (what == "dcterm") {
        // IF the radio delivered a constant offset: what is heard beside the centre, without and with FoxSDR's "Remove the DC offset".
        sim.setContent(4, -80.0, -60.0);
        for (const long long fix : {0LL, 1LL}) {
            rig->send(testing::cmd(FOXAPI_OP_SET_IQ_CORRECT, 0.0, fix));
            const std::string tag = fix != 0 ? "dcremove" : "dcleft";
            rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_USB));
            rig->send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, -1000.0));
            rig->pass(3000);
            o.capture(*rig, tag + "-USB--1000", seconds);
            rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_LSB));
            rig->send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, 1000.0));
            rig->pass(3000);
            o.capture(*rig, tag + "-LSB-1000", seconds);
            rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_CW));
            rig->send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, 0.0));
            rig->pass(3000);
            o.capture(*rig, tag + "-CW-0", seconds);
        }
    }

    if (what == "step2") {
        // Radio 1 as the tester has it: HPSDR on 7.1 MHz, listening in LSB, low noise and a carrier 30 kHz up.
        rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_LSB));
        rig->send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, 10000.0));
        rig->pass(2000);
        o.capture(*rig, "r1alone", seconds);
        FoxCommand add = testing::cmd(FOXAPI_OP_RADIO_ADD, 0.0, 0);
        add.ival[1] = 1;
        rig->send(add);
        rig->pass(1000);
        FoxCommand route = testing::cmd(FOXAPI_OP_RADIO_AUDIO, 0.0, 2);
        route.ival[1] = 2;
        rig->send(route);
        std::printf("radio 2 as added: %s\n", rig->state(2).c_str());
        rig->attach();
        rig->pass(3000);
        o.capture(*rig, "added", seconds);
        rig->send(testing::cmd(FOXAPI_OP_SET_VOLUME, 0.66), 2);
        rig->pass(1000);
        o.capture(*rig, "added-vol66", seconds);
        FoxReceiverState added{};
        added.structSize = sizeof(added);
        api()->read_radio_state(rig->s->raw(), 2, &added);
        const long long offsets[] = {0, 25000, 49000, 50000, 51000};
        for (const Mode& m : kModes) {
            rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, m.id), 2);
            rig->send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, added.vfoOffsetHz), 2);
            rig->pass(1500);
            o.capture(*rig, std::string("r2-") + m.name + "-asadded", seconds);
            for (const long long off : offsets) {
                rig->send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, static_cast<double>(off)), 2);
                rig->pass(1500);
                o.capture(*rig, std::string("r2-") + m.name + "-" + std::to_string(off), seconds);
            }
        }
        // Radio 2 with ITS squelch fully open too: every mode at the offset it was added with, at 0 and beside its carrier.
        rig->send(testing::cmd(FOXAPI_OP_SET_SQUELCH, -200.0), 2);
        for (const Mode& m : kModes) {
            rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, m.id), 2);
            for (const long long off : {0LL, 25000LL, 49000LL}) {
                rig->send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, static_cast<double>(off)), 2);
                rig->pass(1500);
                o.capture(*rig, std::string("r2open-") + m.name + "-" + std::to_string(off), seconds);
            }
        }
        rig->send(testing::cmd(FOXAPI_OP_SET_SQUELCH, -50.0), 2);
        // What radio 1 does must not move radio 2. Radio 2 back to how it was added.
        rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_WFM), 2);
        rig->send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, 0.0), 2);
        const std::string before = rig->state(2);
        const auto step = [&](const char* name, const FoxCommand& c) {
            rig->send(c);
            rig->pass(500);
            std::printf("after radio 1 %-28s radio 2 = %s (was %s) %s\n", name, rig->state(2).c_str(), before.c_str(), rig->state(2) == before ? "unchanged" : "CHANGED");
        };
        step("mode USB", testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_USB));
        step("mode CW", testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_CW));
        step("VFO +12 kHz", testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, 12000.0));
        step("centre 21.2 MHz", testing::cmd(FOXAPI_OP_SET_CENTRE, 21200000.0));
        step("tune 7.05 MHz", testing::cmd(FOXAPI_OP_SET_FREQUENCY, 7050000.0));
        step("tune 21.3 MHz", testing::cmd(FOXAPI_OP_SET_FREQUENCY, 21300000.0));
        step("bandwidth 1800", testing::cmd(FOXAPI_OP_SET_BANDWIDTH, 1800.0));
        rig->send(testing::cmd(FOXAPI_OP_SET_FREQUENCY, 7110000.0));
        rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_LSB));
        // Quit and start again: the layout as saved and restored.
        const cascade::core::AppConfig cfg = Access::snapshot(*rig->eng);
        std::printf("saved radios: %zu, radio 1 source %s mode %s\n", cfg.radios.size(), cfg.sourceKind.c_str(), cfg.mode.c_str());
        rig->detach();
        rig = std::make_unique<Rig>(&card, out + "/profile");
        Access::restore(*rig->eng, cascade::core::startupState(cfg));
        rig->open();
        rig->send(testing::cmd(FOXAPI_OP_RUN, 0.0, 1), FOXAPI_TARGET_ALL_RADIOS);
        rig->pass(4000);
        std::printf("restored radio 1: %s source=%s data=%s\n", rig->state(1).c_str(), rig->fact("radio.1.source").c_str(), rig->fact("radio.1.data").c_str());
        std::printf("restored radio 2: %s audio=%s\n", rig->state(2).c_str(), rig->fact("radio.2.audio").c_str());
        rig->attach();
        rig->pass(3000);
        o.capture(*rig, "restored", seconds);

        // A SECOND RADIO WHOSE DEVICE DOES NOT OPEN (an address nothing answers, on loopback), then a restart.
        {
            std::lock_guard<std::mutex> lk(card.m);
            card.sink[1] = nullptr;
        }
        rig->send(testing::cmd(FOXAPI_OP_RADIO_REMOVE, 0.0, 2));
        FoxCommand bad = testing::cmd(FOXAPI_OP_RADIO_ADD, 0.0, 2, "open-hpsdr1:127.0.0.2:42999");
        bad.ival[1] = 1;
        rig->send(bad);
        rig->pass(6000);
        std::printf("failed add: radio 2 = %s source=%s error=%s\n", rig->state(2).c_str(), rig->fact("radio.2.source").c_str(), rig->fact("radio.2.openError").c_str());
        rig->attach();
        rig->pass(2000);
        o.capture(*rig, "failedadd", seconds);
        const cascade::core::AppConfig cfg2 = Access::snapshot(*rig->eng);
        for (const auto& sr : cfg2.radios) { std::printf("saved radio %d: kind=%s args_empty=%d toneHz=%.0f mode=%s\n", sr.number, sr.sourceKind.c_str(), sr.args.empty() ? 1 : 0, sr.toneHz, sr.mode.c_str()); }
        rig->detach();
        rig = std::make_unique<Rig>(&card, out + "/profile");
        Access::restore(*rig->eng, cascade::core::startupState(cfg2));
        rig->open();
        rig->send(testing::cmd(FOXAPI_OP_RUN, 0.0, 1), FOXAPI_TARGET_ALL_RADIOS);
        rig->pass(4000);
        std::printf("failed add, after restart: radio 2 = %s source=%s tone log above\n", rig->state(2).c_str(), rig->fact("radio.2.source").c_str());
        rig->attach();
        rig->pass(2000);
        o.capture(*rig, "failedadd-restored", seconds);
        // The same radio, tuned in USB 1 kHz below where a test radio's carrier would be.
        rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_USB), 2);
        rig->send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, 49000.0), 2);
        rig->pass(1500);
        o.capture(*rig, "failedadd-restored-USB49000", seconds);
    }

    if (what == "step3") {
        // The things a listening session does: mode, tuning, bandwidth, rate-free retunes, then stop.
        for (const Mode& m : kModes) {
            rig->send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, m.id));
            rig->pass(1000);
        }
        rig->send(testing::cmd(FOXAPI_OP_SET_CENTRE, 21200000.0));
        rig->pass(2000);
        rig->send(testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, 5000.0));
        rig->pass(2000);
        rig->send(testing::cmd(FOXAPI_OP_SET_FREQUENCY, 7030000.0));
        rig->pass(seconds * 1000);
        rig->send(testing::cmd(FOXAPI_OP_RUN, 0.0, 0));
        rig->pass(1000);
        std::FILE* f = std::fopen((out + "/datagrams.bin").c_str(), "wb");
        for (const auto& d : sim.datagrams()) {
            const std::uint32_t n = static_cast<std::uint32_t>(d.second.size());
            std::fwrite(&d.first, sizeof(double), 1, f);
            std::fwrite(&n, sizeof(n), 1, f);
            std::fwrite(d.second.data(), 1, n, f);
        }
        std::fclose(f);
        std::printf("datagrams %zu\n", sim.datagrams().size());
    }

    rig.reset();
    sim.stop();
    timeEndPeriod(1);
    return 0;
}
