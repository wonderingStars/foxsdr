// test_engine_api_hpsdr_ft8preset.cpp - THE REAL FT8 PLUGIN'S 15 m PRESET ON A HERMES-LITE 2 (lane FQ1 round 2 of 0.99.120).
//
// A 0.99.119 user with a Hermes-Lite 2 (radio 1) and a signal-generator test radio (radio 2) saw 21.100.500 where 21.074.000 is the FT8 15 m dial. Here the REAL FT8 plugin (argument 1, else
// $FQ1_FT8_DLL; a copy is put in a scratch plugin folder, the owner's own folder is never read) is loaded through the engine, and its 21.074 MHz preset is pressed through the C table with
//   - radio 1 or radio 2 the session's focused ("selected") radio,
//   - a VFO offset of 0, +26 500 and -12 000 Hz already set on radio 1,
//   - the plugin on radio 1 or placed on radio 2.
// Printed for every case: the counter (centre + offset) of both radios, the frequency word the Hermes stand-in was sent, the status lines (the preset note, the tune mismatch note).
// The assertions are the ones that must hold whatever the case: the radio that moved shows exactly the preset's 21 074 000, and the Hermes' word plus its offset is that figure.
// The stand-in (tests/hpsdr_netsim.hpp) is UNVERIFIED against a real radio. A machine without the plugin file SKIPS.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <filesystem>

#include "hpsdr_netsim.hpp"
#include "wire1_rig.hpp"

namespace fs = std::filesystem;

namespace {

using cascade::core::SavedRadio;
using netsim::NetSim;

constexpr double kDial = 21074000.0;
constexpr std::uint32_t kFt8Index15m = 6;   // "FT8  21.074 MHz USB (15 m)" in the plugin's table
fs::path g_plugins;
std::string pluginDirText() { return g_plugins.string(); }

AppConfig savedHermes(const NetSim& sim, double centreHz) {
    AppConfig c;
    c.sourceKind = "hpsdr1";
    c.nativeArgs = "hpsdr1=127.0.0.1:" + std::to_string(sim.port());
    c.sampleRateHz = 192000.0;
    c.centerHz = centreHz;
    c.mode = "USB";
    c.bandwidthHz = 2700.0;
    SavedRadio two;
    two.number = 2;
    two.sourceKind = "siggen";
    two.sampleRateHz = 2000000.0;
    two.toneHz = 5000.0;
    two.centerHz = 14074000.0;
    two.mode = "USB";
    two.bandwidthHz = 12124.0;
    c.radios.push_back(two);
    return c;
}

std::string statusLines(Rig& r) {
    std::string out;
    const int32_t n = api()->read_list(r.s->raw(), FOXAPI_LIST_STATUS_LINES, 0, nullptr);
    for (int32_t i = 0; i < n; ++i) {
        FoxListItem it{};
        it.structSize = sizeof(it);
        api()->read_list(r.s->raw(), FOXAPI_LIST_STATUS_LINES, static_cast<std::uint32_t>(i), &it);
        out += std::string(" [") + it.name + ": " + it.detail + "]";
    }
    return out;
}

void oneCase(const std::string& dll, double offsetHz, std::uint32_t focus, bool pluginOnRadio2) {
    NetSim sim;
    CHECK(sim.start());
    const AppConfig saved = savedHermes(sim, 14074000.0);
    Rig r(&saved);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RUN, 0.0, 1)).status(), FOXAPI_OK);
    CHECK(r.until([&] { return r.fact("radio.1.source") == "hpsdr1" && r.fact("radio.1.data") == "1"; }, 20000));
    r.pump(30);
    {   // (always sent: the engine's own default offset is 94.5 kHz, not 0)
        FoxCommand c = testing::cmd(FOXAPI_OP_SET_VFO_OFFSET, offsetHz);
        c.target = 1;
        CHECK_EQ(r.send(c).status(), FOXAPI_OK);
    }
    if (pluginOnRadio2) {
        FoxCommand c = testing::cmd(FOXAPI_OP_PLUGIN_RADIO, 0.0, 2, dll.c_str());
        c.ival[1] = 1;
        CHECK_EQ(r.send(c).status(), FOXAPI_OK);
    }
    if (focus != 1) {
        CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RADIO_FOCUS, 0.0, focus)).status(), FOXAPI_OK);
    }
    r.pump(50);
    const FoxReceiverState b1 = r.radio(1), b2 = r.radio(2);
    const auto press = r.send(testing::cmd(FOXAPI_OP_PLUGIN_PRESET, 0.0, kFt8Index15m, dll.c_str()));
    r.pump(150);
    const FoxReceiverState a1 = r.radio(1), a2 = r.radio(2);
    std::printf("  offset %+.0f focus %u plugin on radio %d: preset -> %d | radio 1 centre %.0f->%.0f off %.0f->%.0f tuned %.0f->%.0f | radio 2 centre %.0f->%.0f off %.0f->%.0f tuned %.0f->%.0f | hermes word %u%s\n",
                offsetHz, focus, pluginOnRadio2 ? 2 : 1, press.status(), b1.centreHz, a1.centreHz, b1.vfoOffsetHz, a1.vfoOffsetHz, b1.tunedHz, a1.tunedHz, b2.centreHz, a2.centreHz,
                b2.vfoOffsetHz, a2.vfoOffsetHz, b2.tunedHz, a2.tunedHz, sim.rx1Hz(), statusLines(r).c_str());
    CHECK_EQ(press.status(), FOXAPI_OK);
    // whichever radio the press moved reads the preset's figure exactly; the Hermes is told its own centre
    const bool moved1 = std::fabs(a1.tunedHz - b1.tunedHz) > 1.0;
    const bool moved2 = std::fabs(a2.tunedHz - b2.tunedHz) > 1.0;
    CHECK(moved1 != moved2);   // exactly one radio moved
    if (moved1) { CHECK(std::fabs(a1.tunedHz - kDial) < 1.0); }
    if (moved2) { CHECK(std::fabs(a2.tunedHz - kDial) < 1.0); }
    CHECK(sim.rx1Hz() == static_cast<std::uint32_t>(std::llround(a1.centreHz)));
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_api_hpsdr_ft8preset\n");
    std::string dllPath = argc > 1 ? argv[1] : (std::getenv("FQ1_FT8_DLL") != nullptr ? std::getenv("FQ1_FT8_DLL") : "");
    if (dllPath.empty() || !fs::exists(dllPath)) {
        std::printf("SKIP: no FT8 plugin file (argument 1 or FQ1_FT8_DLL)\n");
        return 0;
    }
    engine_api_test::hermetic("hpsdrft8");
    Access::installHooks();
    g_plugins = fs::temp_directory_path() / "fq1_ft8_plugins";
    std::error_code ec;
    fs::create_directories(g_plugins, ec);
    const std::string leaf = fs::path(dllPath).filename().string();
    fs::copy_file(dllPath, g_plugins / leaf, fs::copy_options::overwrite_existing, ec);
    CHECK(!ec);
    Access::setPluginDir(&pluginDirText);

    for (const double off : {0.0, 26500.0, -12000.0}) {
        for (const std::uint32_t focus : {1u, 2u}) {
            for (const bool onTwo : {false, true}) { oneCase(leaf, off, focus, onTwo); }
        }
    }
    fs::remove_all(g_plugins, ec);
    return check::finish("test_engine_api_hpsdr_ft8preset");
}
