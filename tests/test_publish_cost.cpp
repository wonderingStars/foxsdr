// test_publish_cost.cpp - what one publish pass costs on the engine's control thread, and what it waits on (lane E28).
//
// Two field freezes on 0.99.117 (one run, HackRF open for two hours, many plugins fitted) stopped the control thread for 48 s and for good with the pass
// named "publish". A loaded PC must give a slow program, not a stopped one, so the publish pass is held here to four rules, each against the real engine:
//
//   A  ITS WORK GROWS WITH WHAT IS FITTED, NOT WITH THE PRODUCT OF IT. A settled pass and a list rebuild are measured with 28, 56 and 112 plugins
//      (and a catalogue and install records to match). The count is heap allocations, which does not depend on how busy this computer is: four times
//      the plugins must cost about four times as much, not sixteen. The milliseconds are printed beside it and judged by nobody.
//   B  A SETTLED PASS CALLS NO PLUGIN CODE (the preset table's count() and get()).
//   C  IT DOES NOT ASK THE DISK ABOUT PLUGIN FILES: the size a module is listed with is the one the scan measured (LoadedPlugin::fileBytes).
//   D  IT WAITS ON NO LOCK THE DSP THREAD HOLDS WHILE IT IS INSIDE A PLUGIN: a real plugin runner whose decoder never returns.
//   E  IT WAITS ON NO LOCK A HACKRF CONTROL TRANSFER HOLDS: the real HackRf driver over its fake USB, a gain write that never completes.
//   F  A LONG SESSION'S ROWS (5000 bookmarks), measured and printed.
//   G  A SLOW PUBLISH SAYS WHICH PART OF IT WAS SLOW, AND WHETHER THE THREAD WAS RUNNING: the two field reports could not say whether the engine was busy,
//      waiting, or not being run. One log line tells those apart.
//   H  A STOP THAT FINDS THE CONTROL THREAD STILL IN A PASS SAYS WHICH STEP, HOW OLD THE PASS IS AND HOW MUCH OF IT THE THREAD RAN.
//
// No window, no sound, no radio: a hermetic engine.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "core/diag_log.hpp"
#include "engine/engine.hpp"
#include "engine_api_test_env.hpp"
#include "hackrf_fake_usb.hpp"
#include "source/hackrf_source.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Allocations made by THIS thread while armed.
// ---------------------------------------------------------------------------
namespace {
thread_local bool t_counting = false;
thread_local long long t_allocs = 0;
}  // namespace

void* operator new(std::size_t n) {
    if (t_counting) { ++t_allocs; }
    if (void* p = std::malloc(n == 0 ? 1 : n)) { return p; }
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    // The fitted modules, written as a scan would leave them (the host's own vector; nothing is loaded from disk).
    static std::vector<cascade::core::LoadedPlugin>& records(Engine& e) {
        return const_cast<std::vector<cascade::core::LoadedPlugin>&>(e.pluginHost_.plugins());
    }
    static cascade::core::PluginInventory& inventory(Engine& e) { return e.pluginInventory_; }
    static void catalogue(Engine& e, std::vector<cascade::core::PluginCatalogEntry> c) {
        e.catalog_ = std::move(c);
        ++e.catalogSeq_;
    }
    static void countScan(Engine& e) { ++e.pluginScans_; }
    // The folder the engine keeps its settings files in (before anything has asked for it).
    static void settingsFolder(Engine& e, const std::string& folder) { e.wireCFolderForTest_ = folder; }
    static std::vector<cascade::core::PluginCatalogEntry> catalogueNow(Engine& e) { return e.catalog_; }
    static void publish(Engine& e) { (void)e.publishReceiverState(); }
    static std::shared_ptr<const cascade::engine::ApiListBlock> block(Engine& e) { return e.apiLists_; }
    static void stopControlThread(Engine& e) { e.stopControlThread(); }
    static cascade::core::PluginRunner& runner(Engine& e) { return e.pluginRunner_; }
    static void addBookmarks(Engine& e, int n) {
        std::vector<cascade::core::Bookmark> many;
        for (int i = 0; i < n; ++i) {
            cascade::core::Bookmark b;
            b.name = "station " + std::to_string(i);
            b.freqHz = 100.0e6 + 1000.0 * i;
            b.mode = "WFM";
            b.bandwidthHz = 150000.0;
            many.push_back(b);
        }
        for (const cascade::core::Bookmark& b : many) { e.freqMgr_.add(b); }
    }
    // A real HackRf driver, open on its fake USB, installed as the receiver's radio the way an open installs one.
    static void installRadio(Engine& e, std::unique_ptr<cascade::source::DeviceSource> dev, const std::string& kind, const std::string& args) {
        cascade::source::DeviceSource* const raw = dev.get();
        e.adoptDeviceMirrors(*raw, kind, args, raw->sampleRateHz(), false);
        e.pipeline_.setSource(std::move(dev));
        e.receivers_[0]->device_ = raw;
        e.receivers_[0]->sourceKind_ = kind;
        e.receivers_[0]->deviceArgs_ = args;
    }
    static void removeRadio(Engine& e) {
        e.receivers_[0]->device_ = nullptr;
        e.receivers_[0]->sourceKind_ = "siggen";
        e.receivers_[0]->deviceArgs_.clear();
        e.pipeline_.setSource(nullptr);
    }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

// ---------------------------------------------------------------------------
// A set of fitted plugins, a catalogue that lists them, and their install records.
// ---------------------------------------------------------------------------
std::atomic<long long> g_presetCalls{0};
// G and H: the next preset call takes this long - asleep, or busy on the processor.
std::atomic<int> g_slowPresetMs{0};
std::atomic<bool> g_slowPresetBusy{false};
std::atomic<int> g_insideSlowPreset{0};
std::uint32_t presetCount() {
    g_presetCalls.fetch_add(1);
    if (const int ms = g_slowPresetMs.exchange(0); ms > 0) {
        g_insideSlowPreset.fetch_add(1);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        if (g_slowPresetBusy.load()) {
            volatile unsigned long long spin = 0;
            while (std::chrono::steady_clock::now() < until) { spin = spin + 1u; }
        } else {
            std::this_thread::sleep_until(until);
        }
    }
    return 4u;
}
std::int32_t presetGet(std::uint32_t index, CascadePreset* out) {
    g_presetCalls.fetch_add(1);
    std::snprintf(out->label, sizeof(out->label), "Preset %u", index);
    out->frequencyHz = 100.0e6 + 1.0e6 * index;
    out->bandwidthHz = 12500.0;
    return 1;
}
const CascadePresetApi kPresets = {static_cast<std::uint32_t>(sizeof(CascadePresetApi)), &presetCount, &presetGet};

CascadeSettingSpec makeSpec(const char* key) {
    CascadeSettingSpec s{};
    s.structSize = static_cast<std::uint32_t>(sizeof(CascadeSettingSpec));
    std::snprintf(s.key, sizeof(s.key), "%s", key);
    std::snprintf(s.label, sizeof(s.label), "Field %s", key);
    s.kind = CASCADE_SETTING_TEXT;
    s.maxLength = 32;
    return s;
}
const CascadeSettingSpec kSpecs[4] = {makeSpec("callsign"), makeSpec("locator"), makeSpec("server"), makeSpec("note")};
const CascadeSettingsUiApi kSettings = {static_cast<std::uint32_t>(sizeof(CascadeSettingsUiApi)), 4u, kSpecs};

std::string padded(int i) {
    char b[16];
    std::snprintf(b, sizeof(b), "%03d", i);
    return b;
}

constexpr std::uint64_t kScannedBytes = 4242;   // what "the scan measured"
constexpr std::size_t kBytesOnDisk = 10;        // what the file holds now

void fit(cascade::engine::Engine& e, const fs::path& dir, int plugins, int catalogue) {
    auto& records = Access::records(e);
    records.clear();
    cascade::core::PluginInventory& inv = Access::inventory(e);
    inv.plugins.clear();
    for (int i = 0; i < plugins; ++i) {
        const std::string file = "plug-" + padded(i) + "-1.0.0-abi3-win-x64.dll";
        std::ofstream(dir / file, std::ios::binary) << std::string(kBytesOnDisk, 'x');
        cascade::core::LoadedPlugin p;
        p.path = (dir / file).string();
        p.name = "Plugin " + padded(i);
        p.version = "1.0.0";
        p.author = "A maker";
        p.licence = "MIT";
        p.loaded = true;
        p.capabilities = CASCADE_CAP_PRESET;
        p.preset = &kPresets;
        p.settingsUi = &kSettings;
        p.fileBytes = kScannedBytes;
        records.push_back(p);
        cascade::core::InstalledPlugin ip;
        ip.id = "plug-" + padded(i);
        ip.name = p.name;
        ip.version = "1.0.0";
        ip.file = file;
        ip.abiVersion = 3;
        inv.plugins.push_back(ip);
    }
    std::vector<cascade::core::PluginCatalogEntry> cat;
    for (int i = 0; i < catalogue; ++i) {
        cascade::core::PluginCatalogEntry c;
        c.id = "plug-" + padded(i);
        c.name = "Plugin " + padded(i);
        c.version = "1.0.1";
        c.licence = "MIT";
        c.summary = std::string(120, 's');
        c.description = std::string(900, 'd');
        c.abiVersion = 3;
        c.compatible = true;
        cascade::core::PluginPlatform pf;
        pf.os = cascade::core::PluginRepo::hostOs();
        pf.arch = cascade::core::PluginRepo::hostArch();
        pf.file = "plug-" + padded(i) + "-1.0.1-abi3-win-x64.dll";
        pf.sizeBytes = 100000;
        c.platforms.push_back(pf);
        cat.push_back(c);
    }
    Access::catalogue(e, std::move(cat));
    Access::countScan(e);
}

struct Cost {
    double meanMs = 0.0;
    double maxMs = 0.0;
    long long allocs = 0;       // per pass
    double presetCalls = 0.0;   // per pass
};

template <class Before>
Cost measure(cascade::engine::Engine& e, int passes, Before&& before) {
    Cost c;
    long long allocs = 0;
    const long long calls0 = g_presetCalls.load();
    double total = 0.0;
    for (int i = 0; i < passes; ++i) {
        before();
        t_allocs = 0;
        const auto t0 = std::chrono::steady_clock::now();
        t_counting = true;
        Access::publish(e);
        t_counting = false;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        allocs += t_allocs;
        total += ms;
        c.maxMs = ms > c.maxMs ? ms : c.maxMs;
    }
    c.meanMs = total / passes;
    c.allocs = allocs / passes;
    c.presetCalls = static_cast<double>(g_presetCalls.load() - calls0) / passes;
    return c;
}

Cost settled(cascade::engine::Engine& e) {
    Access::publish(e);
    Access::publish(e);
    return measure(e, 10, [] {});
}
Cost rebuilt(cascade::engine::Engine& e) {
    Access::publish(e);
    return measure(e, 5, [&e] { Access::countScan(e); });
}

void row(const char* what, const Cost& c) {
    std::printf("  %-46s mean %9.2f ms   max %9.2f ms   allocations %9lld   plugin preset calls %7.0f\n", what, c.meanMs, c.maxMs, c.allocs, c.presetCalls);
}

// Releases a stuck call after `ms`, so a pass that waits for it ends (late) instead of hanging the test.
class Releaser {
public:
    Releaser(std::atomic<bool>& stuck, int ms) : stuck_(stuck), t_([this, ms] {
        // (by the clock: a count of short sleeps runs long on Windows)
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (!cancel_.load() && std::chrono::steady_clock::now() < until) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        stuck_.store(false);
    }) {}
    ~Releaser() {
        cancel_.store(true);
        t_.join();
    }

private:
    std::atomic<bool>& stuck_;
    std::atomic<bool> cancel_{false};
    std::thread t_;
};

// The lines of the log ring that hold `needle`, and the number after `after` in one (-1 when it is not there).
std::vector<std::string> logLines(const std::string& needle) {
    std::vector<std::string> out;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(needle) != std::string::npos) { out.push_back(line); }
    }
    return out;
}
long long numberAfter(const std::vector<std::string>& lines, const std::string& after) {
    if (lines.empty()) { return -1; }
    const std::size_t at = lines.back().find(after);
    if (at == std::string::npos) { return -1; }
    return std::atoll(lines.back().c_str() + at + after.size());
}

double timedPublishMs(cascade::engine::Engine& e) {
    const auto t0 = std::chrono::steady_clock::now();
    Access::publish(e);
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// ---------------------------------------------------------------------------
// D: a decoder that does not come back.
// ---------------------------------------------------------------------------
std::atomic<bool> g_decoderStuck{false};
std::atomic<int> g_insideDecoder{0};
void* decoderCreate(std::uint32_t) {
    static int instance = 0;
    return &instance;
}
void decoderProcess(void*, const float*, std::size_t) {
    g_insideDecoder.fetch_add(1);
    while (g_decoderStuck.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
}
std::int32_t decoderPoll(void*, char*, std::size_t) { return 0; }
void decoderDestroy(void*) {}
const CascadeDecoderApi kStuckDecoder = {static_cast<std::uint32_t>(sizeof(CascadeDecoderApi)), 0u, &decoderCreate, &decoderProcess, &decoderPoll, &decoderDestroy};

// ---------------------------------------------------------------------------
// E: a HackRF whose control transfer does not complete.
// ---------------------------------------------------------------------------
class StuckHackRfUsb final : public cascade::test::FakeHackRfUsb {
public:
    std::atomic<bool> stuck{false};
    std::atomic<int> inside{0};
    int controlOut(std::uint8_t requestType, std::uint8_t request, std::uint16_t value, std::uint16_t index, const std::uint8_t* data, std::size_t len,
                   unsigned timeoutMs) override {
        hold();
        return cascade::test::FakeHackRfUsb::controlOut(requestType, request, value, index, data, len, timeoutMs);
    }
    int controlIn(std::uint8_t requestType, std::uint8_t request, std::uint16_t value, std::uint16_t index, std::uint8_t* data, std::size_t len,
                  unsigned timeoutMs) override {
        hold();
        return cascade::test::FakeHackRfUsb::controlIn(requestType, request, value, index, data, len, timeoutMs);
    }

private:
    void hold() {
        if (!stuck.load()) { return; }
        inside.fetch_add(1);
        while (stuck.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    }
};

}  // namespace

int main() {
    engine_api_test::hermetic("publishcost");
    const fs::path dir = fs::temp_directory_path() / ("foxsdr_publish_cost_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);

    cascade::engine::Engine e;
    const fs::path settingsDir = dir / "settings" / "foxsdr";
    fs::create_directories(settingsDir);
    Access::settingsFolder(e, settingsDir.string());
    e.initialise();

    // -----------------------------------------------------------------------
    std::printf("A/B: one publish pass by what is fitted (plugins / catalogue entries / install records)\n");
    const int sizes[][2] = {{0, 0}, {28, 35}, {56, 70}, {112, 140}};
    Cost s[4];
    Cost r[4];
    for (int k = 0; k < 4; ++k) {
        fit(e, dir, sizes[k][0], sizes[k][1]);
        s[k] = settled(e);
        r[k] = rebuilt(e);
        char label[64];
        std::snprintf(label, sizeof(label), "%3d/%3d settled pass (nothing changed)", sizes[k][0], sizes[k][1]);
        row(label, s[k]);
        std::snprintf(label, sizeof(label), "%3d/%3d pass that rebuilds the lists", sizes[k][0], sizes[k][1]);
        row(label, r[k]);
    }
    // Four times as many of everything: about four times the work. Six allows for fixed costs and containers that grow; sixteen is a product.
    const long long settledSmall = s[1].allocs - s[0].allocs;
    const long long settledBig = s[3].allocs - s[0].allocs;
    std::printf("A: settled pass, allocations above an empty bench: %lld at 28/35, %lld at 112/140\n", settledSmall, settledBig);
    CHECK(settledBig <= 6 * settledSmall + 200);
    const long long rebuildSmall = r[1].allocs - r[0].allocs;
    const long long rebuildBig = r[3].allocs - r[0].allocs;
    std::printf("A: rebuild pass, allocations above an empty bench: %lld at 28/35, %lld at 112/140\n", rebuildBig == 0 ? 0 : rebuildSmall, rebuildBig);
    CHECK(rebuildBig <= 6 * rebuildSmall + 200);
    std::printf("B: plugin preset calls per settled pass at 112 plugins: %.0f\n", s[3].presetCalls);
    CHECK(s[3].presetCalls == 0.0);

    // -----------------------------------------------------------------------
    // C: the size listed is the scan's, whatever the file holds now, and with the file gone.
    {
        fit(e, dir, 3, 3);
        Access::publish(e);
        const auto first = Access::block(e);
        CHECK(first && first->plugins.size() == 3u);
        const unsigned long long listed = first && !first->plugins.empty() ? static_cast<unsigned long long>(first->plugins[0].sizeBytes) : 0ull;
        std::printf("C: module listed as %llu bytes (the scan measured %llu, the file now holds %zu)\n", listed,
                    static_cast<unsigned long long>(kScannedBytes), kBytesOnDisk);
        CHECK(listed == kScannedBytes);
    }

    // C2: nor whether the settings file is there. It is asked once; a rebuild after the file appears says what it said (the wizard's own "done" changes it,
    // tests/test_engine_api_wire_c_sys.cpp).
    {
        const auto neededNow = [&e] {
            const auto b = Access::block(e);
            if (!b) { return std::string("no block"); }
            const auto f = b->facts.find("sys.firstrun.needed");
            return f == b->facts.end() ? std::string("absent") : f->second.value;
        };
        Access::countScan(e);
        Access::publish(e);
        const std::string before = neededNow();
        std::ofstream(settingsDir / "config.json") << "{}";
        Access::countScan(e);
        Access::publish(e);
        const std::string after = neededNow();
        std::printf("C2: first-run check before the settings file appeared: %s, on the rebuild after: %s\n", before.c_str(), after.c_str());
        CHECK(before == "1");
        CHECK(after == before);
        std::error_code rm;
        fs::remove(settingsDir / "config.json", rm);
    }

    // -----------------------------------------------------------------------
    // (this needs a decoder called inline, on the thread that holds the lock: since 0.99.122 audio decoders have threads of their own, so those
    // are switched off for this part. A plug-in that transmits, or is also in the audio chain, is still called this way.)
    cascade::core::PluginRunner::setIqWorkersEnabledForTest(false);
    // D: the DSP thread is inside a decoder, holding the runner's lock.
    {
        fit(e, dir, 28, 35);
        cascade::core::LoadedPlugin stuck = Access::records(e)[0];
        stuck.capabilities = CASCADE_CAP_DECODER;
        stuck.decoder = &kStuckDecoder;
        stuck.preset = nullptr;
        Access::records(e)[0] = stuck;
        Access::countScan(e);
        Access::runner(e).rebuild(std::vector<cascade::core::LoadedPlugin>{stuck}, 48000.0, 2.4e6, 100.0e6);
        CHECK(Access::runner(e).activeCount() == 1u);
        Access::publish(e);
        Access::publish(e);
        const std::string feedingBefore = Access::block(e) && !Access::block(e)->decoders.empty() ? (Access::block(e)->decoders[0].running ? "running" : "not running") : "none";

        g_insideDecoder.store(0);
        g_decoderStuck.store(true);
        std::thread dsp([&e] {
            std::vector<float> audio(256, 0.0f);
            Access::runner(e).processAudio(audio.data(), audio.size());
        });
        while (g_insideDecoder.load() == 0) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        double settledMs = 0.0;
        double rebuildMs = 0.0;
        {
            Releaser releaser(g_decoderStuck, 4000);
            settledMs = timedPublishMs(e);
        }
        // (the releaser has let the decoder go: hold it again for the rebuild)
        dsp.join();
        g_insideDecoder.store(0);
        g_decoderStuck.store(true);
        std::thread dsp2([&e] {
            std::vector<float> audio(256, 0.0f);
            Access::runner(e).processAudio(audio.data(), audio.size());
        });
        while (g_insideDecoder.load() == 0) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        {
            Releaser releaser(g_decoderStuck, 4000);
            Access::countScan(e);
            rebuildMs = timedPublishMs(e);
        }
        dsp2.join();
        std::printf("D: DSP thread stuck inside a decoder: settled pass %.1f ms, rebuild pass %.1f ms (the decoder is let go after 4000 ms); first decoder %s\n",
                    settledMs, rebuildMs, feedingBefore.c_str());
        CHECK(settledMs < 2000.0);
        CHECK(rebuildMs < 2000.0);

        // D2: WITH THE LOCK FREE THE PUBLISH READS ARE THE PLAIN ONES, and they follow a stop - the rows a stopped decoder leaves are not kept on from before.
        cascade::core::PluginRunner& runner = Access::runner(e);
        const auto same = [&runner, &stuck](const char* when) {
            std::size_t plainActive = 0, publishActive = 0;
            std::vector<std::string> plainKeys, publishKeys;
            runner.feedSnapshot(plainActive, plainKeys);
            runner.publishFeedSnapshot(publishActive, publishKeys);
            const std::vector<cascade::core::DecoderStatus> plain = runner.status();
            const std::vector<cascade::core::DecoderStatus> published = runner.publishStatus();
            bool rows = plain.size() == published.size();
            for (std::size_t i = 0; rows && i < plain.size(); ++i) {
                rows = plain[i].key == published[i].key && plain[i].reason == published[i].reason && plain[i].detail == published[i].detail;
            }
            std::uint64_t g1 = 0, f1 = 0, g2 = 0, f2 = 0;
            char n1[64] = {};
            char n2[64] = {};
            const bool p1 = runner.audioPathSnapshot(g1, f1, n1, sizeof(n1));
            const bool p2 = runner.publishAudioPathSnapshot(g2, f2, n2, sizeof(n2));
            const std::string key = cascade::core::pluginKey(stuck);
            std::printf("D2: %s: fed %zu/%zu, rows %zu/%zu\n", when, plainActive, publishActive, plain.size(), published.size());
            CHECK(plainActive == publishActive && plainKeys == publishKeys && rows);
            CHECK(p1 == p2 && g1 == g2 && f1 == f2 && std::string(n1) == std::string(n2));
            CHECK(runner.playingPlugin() == runner.publishPlayingPlugin() && runner.txBits(key) == runner.publishTxBits(key));
            CHECK(runner.statusGeneration() == runner.publishStatusGeneration());
        };
        same("running");
        runner.stopPlugin(cascade::core::pluginKey(stuck));
        same("after the stop");
        CHECK(runner.publishStatus().empty());
        runner.clear();
        same("after a clear");
    }

    // -----------------------------------------------------------------------
    // E: the HackRf driver with a gain write that never completes (it holds the driver's device lock), its reader in a bulk read that never returns.
    {
        fit(e, dir, 28, 35);
        cascade::usb::UsbDeviceInfo info;
        info.vid = 0x1d50;
        info.pid = 0x6089;
        info.serial = "0000000000000000457863c800000000";
        info.path = "fake-hackrf";
        info.description = "HackRF One";
        auto owned = std::make_unique<StuckHackRfUsb>();
        StuckHackRfUsb* const usb = owned.get();
        auto holder = std::make_shared<std::unique_ptr<cascade::usb::UsbDevice>>(std::move(owned));
        auto radio = std::make_unique<cascade::source::HackRfSource>();
        cascade::source::HackRfSource* const driver = radio.get();
        driver->setTransportForTest({info}, [holder](const std::string&, std::string& error) {
            if (*holder == nullptr) { error = "fake: already handed out"; }
            return std::move(*holder);
        });
        const bool opened = driver->open("");
        if (!opened) { std::printf("E: open() said: %s\n", driver->lastError()); }
        CHECK(opened);
        CHECK(driver->setSampleRateHz(10.0e6));
        Access::installRadio(e, std::move(radio), "hackrf", "serial=" + info.serial);
        const Cost healthy = settled(e);
        row("HackRF One open, healthy, settled pass", healthy);

        usb->stuck.store(true);
        std::thread writer([driver] { (void)driver->setGainDb("LNA", 16.0); });
        while (usb->inside.load() == 0) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        double settledMs = 0.0;
        double rebuildMs = 0.0;
        {
            Releaser releaser(usb->stuck, 4000);
            settledMs = timedPublishMs(e);
            Access::countScan(e);
            rebuildMs = timedPublishMs(e);
        }
        writer.join();
        std::printf("E: HackRF control transfer stuck: settled pass %.1f ms, rebuild pass %.1f ms\n", settledMs, rebuildMs);
        CHECK(settledMs < 2000.0);
        CHECK(rebuildMs < 2000.0);
        Access::removeRadio(e);
    }

    // -----------------------------------------------------------------------
    // F: a long session's rows.
    {
        fit(e, dir, 28, 35);
        row("28/35 settled, before the rows", settled(e));
        Access::addBookmarks(e, 5000);
        row("28/35 settled, with 5000 bookmarks", settled(e));
        row("28/35 rebuild, with 5000 bookmarks", rebuilt(e));
    }

    // -----------------------------------------------------------------------
    // G: a publish made slow in one of its parts, once asleep and once busy. (After a rescan of the same files the list block keeps its presets, so the first
    // to ask the modules again is the web status.)
    long long ranAsleep = 0;
    for (const bool busy : {false, true}) {
        fit(e, dir, 3, 3);
        Access::publish(e);
        Access::publish(e);
        const std::size_t before = logLines("engine pass: publish, ").size();
        g_slowPresetBusy.store(busy);
        g_slowPresetMs.store(1300);
        Access::countScan(e);   // a rescan: the presets are asked for again
        Access::publish(e);
        const std::vector<std::string> lines = logLines("engine pass: publish, ");
        const long long took = numberAfter(lines, "publish, the web status took ");
        const long long ran = numberAfter(lines, "of which it ran ");
        std::printf("G: a publish held %s for 1300 ms in the web status: %zu new line(s), took %lld ms, ran %lld ms\n", busy ? "BUSY" : "ASLEEP",
                    lines.size() - before, took, ran);
        if (!lines.empty()) { std::printf("   %s\n", lines.back().c_str()); }
        CHECK(lines.size() == before + 1u);
        CHECK(took >= 1300);
        // WHAT THE FIGURE TELLS APART is a thread that was busy from one that was not on a processor at all. How much of its time a busy thread gets is the
        // machine's: 265 and 656 ms of 1300 were both measured here with other builds running, so the busy case is held against the asleep one, not against
        // the length. (The same is true of a field report: near nothing is a wait or no processor; a part of the length is a processor shared.)
        if (busy) {
            CHECK(ran >= ranAsleep + 100);
        } else {
            ranAsleep = ran;
            CHECK(ran >= 0 && ran <= 100);
        }
    }

    // -----------------------------------------------------------------------
    // H: the control thread is stopped while a pass of its own is held in publish.
    {
        fit(e, dir, 3, 3);
        e.startControlThread();
        g_insideSlowPreset.store(0);
        g_slowPresetBusy.store(false);
        CHECK(e.runOnPass([] {}));
        e.postToPass([&e] {
            g_slowPresetMs.store(4500);
            Access::countScan(e);
        });
        for (int i = 0; i < 5000 && g_insideSlowPreset.load() == 0; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        CHECK(g_insideSlowPreset.load() > 0);
        Access::stopControlThread(e);
        const std::vector<std::string> lines = logLines("engine: the pass it is in: ");
        const long long old = numberAfter(lines, "step, ");
        const long long ran = numberAfter(lines, "of which the thread ran ");
        std::printf("H: stopped during a held publish: %zu line(s), pass %lld ms old, ran %lld ms\n", lines.size(), old, ran);
        if (!lines.empty()) { std::printf("   %s\n", lines.back().c_str()); }
        CHECK(lines.size() == 1u);
        CHECK(!lines.empty() && lines.back().find("in: the publish step, ") != std::string::npos);
        CHECK(old >= 3000);
        CHECK(ran >= 0 && ran <= 500);
    }

    // -----------------------------------------------------------------------
    // I: THE COMPANION SHELF KEEPS ITSELF FRESH WHILE THE ENGINE PUBLISHES. Its states are read by a worker, again every 2 s while somebody has looked in the
    // last 60 s (core/companion_state_cache.hpp), so that a companion program fitted or taken away outside FoxSDR shows by itself. The web status looked on
    // every pass; a status that only reads the list rebuild's answers would stop looking, and after a quiet minute nothing would be read again. This case
    // has to outlast that minute.
    {
        static std::atomic<int> refreshes{0};
        fit(e, dir, 3, 3);
        std::vector<cascade::core::PluginCatalogEntry> cat = Access::catalogueNow(e);
        cat[0].companion.present = true;
        cat[0].companion.program.file = "a-companion-program.exe";
        Access::catalogue(e, std::move(cat));
        cascade::core::companion::StateCache::setDiskHookForTest([] { refreshes.fetch_add(1); });
        const auto start = std::chrono::steady_clock::now();
        int atQuiet = -1;
        while (std::chrono::steady_clock::now() - start < std::chrono::seconds(68)) {
            Access::publish(e);
            if (atQuiet < 0 && std::chrono::steady_clock::now() - start >= std::chrono::seconds(63)) { atQuiet = refreshes.load(); }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        const int later = refreshes.load() - atQuiet;
        cascade::core::companion::StateCache::setDiskHookForTest({});
        std::printf("I: companion refreshes: %d in the first 63 s of publishing, %d in the 5 s after\n", atQuiet, later);
        CHECK(atQuiet > 0);
        CHECK(later >= 1);
    }

    Access::records(e).clear();
    std::error_code ec;
    fs::remove_all(dir, ec);
    return testSummary("test_publish_cost");
}
