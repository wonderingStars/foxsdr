// test_engine_api_mode_passband.cpp - A PASSBAND SET BY HAND IS REMEMBERED PER MODE (lane E18; testers on 0.99.117: "choosing another setting or band wiped what had
// been set up"), held against the real engine through the C table and its own passes, and against the settings file.
//
//   P1  in a session: a width set by hand comes back with its mode, after a trip to another mode and back; a mode never set takes its own default
//   P2  every hand that sets a width is remembered: the slider and CAT (SET_BANDWIDTH), the list (SET_BANDWIDTH_STEP), a drag on the band edge, the FM widths
//   P3  nothing else writes the memory: a preset's width, a width a window RECALLS with a stored tune (SET_BANDWIDTH, FOXAPP_BANDWIDTH_RECALLED), a bookmark's
//   P4  a preset that names no width takes the remembered one for its mode
//   P5  across a restart: the memory and the width in force are saved, loaded by a second engine, and come back with their modes
//   P6  the settings file: no key until something is remembered; an older file without it loads as before; bad entries are dropped one by one
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "check.hpp"
#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "core/user_presets.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void fill(Engine& e, cascade::core::AppConfig& c) { e.fillConfig(c); }
    static void apply(Engine& e, const cascade::core::AppConfig& c) { e.applyConfig(c); }
    static void userPreset(Engine& e, const cascade::core::UserPreset& u) { e.userPresets_.push_back(u); }
    static void bookmark(Engine& e, double hz, const char* mode, double bw) {
        cascade::core::Bookmark b;
        b.freqHz = hz;
        b.mode = mode;
        b.bandwidthHz = bw;
        e.tuneToBookmark(b);
    }
};
}  // namespace cascade::gui
using Access = cascade::gui::AppWindowTestAccess;
using cascade::core::AppConfig;
using cascade::core::ConfigStore;
using json = nlohmann::json;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";
const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

struct Rig {
    cascade::engine::Engine eng;
    std::unique_ptr<testing::Session> local;
    Rig() {
        eng.configureApi(kHooks);
        eng.initialise();
        eng.controlPass();
        local = std::make_unique<testing::Session>(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, testing::kAllGrants);
        CHECK(local->ok());
        pass(3);
    }
    std::int32_t status(std::uint32_t op, double n0 = 0.0, long long i0 = 0, const char* text = "") {
        const FoxCommand c = testing::cmd(op, n0, i0, text);
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        const int32_t n = api()->submit(local->raw(), &c, 1, &sr);
        if (n < 0 || sr.status != FOXAPI_OK) { return n < 0 ? n : sr.status; }
        for (int i = 0; i < 40; ++i) {
            eng.controlPass();
            FoxCommandResult r[16];
            for (auto& x : r) { x.structSize = sizeof(x); }
            const int32_t got = api()->poll_results(local->raw(), r, 16);
            for (int32_t k = 0; k < got; ++k) {
                if (r[k].ticket == sr.ticket) {
                    pass(3);
                    return r[k].status;
                }
            }
        }
        return -1000;
    }
    FoxReceiverState state() {
        FoxReceiverState st{};
        st.structSize = sizeof(st);
        api()->read_radio_state(local->raw(), 1, &st);
        return st;
    }
    double width() { return state().bandwidthHz; }
    void pass(int n) {
        for (int i = 0; i < n; ++i) { eng.controlPass(); }
    }
    void mode(std::uint32_t demod) { CHECK_EQ(status(FOXAPI_OP_SET_MODE, 0.0, demod), FOXAPI_OK); }
    void hand(double hz) { CHECK_EQ(status(FOXAPI_OP_SET_BANDWIDTH, hz), FOXAPI_OK); }
    bool widthIs(double hz) {
        const double w = width();
        if (std::fabs(w - hz) >= 1.0) { std::printf("    the passband is %.0f Hz, not %.0f\n", w, hz); }
        return std::fabs(w - hz) < 1.0;
    }
};

void testInSession() {
    std::printf("P1: a hand-set width comes back with its mode\n");
    Rig r;
    r.mode(FOXAPI_DEMOD_NFM);
    r.hand(82650.0);
    r.mode(FOXAPI_DEMOD_USB);
    CHECK(r.widthIs(3000.0));      // USB was never set: its own default
    r.hand(3500.0);
    r.mode(FOXAPI_DEMOD_NFM);
    CHECK(r.widthIs(82650.0));
    r.mode(FOXAPI_DEMOD_USB);
    CHECK(r.widthIs(3500.0));
    r.mode(FOXAPI_DEMOD_AM);
    CHECK(r.widthIs(10000.0));
    r.mode(FOXAPI_DEMOD_AM);       // the lit key pressed again keeps the default: nothing was set in AM
    CHECK(r.widthIs(10000.0));
    // GO BACK writes nothing: back from USB to AM, the USB memory is as it was
    r.mode(FOXAPI_DEMOD_USB);
    CHECK_EQ(r.status(FOXAPP_OP_RETUNE_UNDO), FOXAPI_OK);
    r.mode(FOXAPI_DEMOD_USB);
    CHECK(r.widthIs(3500.0));
}

void testEveryHand() {
    std::printf("P2: every hand that sets a width is remembered\n");
    Rig r;
    r.mode(FOXAPI_DEMOD_AM);
    CHECK_EQ(r.status(FOXAPP_OP_SET_BANDWIDTH_STEP, 0.0, 4), FOXAPI_OK);   // the list: 6 kHz
    r.mode(FOXAPI_DEMOD_USB);
    CHECK_EQ(r.status(FOXAPP_OP_SET_BANDWIDTH_DRAG, 4100.0), FOXAPI_OK);   // a drag on the band edge
    CHECK_EQ(r.status(FOXAPP_OP_BANDWIDTH_DRAG_END), FOXAPI_OK);
    r.mode(FOXAPI_DEMOD_NFM);
    CHECK_EQ(r.status(FOXAPP_OP_SET_FM_WIDTH, 0.0, 1), FOXAPI_OK);        // the FM widths: medium
    const double narrow = r.width();
    CHECK(std::fabs(narrow - 12500.0) > 1.0);   // (not NFM's own 12.5 kHz, or the check below would prove nothing)
    r.mode(FOXAPI_DEMOD_AM);
    CHECK(r.widthIs(6000.0));
    r.mode(FOXAPI_DEMOD_USB);
    CHECK(r.widthIs(4100.0));
    r.mode(FOXAPI_DEMOD_NFM);
    CHECK(r.widthIs(narrow));
}

void testNothingElseWrites() {
    std::printf("P3: a preset's width, a recalled width and a bookmark's do not write the memory\n");
    Rig r;
    r.mode(FOXAPI_DEMOD_NFM);
    r.hand(82650.0);
    CHECK_EQ(r.status(FOXAPI_OP_PLUGIN_PRESET, 0.0, 0, "Page Probe B"), FOXAPI_OK);   // NFM, 12.5 kHz
    CHECK(r.widthIs(12500.0));
    r.mode(FOXAPI_DEMOD_USB);
    r.mode(FOXAPI_DEMOD_NFM);
    CHECK(r.widthIs(82650.0));
    FoxCommand recalled = testing::cmd(FOXAPI_OP_SET_BANDWIDTH, 9000.0, FOXAPP_BANDWIDTH_RECALLED);
    CHECK_EQ(r.status(recalled.op, recalled.num[0], recalled.ival[0]), FOXAPI_OK);
    CHECK(r.widthIs(9000.0));      // it still sets the width...
    r.mode(FOXAPI_DEMOD_USB);
    r.mode(FOXAPI_DEMOD_NFM);
    CHECK(r.widthIs(82650.0));     // ...and leaves the hand's alone
    Access::bookmark(r.eng, 100.3e6, "NFM", 15000.0);
    CHECK_EQ(r.status(FOXAPI_OP_SET_VOLUME, 0.2), FOXAPI_OK);
    CHECK(r.widthIs(15000.0));
    r.mode(FOXAPI_DEMOD_USB);
    r.mode(FOXAPI_DEMOD_NFM);
    CHECK(r.widthIs(82650.0));
}

void testAPresetWithNoWidth() {
    std::printf("P4: a preset that names no width takes the remembered one for its mode\n");
    Rig r;
    r.mode(FOXAPI_DEMOD_USB);
    r.hand(3500.0);
    r.mode(FOXAPI_DEMOD_NFM);
    // one of the user's own presets that names a mode and no width (bandwidthHz 0, as a hand-written one may)
    cascade::core::UserPreset u;
    u.plugin = cascade::core::userPresetKey("page_probe_a.dll");
    u.label = "no width";
    u.frequencyHz = 145.0e6;
    u.demodMode = CASCADE_DEMOD_USB;
    u.bandwidthHz = 0.0;
    Access::userPreset(r.eng, u);
    CHECK_EQ(r.status(FOXAPP_OP_USER_PRESET_APPLY, 0.0, 0, "page_probe_a.dll"), FOXAPI_OK);
    CHECK_EQ(r.state().demodMode, static_cast<std::uint32_t>(FOXAPI_DEMOD_USB));
    CHECK(r.widthIs(3500.0));
}

void testAcrossARestart() {
    std::printf("P5: across a restart\n");
    std::string file;
    {
        Rig r;
        r.mode(FOXAPI_DEMOD_NFM);
        r.hand(82650.0);
        r.mode(FOXAPI_DEMOD_USB);
        r.hand(3500.0);
        r.mode(FOXAPI_DEMOD_AM);
        AppConfig c;
        Access::fill(r.eng, c);
        file = ConfigStore::serialize(c);
    }
    const json doc = json::parse(file);
    CHECK(doc.contains("modePassbandHz"));
    CHECK_EQ(doc["schemaVersion"].get<int>(), 1);
    AppConfig c;
    std::string error;
    CHECK(ConfigStore::parse(file, "test", c, error));
    Rig r;
    Access::apply(r.eng, c);
    CHECK_EQ(r.status(FOXAPI_OP_SET_VOLUME, 0.2), FOXAPI_OK);
    CHECK_EQ(r.state().demodMode, static_cast<std::uint32_t>(FOXAPI_DEMOD_AM));
    CHECK(r.widthIs(10000.0));
    r.mode(FOXAPI_DEMOD_NFM);
    CHECK(r.widthIs(82650.0));
    r.mode(FOXAPI_DEMOD_USB);
    CHECK(r.widthIs(3500.0));
}

void testTheFile() {
    std::printf("P6: the settings file\n");
    const AppConfig fresh;
    CHECK(fresh.modePassbandHz.empty());
    CHECK(!json::parse(ConfigStore::serialize(fresh)).contains("modePassbandHz"));   // a user who never set a width gains no key
    const char* kOld = R"({"schemaVersion": 1, "centerHz": 98500000.0, "mode": "WFM", "bandwidthHz": 150000.0})";
    AppConfig old;
    std::string error;
    CHECK(ConfigStore::parse(kOld, "test", old, error));
    CHECK(old.modePassbandHz.empty());
    CHECK_EQ(old.mode, std::string("WFM"));
    CHECK_EQ(old.bandwidthHz, 150000.0);
    {
        Rig r;
        Access::apply(r.eng, old);
        CHECK_EQ(r.status(FOXAPI_OP_SET_VOLUME, 0.2), FOXAPI_OK);
        CHECK(r.widthIs(150000.0));
        r.mode(FOXAPI_DEMOD_NFM);
        CHECK(r.widthIs(12500.0));   // as today: the mode's own
    }
    AppConfig in;
    in.modePassbandHz = {{"NFM", 82650.0}, {"USB", 3500.0}};
    AppConfig out;
    CHECK(ConfigStore::parse(ConfigStore::serialize(in), "test", out, error));
    CHECK(out.modePassbandHz == in.modePassbandHz);
    AppConfig bad;
    CHECK(ConfigStore::parse(R"({"modePassbandHz": {"NFM": 82650, "PACKET": 9000, "USB": "wide", "AM": -5, "CW": 0, "LSB": 1e30, "DSB": 2000}})", "test", bad, error));
    CHECK_EQ(bad.modePassbandHz.size(), static_cast<std::size_t>(1));   // the one good entry (DSB at 2 kHz is under the receiver's floor and is dropped with the rest)
    CHECK_EQ(bad.modePassbandHz["NFM"], 82650.0);
    AppConfig wrong;
    CHECK(ConfigStore::parse(R"({"modePassbandHz": [1, 2, 3]})", "test", wrong, error));
    CHECK(wrong.modePassbandHz.empty());
}

}  // namespace

int main() {
    engine_api_test::hermetic("mode_passband");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    namespace fs = std::filesystem;
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path dir = fs::temp_directory_path() / ("foxsdr_mode_passband_plugins_" + std::to_string(pid));
    std::error_code ec;
    fs::create_directories(dir, ec);
    int copied = 0;
    for (const fs::directory_entry& e : fs::directory_iterator(fs::path(FIXTURE_PAGE_PROBES_DIR), ec)) {
        const std::string ext = e.path().extension().string();
        if (ext != ".dll" && ext != ".so" && ext != ".dylib") { continue; }
        fs::copy_file(e.path(), dir / e.path().filename(), fs::copy_options::overwrite_existing, ec);
        ++copied;
    }
    CHECK_EQ(copied, 3);
    engine_api_test::setEnv("CASCADE_PLUGIN_DIR_TEST", dir.string());
    testInSession();
    testEveryHand();
    testNothingElseWrites();
    testAPresetWithNoWidth();
    testAcrossARestart();
    testTheFile();
    return check::finish("test_engine_api_mode_passband");
}
