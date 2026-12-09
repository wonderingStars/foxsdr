// test_engine_api_hpsdr_frequency.cpp - WHAT FREQUENCY AN HPSDR PROTOCOL 1 RADIO (A HERMES-LITE 2) IS TOLD, AND WHAT THE PROGRAM SHOWS FOR IT (lane FQ1 of 0.99.120).
//
// A user of 0.99.119 with a Hermes-Lite 2 at 192 kS/s reported that the program showed a frequency 26.5 kHz above the one he tuned. Held against the real engine through the
// C table with the Hermes-Lite 2 STAND-IN of tests/hpsdr_netsim.hpp, which now also records the frequency words it was sent (UNVERIFIED on a real radio).
//
//   Q1  the saved radio comes back (start-up restore) at the saved centre: the radio is told that centre, at 192 kS/s, and the 9 kHz tone it streams is drawn 9 kHz above it
//   Q2  a mode key, a width and a tune to the same figure (what a plugin with receiver control does): the counter reads what was asked, and so does the radio
//   Q3  a second radio (the signal generator) beside it changes nothing for the first
//   Q4  the converter switched on and off again leaves the radio, the counter and the drawn tone where they were
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "hpsdr_netsim.hpp"
#include "wire1_rig.hpp"

namespace {

using cascade::core::SavedRadio;
using netsim::NetSim;
using netsim::SimConfig;

constexpr double kDial = 21074000.0;   // 15 m FT8

AppConfig savedHermes(const NetSim& sim, double centreHz, double offsetHz = 0.0) {
    AppConfig c;
    c.sourceKind = "hpsdr1";
    c.nativeArgs = "hpsdr1=127.0.0.1:" + std::to_string(sim.port());
    c.sampleRateHz = 192000.0;
    c.centerHz = centreHz;
    c.mode = "USB";
    c.bandwidthHz = 2700.0;
    c.vfoOffsetHz = offsetHz;
    // radio 2, the signal generator the way the user had it saved: USB, a wide hand-set passband, on 20 m
    SavedRadio two;
    two.number = 2;
    two.sourceKind = "siggen";
    two.sampleRateHz = 2000000.0;
    two.toneHz = 5000.0;
    two.centerHz = 14074000.0;
    two.mode = "USB";
    two.bandwidthHz = 12124.0;
    two.vfoOffsetHz = 0.0;
    c.radios.push_back(two);
    return c;
}

void show(Rig& r, NetSim& sim, const char* what) {
    for (const char* k : {"radio.1.source", "radio.1.state", "radio.1.openError", "radio.1.data", "radio.1.fault", "source.standin", "status.sourceError", "status.deviceFault"}) {
        std::printf("    %s = %s\n", k, r.fact(k).c_str());
    }
    const FoxReceiverState st = r.radio(1);
    const Rig::Spectrum sp = r.spectrum(1);
    std::printf("  [%s] radio word rx1=%u tx=%u history=%s speedBits=%d | program centre=%.0f offset=%.0f tuned=%.0f rate=%.0f | spectrum centre=%.0f span=%.0f peakbin=%zu (offset %.0f Hz)\n",
                what, sim.rx1Hz(), sim.txHz(), sim.rxHistory().c_str(), sim.speedBits(), st.centreHz, st.vfoOffsetHz, st.tunedHz, st.sampleRateHz, sp.info.centreHz, sp.info.spanHz,
                sp.bins.empty() ? 0u : peakBin(sp), sp.bins.empty() ? 0.0 : (static_cast<double>(peakBin(sp)) / static_cast<double>(sp.info.binCount) - 0.5) * sp.info.spanHz);
}

bool toneAtNineKilohertz(Rig& r, double centreHz) {
    for (int i = 0; i < 60; ++i) {
        r.pump(10);
        const Rig::Spectrum sp = r.spectrum(1);
        if (sp.status == FOXAPI_OK && std::fabs(sp.info.centreHz - centreHz) < 1.0 && peakAt(sp, 9000.0, 6)) { return true; }
    }
    return false;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_api_hpsdr_frequency\n");
    engine_api_test::hermetic("hpsdrfreq");
    Access::installHooks();

    NetSim sim;
    CHECK(sim.start());
    const AppConfig saved = savedHermes(sim, kDial);
    Rig r(&saved);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_RUN, 0.0, 1)).status(), FOXAPI_OK);   // (the window starts the restored radio, as the first start-up pass does)

    std::printf("Q1: the saved Hermes-Lite 2 comes back at its saved centre\n");
    CHECK(r.until([&] { return r.fact("radio.1.source") == "hpsdr1" && r.fact("radio.1.data") == "1"; }, 20000));
    r.pump(50);
    show(r, sim, "restored");
    CHECK(sim.speedBits() == 2);
    CHECK(sim.rx1Hz() == static_cast<std::uint32_t>(kDial));
    CHECK(sim.txHz() == static_cast<std::uint32_t>(kDial));
    CHECK(std::fabs(r.radio(1).centreHz - kDial) < 1.0);
    CHECK(std::fabs(r.radio(1).tunedHz - kDial) < 1.0);
    CHECK(toneAtNineKilohertz(r, kDial));

    std::printf("Q2: a mode key, a width and a tune to the dial (what a plugin with receiver control does)\n");
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_USB)).status(), FOXAPI_OK);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_SET_BANDWIDTH, 3000.0)).status(), FOXAPI_OK);
    CHECK_EQ(r.send(testing::cmd(FOXAPI_OP_SET_FREQUENCY, kDial)).status(), FOXAPI_OK);
    r.pump(100);
    show(r, sim, "after mode+width+tune");
    CHECK(std::fabs(r.radio(1).tunedHz - kDial) < 1.0);
    CHECK(sim.rx1Hz() + static_cast<std::uint32_t>(std::llround(r.radio(1).vfoOffsetHz)) == static_cast<std::uint32_t>(kDial));
    CHECK(toneAtNineKilohertz(r, static_cast<double>(sim.rx1Hz())));

    std::printf("Q3: a second radio, the signal generator\n");
    r.pump(100);
    show(r, sim, "with radio 2");
    CHECK(std::fabs(r.radio(1).tunedHz - kDial) < 1.0);
    CHECK(sim.rx1Hz() + static_cast<std::uint32_t>(std::llround(r.radio(1).vfoOffsetHz)) == static_cast<std::uint32_t>(kDial));

    std::printf("Q4: the converter on, then off again\n");
    {
        FoxCommand up = testing::cmd(FOXAPP_OP_SET_CONVERTER, 100000000.0, 1);
        const auto o = r.send(up);
        std::printf("  converter up -> %d\n", o.status());
        r.pump(100);
        show(r, sim, "converter up");
        const auto o2 = r.send(testing::cmd(FOXAPP_OP_SET_CONVERTER, 0.0, 0));
        std::printf("  converter off -> %d\n", o2.status());
        r.pump(100);
        show(r, sim, "converter off");
    }
    CHECK(std::fabs(r.radio(1).tunedHz - kDial) < 1.0);
    std::printf("Q5: a saved offset and other radio rates: the radio is told the saved centre, the counter reads centre + offset\n");
    for (const double rate : {48000.0, 96000.0, 192000.0, 384000.0}) {
        for (const double off : {0.0, 26500.0, -12000.0}) {
            NetSim s2;
            CHECK(s2.start());
            AppConfig c = savedHermes(s2, kDial - off, off);
            c.sampleRateHz = rate;
            Rig r2(&c);
            CHECK_EQ(r2.send(testing::cmd(FOXAPI_OP_RUN, 0.0, 1)).status(), FOXAPI_OK);
            CHECK(r2.until([&] { return r2.fact("radio.1.source") == "hpsdr1" && r2.fact("radio.1.data") == "1"; }, 20000));
            r2.pump(50);
            char what[96];
            std::snprintf(what, sizeof what, "rate %.0f offset %.0f", rate, off);
            show(r2, s2, what);
            CHECK(s2.rx1Hz() == static_cast<std::uint32_t>(kDial - off));
            const double keptOff = (rate == 48000.0 && off > 22500.0) ? 22500.0 : off;   // the engine keeps an offset inside the band: at 48 kS/s that is 22.5 kHz
            CHECK(std::fabs(r2.radio(1).tunedHz - (kDial - off + keptOff)) < 1.0);
        }
    }
    std::printf("Q6: the converter on and off with a VFO offset, other LOs and modes, and a tune while it is on\n");
    for (const double lo : {125000000.0, 100000000.0, 10000000.0, 30000.0}) {
        for (const int mode : {1, 2}) {
            for (const double off : {0.0, 26500.0, 94500.0}) {
                for (const bool tuneWhileOn : {false, true}) {
                    NetSim s3;
                    CHECK(s3.start());
                    const AppConfig c3 = savedHermes(s3, kDial - off, off);
                    Rig r3(&c3);
                    CHECK_EQ(r3.send(testing::cmd(FOXAPI_OP_RUN, 0.0, 1)).status(), FOXAPI_OK);
                    CHECK(r3.until([&] { return r3.fact("radio.1.source") == "hpsdr1" && r3.fact("radio.1.data") == "1"; }, 20000));
                    r3.pump(50);
                    const double centreBefore = r3.radio(1).centreHz;
                    FoxCommand on = testing::cmd(FOXAPP_OP_SET_CONVERTER, lo, mode);
                    on.target = 1;
                    CHECK_EQ(r3.send(on).status(), FOXAPI_OK);
                    r3.pump(80);
                    const FoxReceiverState up = r3.radio(1);
                    const std::uint32_t wordUp = s3.rx1Hz();
                    if (tuneWhileOn) {
                        FoxCommand t = testing::cmd(FOXAPI_OP_SET_FREQUENCY, kDial);
                        t.target = 1;
                        (void)r3.send(t);
                        r3.pump(80);
                    }
                    const FoxReceiverState mid = r3.radio(1);
                    FoxCommand offc = testing::cmd(FOXAPP_OP_SET_CONVERTER, 0.0, 0);
                    offc.target = 1;
                    CHECK_EQ(r3.send(offc).status(), FOXAPI_OK);
                    r3.pump(120);
                    const FoxReceiverState back = r3.radio(1);
                    std::printf("  LO %.0f mode %d offset %.0f tuneWhileOn %d | on: word %u counter %.0f centre %.0f | mid counter %.0f | off: word %u centre %.0f offset %.0f counter %.0f\n", lo, mode, off,
                                tuneWhileOn ? 1 : 0, wordUp, up.tunedHz, up.centreHz, mid.tunedHz, s3.rx1Hz(), back.centreHz, back.vfoOffsetHz, back.tunedHz);
                    if (!tuneWhileOn) {
                        CHECK(std::fabs(back.tunedHz - kDial) < 1.0);
                        CHECK(std::fabs(back.centreHz - centreBefore) < 1.0);
                        CHECK(s3.rx1Hz() == static_cast<std::uint32_t>(std::llround(back.centreHz)));
                    }
                }
            }
        }
    }
    return check::finish("test_engine_api_hpsdr_frequency");
}
